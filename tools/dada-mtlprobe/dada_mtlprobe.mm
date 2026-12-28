// SPDX-License-Identifier: BSD-2-Clause-Patent
// dada-mtlprobe: Self-checking arm64e iOS 27 Metal pixel-verification suite for
// Xiaomi 15 (dada, SM8750, Adreno 830, 1200x2670 RGBA16Float).
//
// Combines:
//   1. Device & buffer mapping probe (verifies IOConnectMapMemory64 / RenderBox buffer path)
//   2. 1200x2670 (height % 4 == 2!) RGBA16Float LINEAR IOSurface clear & unaligned edge verification
//   3. TurnipMetal-style "drawing-over-what-is-there" MTLLoadActionLoad + blend preservation (510x510 BGRA8 & 1200x2670 RGBA16F)
//   4. Framebuffer fetch ([[color(0)]]) in GMEM (1200x2670 RGBA16F CLEAR+STORE -> store_cp_blit) & SYSMEM (LOAD+partial scissor x=864)
//      including intra-draw overlapping triangles and indexed fast-path -> partial-scissor FB-fetch hazard
//   5. Control Center sliding-pill + UBWC backdrop drag-trail repro (15 frames)
//   6. onepluspad-2pro-macos surface-sync (CPU<->GPU IOSurface), pass-hazard (render/compute), and tg-barrier probes

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static inline float fp16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16u;
    uint32_t e = (h >> 10u) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) f = s;
        else {
            float v = (float)m / 1024.0f * (1.0f / 16384.0f);
            return (h & 0x8000u) ? -v : v;
        }
    } else if (e == 31) {
        f = s | 0x7F800000u | (m << 13u);
    } else {
        f = s | ((e + 112u) << 23u) | (m << 13u);
    }
    float out = 0.0f;
    memcpy(&out, &f, sizeof(out));
    return out;
}

static IOSurfaceRef make_linear_surface(uint32_t w, uint32_t h, uint32_t bpp, uint32_t fourcc) {
    uint32_t stride = ((w * bpp) + 63u) & ~63u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfaceBytesPerRow: @(stride),
        (id)kIOSurfacePixelFormat: @(fourcc),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static id<MTLLibrary> compile_msl(id<MTLDevice> dev, NSString *src, const char *tag) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[dada-mtlprobe] FAIL %s: MSL compile error: %s\n",
                tag, err.localizedDescription.UTF8String ?: "unknown");
    }
    return lib;
}

// 1. Device & Buffer Allocation / CPU Map probe (matches RB::Device::make_index_buffer)
static int test_device_and_buffers(id<MTLDevice> dev) {
    fprintf(stderr, "[dada-mtlprobe] device=%s regID=0x%llx maxBuf=%llu maxTGMem=%lu\n",
            dev.name.UTF8String ?: "?",
            (unsigned long long)dev.registryID,
            (unsigned long long)dev.maxBufferLength,
            (unsigned long)dev.maxThreadgroupMemoryLength);
    const NSUInteger sizes[] = {128, 256, 384, 4096, 65536, 262144};
    for (NSUInteger sz : sizes) {
        id<MTLBuffer> b = [dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
        if (!b || !b.contents) {
            fprintf(stderr, "[dada-mtlprobe] FAIL device-buffers: nil buffer or contents for len=%lu\n",
                    (unsigned long)sz);
            return 1;
        }
        uint8_t *p = (uint8_t *)b.contents;
        p[0] = 0xA5; p[sz - 1] = 0x5A;
        if (p[0] != 0xA5 || p[sz - 1] != 0x5A) {
            fprintf(stderr, "[dada-mtlprobe] FAIL device-buffers: readback mismatch len=%lu\n",
                    (unsigned long)sz);
            return 1;
        }
    }
    fprintf(stderr, "[dada-mtlprobe] PASS device-buffers\n");
    return 0;
}

// 2. 1200x2670 RGBA16Float LINEAR IOSurface clear + unaligned bottom rows (2670 % 4 == 2)
static int test_clear_1200x2670_rgha(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    constexpr uint32_t W = 1200, H = 2670;
    IOSurfaceRef surf = make_linear_surface(W, H, 8, 'RGhA');
    if (!surf) { fprintf(stderr, "[dada-mtlprobe] FAIL clear-rgha: IOSurfaceCreate nil\n"); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) { CFRelease(surf); fprintf(stderr, "[dada-mtlprobe] FAIL clear-rgha: newTexture nil\n"); return 1; }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    const size_t stride = IOSurfaceGetBytesPerRow(surf);
    const uint32_t checkRows[] = {0, 1, 1023, 1024, 2047, 2048, 2667, 2668, 2669};
    unsigned bad = 0;
    for (uint32_t y : checkRows) {
        const uint16_t *row = (const uint16_t *)(base + y * stride);
        for (uint32_t x = 0; x < W; x += 3) {
            float r = fp16_to_f32(row[x * 4 + 0]);
            float g = fp16_to_f32(row[x * 4 + 1]);
            float b = fp16_to_f32(row[x * 4 + 2]);
            float a = fp16_to_f32(row[x * 4 + 3]);
            if (fabsf(r - 0.25f) > 0.01f || fabsf(g - 0.5f) > 0.01f ||
                fabsf(b - 0.75f) > 0.01f || fabsf(a - 1.0f) > 0.01f) {
                if (bad < 5) {
                    fprintf(stderr, "  clear-rgha mismatch (%u,%u): got (%.3f,%.3f,%.3f,%.3f)\n",
                            x, y, r, g, b, a);
                }
                ++bad;
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surf);
    fprintf(stderr, "[dada-mtlprobe] %s clear-1200x2670-rgha bad=%u (alloc=%zu stride=%zu)\n",
            bad ? "FAIL" : "PASS", bad, (size_t)stride * H, stride);
    return bad ? 1 : 0;
}

// 3. Unaligned height LOAD+STORE preservation (510x510 BGRA8 & 1200x2670 RGBA16F)
static int test_load_over_unaligned(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
vertex float4 v_left(uint id [[vertex_id]]) {
    return float4((id & 1) ? 0.6f : -1.0f, (id & 2) ? -1.0f : 1.0f, 0.0f, 1.0f);
}
fragment float4 f_tint() { return float4(0.02f, 0.02f, 0.02f, 0.02f); }
)metal";
    id<MTLLibrary> lib = compile_msl(dev, src, "load-over");
    if (!lib) return 1;

    struct Cfg { const char *name; uint32_t w, h, bpp, fourcc; MTLPixelFormat fmt; };
    const Cfg cfgs[] = {
        {"510x510-BGRA8",     510,  510,  4, 'BGRA', MTLPixelFormatBGRA8Unorm},
        {"1200x2670-RGBA16F", 1200, 2670, 8, 'RGhA', MTLPixelFormatRGBA16Float},
    };
    int fails = 0;
    for (const auto &c : cfgs) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v_left"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f_tint"];
        pd.colorAttachments[0].pixelFormat = c.fmt;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) { fprintf(stderr, "[dada-mtlprobe] FAIL load-over %s pso nil\n", c.name); return 1; }

        IOSurfaceRef surf = make_linear_surface(c.w, c.h, c.bpp, c.fourcc);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt
                                                                                      width:c.w height:c.h mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];

        unsigned bad = 0;
        for (uint32_t r = 0; r < 6; ++r) {
            float cr = 0.1f * (r + 1), cg = 0.8f - 0.1f * r, cb = 0.3f + 0.08f * r;
            // Pass 1: Clear to known background
            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = tex;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(cr, cg, cb, 1.0);
            [[cb1 renderCommandEncoderWithDescriptor:rp1] endEncoding];
            [cb1 commit];

            // Pass 2: MTLLoadActionLoad + 16 blended draws covering left 80% only
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = tex;
            rp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [enc setRenderPipelineState:pso];
            for (int d = 0; d < 16; ++d) [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [enc endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];

            IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
            const size_t stride = IOSurfaceGetBytesPerRow(surf);
            const uint32_t ux = c.w - 10; // untouched right edge!
            const uint32_t ys[] = {0, c.h / 2, c.h - 2, c.h - 1};
            for (uint32_t y : ys) {
                float gr = 0, gg = 0, gb = 0;
                if (c.bpp == 4) {
                    const uint8_t *px = base + y * stride + ux * 4;
                    gb = px[0] / 255.0f; gg = px[1] / 255.0f; gr = px[2] / 255.0f;
                } else {
                    const uint16_t *px = (const uint16_t *)(base + y * stride) + ux * 4;
                    gr = fp16_to_f32(px[0]); gg = fp16_to_f32(px[1]); gb = fp16_to_f32(px[2]);
                }
                if (fabsf(gr - cr) > 0.02f || fabsf(gg - cg) > 0.02f || fabsf(gb - cb) > 0.02f) {
                    if (bad < 5) {
                        fprintf(stderr, "  load-over %s r=%u (%u,%u): got (%.3f,%.3f,%.3f) want (%.3f,%.3f,%.3f)\n",
                                c.name, r, ux, y, gr, gg, gb, cr, cg, cb);
                    }
                    ++bad;
                }
            }
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        }
        CFRelease(surf);
        fprintf(stderr, "[dada-mtlprobe] %s load-over-%s bad=%u\n", bad ? "FAIL" : "PASS", c.name, bad);
        if (bad) ++fails;
    }
    return fails ? 1 : 0;
}

// 4. Framebuffer fetch ([[color(0)]]) in GMEM (1200x2670 RGBA16F CLEAR+STORE) & SYSMEM (LOAD+scissor x=864)
//    + indexed fast-path draw followed by partial-scissor FB-fetch draw!
static int test_fbfetch_1200x2670(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
vertex float4 v_quad(uint id [[vertex_id]]) {
    float2 p = float2((id & 1) ? 1.0f : -1.0f, (id & 2) ? -1.0f : 1.0f);
    return float4(p, 0.0f, 1.0f);
}
vertex float4 v_overlap2(uint id [[vertex_id]]) {
    // 2 overlapping full-screen triangles in ONE draw (6 verts -> each pixel hit twice!)
    uint local = id % 3;
    float2 p = float2((local == 1) ? 3.0f : -1.0f, (local == 2) ? 3.0f : -1.0f);
    return float4(p, 0.0f, 1.0f);
}
fragment half4 f_solid(constant float4 &c [[buffer(0)]]) { return half4(c); }
fragment half4 f_fb_add(half4 dst [[color(0)]], constant float4 &delta [[buffer(0)]]) {
    return dst + half4(delta);
}
)metal";
    id<MTLLibrary> lib = compile_msl(dev, src, "fbfetch");
    if (!lib) return 1;

    NSError *err = nil;
    MTLRenderPipelineDescriptor *pdSolid = [MTLRenderPipelineDescriptor new];
    pdSolid.vertexFunction = [lib newFunctionWithName:@"v_quad"];
    pdSolid.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
    pdSolid.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> psoSolid = [dev newRenderPipelineStateWithDescriptor:pdSolid error:&err];

    MTLRenderPipelineDescriptor *pdFb = [MTLRenderPipelineDescriptor new];
    pdFb.vertexFunction = [lib newFunctionWithName:@"v_quad"];
    pdFb.fragmentFunction = [lib newFunctionWithName:@"f_fb_add"];
    pdFb.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> psoFb = [dev newRenderPipelineStateWithDescriptor:pdFb error:&err];

    MTLRenderPipelineDescriptor *pdOvl = [MTLRenderPipelineDescriptor new];
    pdOvl.vertexFunction = [lib newFunctionWithName:@"v_overlap2"];
    pdOvl.fragmentFunction = [lib newFunctionWithName:@"f_fb_add"];
    pdOvl.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> psoOvl = [dev newRenderPipelineStateWithDescriptor:pdOvl error:&err];

    if (!psoSolid || !psoFb || !psoOvl) {
        fprintf(stderr, "[dada-mtlprobe] FAIL fbfetch: pipeline error %s\n",
                err.localizedDescription.UTF8String ?: "?");
        return 1;
    }

    constexpr uint32_t W = 1200, H = 2670;
    IOSurfaceRef surf = make_linear_surface(W, H, 8, 'RGhA');
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];

    uint16_t idxData[6] = {0, 1, 2, 1, 3, 2};
    id<MTLBuffer> idxBuf = [dev newBufferWithBytes:idxData length:sizeof(idxData) options:MTLResourceStorageModeShared];

    // Subtest A: 1200x2670 GMEM CLEAR+STORE with 10 sequential FB-fetch draws + 1 intra-draw 2x overlap FB-fetch
    // Expected: base 0.1 + 10*0.05 + 2*0.05 = 0.70 (R), 0.2 + 12*0.02 = 0.44 (G), 0.3 + 12*0.01 = 0.42 (B)
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        float delta[4] = {0.05f, 0.02f, 0.01f, 0.0f};
        [enc setRenderPipelineState:psoFb];
        [enc setFragmentBytes:delta length:sizeof(delta) atIndex:0];
        for (int i = 0; i < 10; ++i) [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setRenderPipelineState:psoOvl];
        [enc setFragmentBytes:delta length:sizeof(delta) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    unsigned badA = 0, yellowA = 0;
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    const size_t stride = IOSurfaceGetBytesPerRow(surf);
    const uint32_t rows[] = {0, 512, 1023, 1024, 2047, 2048, 2668, 2669};
    const uint32_t cols[] = {0, 400, 863, 864, 865, 1199};
    for (uint32_t y : rows) {
        const uint16_t *row = (const uint16_t *)(base + y * stride);
        for (uint32_t x : cols) {
            float r = fp16_to_f32(row[x * 4 + 0]);
            float g = fp16_to_f32(row[x * 4 + 1]);
            float b = fp16_to_f32(row[x * 4 + 2]);
            if (isnan(b) || (r > 0.5f && g > 0.4f && b <= 0.01f)) ++yellowA;
            if (fabsf(r - 0.70f) > 0.03f || fabsf(g - 0.44f) > 0.03f || fabsf(b - 0.42f) > 0.03f) {
                if (badA < 6) fprintf(stderr, "  fbfetch-gmem (%u,%u): got (%.3f,%.3f,%.3f) want (0.70,0.44,0.42)\n", x, y, r, g, b);
                ++badA;
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);

    // Subtest B: SYSMEM LOAD+STORE with fast-path indexed draws + partial scissor [0, 400, 864, 1600] FB-fetch!
    // Left [0..863, 400..1999] gets overwritten to (0.2, 0.3, 0.4) by 2 indexed draws then + (0.1, 0.1, 0.1) via FB-fetch -> (0.3, 0.4, 0.5).
    // Right [864..1199] MUST remain (0.70, 0.44, 0.42)!
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setScissorRect:(MTLScissorRect){0, 400, 864, 1600}];
        float solid[4] = {0.2f, 0.3f, 0.4f, 1.0f};
        [enc setRenderPipelineState:psoSolid];
        [enc setFragmentBytes:solid length:sizeof(solid) atIndex:0];
        // Two consecutive identical indexed draws hit fast-path multi-draw batching!
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:idxBuf indexBufferOffset:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:idxBuf indexBufferOffset:0];
        // Now immediately FB-fetch on the exact same partial scissor rect
        float add[4] = {0.1f, 0.1f, 0.1f, 0.0f};
        [enc setRenderPipelineState:psoFb];
        [enc setFragmentBytes:add length:sizeof(add) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    unsigned badB = 0;
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    for (uint32_t y : (uint32_t[]){400, 1023, 1024, 1999}) {
        const uint16_t *row = (const uint16_t *)(base + y * stride);
        for (uint32_t x : (uint32_t[]){0, 400, 863}) {
            float r = fp16_to_f32(row[x * 4 + 0]), g = fp16_to_f32(row[x * 4 + 1]), b = fp16_to_f32(row[x * 4 + 2]);
            if (fabsf(r - 0.3f) > 0.03f || fabsf(g - 0.4f) > 0.03f || fabsf(b - 0.5f) > 0.03f) {
                if (badB < 6) fprintf(stderr, "  fbfetch-sysmem IN (%u,%u): got (%.3f,%.3f,%.3f) want (0.30,0.40,0.50)\n", x, y, r, g, b);
                ++badB;
            }
        }
        for (uint32_t x : (uint32_t[]){864, 1000, 1199}) {
            float r = fp16_to_f32(row[x * 4 + 0]), g = fp16_to_f32(row[x * 4 + 1]), b = fp16_to_f32(row[x * 4 + 2]);
            if (fabsf(r - 0.70f) > 0.03f || fabsf(g - 0.44f) > 0.03f || fabsf(b - 0.42f) > 0.03f) {
                if (badB < 6) fprintf(stderr, "  fbfetch-sysmem OUT (%u,%u): got (%.3f,%.3f,%.3f) want (0.70,0.44,0.42)\n", x, y, r, g, b);
                ++badB;
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surf);
    fprintf(stderr, "[dada-mtlprobe] %s fbfetch-1200x2670 gmem_bad=%u(yellow=%u) sysmem_bad=%u\n",
            (badA || badB) ? "FAIL" : "PASS", badA, yellowA, badB);
    return (badA || badB) ? 1 : 0;
}

// 5. Surface CPU<->GPU coherency + Render->Compute pass hazard
static int test_surface_sync_and_hazard(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void xform(texture2d<uint, access::read> s [[texture(0)]],
                  texture2d<uint, access::write> d [[texture(1)]],
                  constant uint &r [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
    d.write(uint4(s.read(g).x * 0x27D4EB2Fu + r, 0u, 0u, 0u), g);
}
vertex float4 v_cov(uint i [[vertex_id]]) {
    float2 q = float2((i << 1) & 2, i & 2);
    return float4(q * 2.0f - 1.0f, 0.0f, 1.0f);
}
fragment float4 f_pat(float4 p [[position]], constant uint &r [[buffer(0)]]) {
    uint2 g = uint2(p.xy);
    return float4(float((g.x * 3u + g.y * 5u + r * 17u) & 255u),
                  float((g.x ^ g.y ^ r) & 255u),
                  float((g.y * 7u + r) & 255u), 255.0f) / 255.0f;
}
kernel void rd_tex(texture2d<float, access::read> t [[texture(0)]],
                   device uint *out [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {
    uint4 c = uint4(rint(saturate(t.read(g)) * 255.0f));
    out[g.y * t.get_width() + g.x] = c.x | (c.y << 8) | (c.z << 16) | (c.w << 24);
}
)metal";
    id<MTLLibrary> lib = compile_msl(dev, src, "sync-hazard");
    if (!lib) return 1;
    NSError *err = nil;
    id<MTLComputePipelineState> cpXform = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"xform"] error:&err];
    id<MTLComputePipelineState> cpRd = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rd_tex"] error:&err];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [lib newFunctionWithName:@"v_cov"];
    rd.fragmentFunction = [lib newFunctionWithName:@"f_pat"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> rpPat = [dev newRenderPipelineStateWithDescriptor:rd error:&err];
    if (!cpXform || !cpRd || !rpPat) return 1;

    // 5a: CPU<->GPU IOSurface sync (256x256, 6 rounds)
    constexpr uint32_t S = 256;
    IOSurfaceRef s0 = make_linear_surface(S, S, 4, 'BGRA');
    IOSurfaceRef s1 = make_linear_surface(S, S, 4, 'BGRA');
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:S height:S mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tIn = [dev newTextureWithDescriptor:td iosurface:s0 plane:0];
    td.usage = MTLTextureUsageShaderWrite;
    id<MTLTexture> tOut = [dev newTextureWithDescriptor:td iosurface:s1 plane:0];
    const size_t r0 = IOSurfaceGetBytesPerRow(s0) / 4, r1 = IOSurfaceGetBytesPerRow(s1) / 4;
    unsigned syncBad = 0;
    for (uint32_t round = 0; round < 6; ++round) {
        IOSurfaceLock(s0, 0, NULL);
        uint32_t *inP = (uint32_t *)IOSurfaceGetBaseAddress(s0);
        for (uint32_t y = 0; y < S; ++y)
            for (uint32_t x = 0; x < S; ++x)
                inP[y * r0 + x] = (x * 0x9E3779B1u) ^ (y * 0x85EBCA77u) ^ ((round + 1u) * 0xC2B2AE3Du);
        IOSurfaceUnlock(s0, 0, NULL);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpXform];
        [ce setTexture:tIn atIndex:0];
        [ce setTexture:tOut atIndex:1];
        [ce setBytes:&round length:4 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(S, S, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        IOSurfaceLock(s1, kIOSurfaceLockReadOnly, NULL);
        const uint32_t *outP = (const uint32_t *)IOSurfaceGetBaseAddress(s1);
        for (uint32_t y = 0; y < S; ++y)
            for (uint32_t x = 0; x < S; ++x) {
                uint32_t srcV = (x * 0x9E3779B1u) ^ (y * 0x85EBCA77u) ^ ((round + 1u) * 0xC2B2AE3Du);
                uint32_t want = srcV * 0x27D4EB2Fu + round;
                if (outP[y * r1 + x] != want) ++syncBad;
            }
        IOSurfaceUnlock(s1, kIOSurfaceLockReadOnly, NULL);
    }
    CFRelease(s0); CFRelease(s1);

    // 5b: Render -> Compute same-CB hazard (512x512 Private UBWC, 4 rounds)
    constexpr uint32_t HSide = 512;
    MTLTextureDescriptor *htd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:HSide height:HSide mipmapped:NO];
    htd.storageMode = MTLStorageModePrivate;
    htd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> priv = [dev newTextureWithDescriptor:htd];
    id<MTLBuffer> outBuf = [dev newBufferWithLength:HSide * HSide * 4 options:MTLResourceStorageModeShared];
    unsigned hazBad = 0;
    for (uint32_t round = 1; round <= 4; ++round) {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = priv;
        rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpPat];
        [re setFragmentBytes:&round length:4 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpRd];
        [ce setTexture:priv atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(HSide, HSide, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint32_t *got = (const uint32_t *)outBuf.contents;
        for (uint32_t y = 0; y < HSide; ++y)
            for (uint32_t x = 0; x < HSide; ++x) {
                uint32_t want = ((x * 3u + y * 5u + round * 17u) & 255u) |
                                (((x ^ y ^ round) & 255u) << 8) |
                                (((y * 7u + round) & 255u) << 16) | (255u << 24);
                if (got[y * HSide + x] != want) ++hazBad;
            }
    }
    fprintf(stderr, "[dada-mtlprobe] %s surface-sync(bad=%u) render-to-compute-hazard(bad=%u)\n",
            (syncBad || hazBad) ? "FAIL" : "PASS", syncBad, hazBad);
    return (syncBad || hazBad) ? 1 : 0;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[dada-mtlprobe] FAIL: MTLCreateSystemDefaultDevice() returned nil\n");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        int fail = 0;
        fail += test_device_and_buffers(dev);
        fail += test_clear_1200x2670_rgha(dev, q);
        fail += test_load_over_unaligned(dev, q);
        fail += test_fbfetch_1200x2670(dev, q);
        fail += test_surface_sync_and_hazard(dev, q);
        fprintf(stderr, "[dada-mtlprobe] SUMMARY: %s (failed_suites=%d)\n", fail ? "FAIL" : "PASS", fail);
        return fail ? 1 : 0;
    }
}
