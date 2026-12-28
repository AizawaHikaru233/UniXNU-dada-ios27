#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build arm64e iOS 27 (4 KiB signed) NativeAdrenoMetal.bundle for Adreno 830 (SM8750, 0x44050001),
pack NGPUADD2 gpu.addon, and append its CDHash to owner-trust.bundle.

Runs on macOS (Xcode 26 + Homebrew llvm/bison/ninja + Rust nightly with rust-src).
Uses UniXNU/NativeMetal@9ab2d5a + chashaochang/NativeMetal-Adreno830 overlay + Mesa@85fda3b + Mesa.patch,
talking natively to our Shad0w23333/Adreno830 kernel driver via AGXAccelerator (0x4147 tunnel / NativeAdrenoABI v2).
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

NM_COMMIT = '9ab2d5afa41a32601cbdb9a6d870a22409c403e9'
MESA_COMMIT = '85fda3b36405bcaea8bffc64aa4f2651dc90770d'
MESA_MIRROR = 'https://chromium.googlesource.com/external/gitlab.freedesktop.org/mesa/mesa'
TRIPLE = 'arm64e-apple-ios27.0'
RUST_TRIPLE = 'arm64e-apple-ios'
PAGESIZE = 4096

MESA_LIBS = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)

PAC_RENAMES = {
    '_pthread_create': '_nmb_pac_pthread_create',
    '__tlv_atexit': '_nmb_pac_tlv_atexit',
    '_atexit': '_nmb_pac_atexit',
    '___cxa_atexit': '_nmb_pac_cxa_atexit',
    '__dyld_register_func_for_add_image': '_nmb_pac_dyld_register_func_for_add_image',
    '__Unwind_Backtrace': '_nmb_pac_Unwind_Backtrace',
    '_dlsym': '_nmb_pac_dlsym',
}

SHADERS = (
    ('rotate_surface', 'RotateSurface', ('rotate_surface',)),
    ('ycbcr_convert', 'YcbcrConvert', ('ycbcr8_to_rgba8', 'ycbcr10_to_rgba16f')),
)


def run(cmd, **kw):
    print('+', ' '.join(map(str, cmd)), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def capture(cmd, **kw):
    return subprocess.check_output([str(c) for c in cmd], text=True, **kw).strip()


def find_llvm_tool(name):
    for prefix_name in ('llvm@17', 'llvm'):
        res = subprocess.run(['brew', '--prefix', prefix_name], capture_output=True, text=True)
        if res.returncode == 0:
            cand = Path(res.stdout.strip()) / 'bin' / name
            if cand.is_file():
                return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f'Missing required LLVM tool: {name}')


def find_bison():
    for cand in ('/opt/homebrew/opt/bison/bin/bison', '/usr/local/opt/bison/bin/bison', shutil.which('bison') or ''):
        if cand and Path(cand).is_file():
            ver = re.search(r'\b(\d+)\.(\d+)', capture([cand, '--version']))
            if ver and tuple(map(int, ver.groups())) >= (3, 7):
                return str(Path(cand).resolve())
    raise SystemExit('Bison >= 3.7 required (brew install bison)')


def build_mtlb(entries):
    def put_tag(rec, tag, data):
        rec += tag + len(data).to_bytes(2, 'little') + data

    bc_sec, fn_recs = bytearray(), bytearray()
    for name, ftype, bc in entries:
        rel_off, mod_sz = len(bc_sec), len(bc)
        bc_sec += bc
        rec = bytearray(4)
        put_tag(rec, b'NAME', name.encode('utf-8') + b'\x00')
        put_tag(rec, b'TYPE', bytes([ftype]))
        put_tag(rec, b'HASH', hashlib.sha256(bc).digest())
        offt = bytearray(24)
        offt[16:24] = rel_off.to_bytes(8, 'little')
        put_tag(rec, b'OFFT', bytes(offt))
        put_tag(rec, b'MDSZ', mod_sz.to_bytes(8, 'little'))
        put_tag(rec, b'VERS', (2).to_bytes(2, 'little') + (8).to_bytes(2, 'little') +
                (3).to_bytes(2, 'little') + (0).to_bytes(2, 'little'))
        rec += b'ENDT'
        rec[0:4] = len(rec).to_bytes(4, 'little')
        fn_recs += rec

    fn_sec_off = 88
    fn_sec_len = len(fn_recs)
    bc_sec_off = fn_sec_off + 4 + fn_sec_len
    bc_sec_len = len(bc_sec)
    total_size = bc_sec_off + bc_sec_len

    out = bytearray()
    out += b'MTLB'
    out += (1).to_bytes(2, 'little') + (2).to_bytes(2, 'little') + (8).to_bytes(2, 'little')
    out += bytes([0, 1]) + (15).to_bytes(2, 'little') + (0).to_bytes(2, 'little')
    out += total_size.to_bytes(8, 'little')
    out += fn_sec_off.to_bytes(8, 'little') + fn_sec_len.to_bytes(8, 'little')
    out += bc_sec_off.to_bytes(8, 'little') + (0).to_bytes(8, 'little')
    out += bc_sec_off.to_bytes(8, 'little') + (0).to_bytes(8, 'little')
    out += bc_sec_off.to_bytes(8, 'little') + bc_sec_len.to_bytes(8, 'little')
    out += len(entries).to_bytes(4, 'little')
    out += fn_recs + bc_sec
    return bytes(out)


def generate_shader_headers(shaders_dir: Path, dst_dir: Path, llvm_as: str):
    for stem, symbol, kernels in SHADERS:
        entries = []
        for kernel in kernels:
            bc = subprocess.check_output([llvm_as, str(shaders_dir / f'{kernel}.ll'), '-o', '-'])
            entries.append((kernel, 2, bc))
        blob = build_mtlb(entries)
        lines = [
            '#pragma once', '#include <cstddef>', '#include <cstdint>', '',
            f'static const uint8_t kNm{symbol}Mtlb[{len(blob)}] = {{',
        ]
        for off in range(0, len(blob), 16):
            lines.append('    ' + ', '.join(f'0x{b:02x}' for b in blob[off:off + 16]) + ',')
        lines.append('};')
        data = ('\n'.join(lines) + '\n').encode()
        out_path = dst_dir / f'nm_{stem}_mtlb.h'
        out_path.write_bytes(data)
        print(f'Generated {out_path.name} ({len(blob)} B, sha256={hashlib.sha256(data).hexdigest()[:16]}...)', flush=True)


def fetch_commit(repo_dir: Path, url: str, commit: str):
    if repo_dir.exists():
        shutil.rmtree(repo_dir)
    repo_dir.mkdir(parents=True)
    run(['git', 'init', '-q', repo_dir])
    run(['git', '-C', repo_dir, 'fetch', '--depth=1', url, commit])
    run(['git', '-C', repo_dir, 'checkout', '--detach', 'FETCH_HEAD'])


def patch_ir3_spill_safety(mesa_src: Path, nm_dir: Path):
    """Compact ir3_spill next_use matrix from uint32_t (8B/pair) to flat uint8_t (2B/pair) so
    giant iOS 27 QuartzCore uber-shaders (~320M block*def pairs) compile cleanly in ~640 MiB instead
    of OOMing at >2.5 GiB, with NULL checks and safe ir3_ra failure handling."""
    spill_c = mesa_src / 'src/freedreno/ir3/ir3_spill.c'
    stxt = spill_c.read_text()

    def must_replace(text, old, new, label):
        if old not in text:
            raise SystemExit(f'Failed to match {label} in ir3_spill.c')
        return text.replace(old, new, 1)

    stxt = must_replace(
        stxt,
        '''   unsigned *next_use_end;
   unsigned *next_use_start;''',
        '''   uint8_t *next_use_end;
   uint8_t *next_use_start;''',
        'ra_spill_block_state fields',
    )

    old_cbnd = '''static bool
compute_block_next_distance(struct ra_spill_ctx *ctx, struct ir3_block *block,
                            unsigned *tmp_next_use)
{
   struct ra_spill_block_state *state = &ctx->blocks[block->index];
   memcpy(tmp_next_use, state->next_use_end,
          ctx->live->definitions_count * sizeof(*tmp_next_use));

   unsigned cycle = state->cycles;
   foreach_instr_rev (instr, &block->instr_list) {
      ra_foreach_dst (dst, instr) {
         dst->next_use = tmp_next_use[dst->name];
      }

      ra_foreach_src (src, instr) {
         src->next_use = tmp_next_use[src->def->name];
      }

      cycle -= instr_cycles(instr);

      if (instr->opc == OPC_META_PARALLEL_COPY) {
         ra_foreach_src_n (src, i, instr) {
            if (src->def->merge_set == instr->dsts[i]->merge_set &&
                src->def->merge_set_offset == instr->dsts[i]->merge_set_offset) {
               tmp_next_use[src->def->name] =
                  tmp_next_use[instr->dsts[i]->name];
            } else {
               tmp_next_use[src->def->name] = cycle;
            }
         }
      } else if (instr->opc != OPC_META_PHI) {
         ra_foreach_src (src, instr) {
            tmp_next_use[src->def->name] = cycle;
         }
      }

      ra_foreach_dst (dst, instr) {
         tmp_next_use[dst->name] = UINT_MAX;
      }
   }

   memcpy(state->next_use_start, tmp_next_use,
          ctx->live->definitions_count * sizeof(*tmp_next_use));

   bool progress = false;
   for (unsigned i = 0; i < block->predecessors_count; i++) {
      const struct ir3_block *pred = block->predecessors[i];
      struct ra_spill_block_state *pred_state = &ctx->blocks[pred->index];

      /* Add a large-enough distance in front of edges exiting the loop so that
       * variables that are live-through the loop but not used inside it are
       * prioritized for spilling, as per the paper. This just needs to be
       * larger than the longest path through the loop.
       */
      bool loop_exit = pred->loop_depth < block->loop_depth;
      unsigned block_distance = pred_state->cycles + (loop_exit ? 100000 : 0);

      for (unsigned j = 0; j < ctx->live->definitions_count; j++) {
         if (state->next_use_start[j] < UINT_MAX &&
             state->next_use_start[j] + block_distance <
             pred_state->next_use_end[j]) {
            pred_state->next_use_end[j] = state->next_use_start[j] +
               block_distance;
            progress = true;
         }
      }

      foreach_instr (phi, &block->instr_list) {
         if (phi->opc != OPC_META_PHI)
            break;
         if (!phi->srcs[i]->def)
            continue;
         unsigned src = phi->srcs[i]->def->name;
         if (phi->dsts[0]->next_use < UINT_MAX &&
             phi->dsts[0]->next_use + block_distance <
             pred_state->next_use_end[src]) {
            pred_state->next_use_end[src] = phi->dsts[0]->next_use +
               block_distance;
            progress = true;
         }
      }
   }

   return progress;
}

static void
compute_next_distance(struct ra_spill_ctx *ctx, struct ir3 *ir)
{
   for (unsigned i = 0; i < ctx->live->block_count; i++) {
      ctx->blocks[i].next_use_start =
         ralloc_array(ctx, unsigned, ctx->live->definitions_count);
      ctx->blocks[i].next_use_end =
         ralloc_array(ctx, unsigned, ctx->live->definitions_count);

      for (unsigned j = 0; j < ctx->live->definitions_count; j++) {
         ctx->blocks[i].next_use_start[j] = UINT_MAX;
         ctx->blocks[i].next_use_end[j] = UINT_MAX;
      }
   }

   foreach_block (block, &ir->block_list) {
      struct ra_spill_block_state *state = &ctx->blocks[block->index];
      state->cycles = 0;
      foreach_instr (instr, &block->instr_list) {
         state->cycles += instr_cycles(instr);
         foreach_dst (dst, instr) {
            dst->spill_slot = ~0;
         }
      }
   }

   unsigned *tmp_next_use =
      ralloc_array(ctx, unsigned, ctx->live->definitions_count);

   bool progress = true;
   while (progress) {
      progress = false;
      foreach_block_rev (block, &ir->block_list) {
         progress |= compute_block_next_distance(ctx, block, tmp_next_use);
      }
   }
}'''

    new_cbnd = '''static inline uint8_t
spill_pack_dist(unsigned d)
{
   return d == UINT_MAX ? 255u : (d >= 254u ? 254u : (uint8_t)d);
}

static inline unsigned
spill_unpack_dist(uint8_t v)
{
   return v == 255u ? UINT_MAX : (unsigned)v;
}

static bool
compute_block_next_distance(struct ra_spill_ctx *ctx, struct ir3_block *block,
                            uint8_t *tmp_next_use)
{
   struct ra_spill_block_state *state = &ctx->blocks[block->index];
   memcpy(tmp_next_use, state->next_use_end,
          ctx->live->definitions_count * sizeof(*tmp_next_use));

   unsigned cycle = state->cycles;
   foreach_instr_rev (instr, &block->instr_list) {
      ra_foreach_dst (dst, instr) {
         dst->next_use = spill_unpack_dist(tmp_next_use[dst->name]);
      }

      ra_foreach_src (src, instr) {
         src->next_use = spill_unpack_dist(tmp_next_use[src->def->name]);
      }

      cycle -= instr_cycles(instr);

      if (instr->opc == OPC_META_PARALLEL_COPY) {
         ra_foreach_src_n (src, i, instr) {
            if (src->def->merge_set == instr->dsts[i]->merge_set &&
                src->def->merge_set_offset == instr->dsts[i]->merge_set_offset) {
               tmp_next_use[src->def->name] =
                  tmp_next_use[instr->dsts[i]->name];
            } else {
               tmp_next_use[src->def->name] = spill_pack_dist(cycle);
            }
         }
      } else if (instr->opc != OPC_META_PHI) {
         ra_foreach_src (src, instr) {
            tmp_next_use[src->def->name] = spill_pack_dist(cycle);
         }
      }

      ra_foreach_dst (dst, instr) {
         tmp_next_use[dst->name] = 255u;
      }
   }

   memcpy(state->next_use_start, tmp_next_use,
          ctx->live->definitions_count * sizeof(*tmp_next_use));

   bool progress = false;
   for (unsigned i = 0; i < block->predecessors_count; i++) {
      const struct ir3_block *pred = block->predecessors[i];
      struct ra_spill_block_state *pred_state = &ctx->blocks[pred->index];

      bool loop_exit = pred->loop_depth < block->loop_depth;
      unsigned block_distance = pred_state->cycles + (loop_exit ? 128u : 0u);

      for (unsigned j = 0; j < ctx->live->definitions_count; j++) {
         uint8_t s = state->next_use_start[j];
         if (s < 255u) {
            uint8_t cand = spill_pack_dist((unsigned)s + block_distance);
            if (cand < pred_state->next_use_end[j]) {
               pred_state->next_use_end[j] = cand;
               progress = true;
            }
         }
      }

      foreach_instr (phi, &block->instr_list) {
         if (phi->opc != OPC_META_PHI)
            break;
         if (!phi->srcs[i]->def)
            continue;
         unsigned src = phi->srcs[i]->def->name;
         if (phi->dsts[0]->next_use < UINT_MAX) {
            uint8_t cand = spill_pack_dist(phi->dsts[0]->next_use + block_distance);
            if (cand < pred_state->next_use_end[src]) {
               pred_state->next_use_end[src] = cand;
               progress = true;
            }
         }
      }
   }

   return progress;
}

static bool
compute_next_distance(struct ra_spill_ctx *ctx, struct ir3 *ir)
{
   size_t defs = ctx->live->definitions_count;
   size_t blks = ctx->live->block_count;
   size_t total = blks * defs * 2u;
   uint8_t *flat = total ? ralloc_array(ctx, uint8_t, total) : NULL;
   if (total && !flat)
      return false;
   if (total)
      memset(flat, 0xff, total);
   for (unsigned i = 0; i < ctx->live->block_count; i++) {
      ctx->blocks[i].next_use_start = flat + (size_t)i * defs * 2u;
      ctx->blocks[i].next_use_end = flat + (size_t)i * defs * 2u + defs;
   }

   foreach_block (block, &ir->block_list) {
      struct ra_spill_block_state *state = &ctx->blocks[block->index];
      state->cycles = 0;
      foreach_instr (instr, &block->instr_list) {
         state->cycles += instr_cycles(instr);
         foreach_dst (dst, instr) {
            dst->spill_slot = ~0;
         }
      }
   }

   uint8_t *tmp_next_use =
      ralloc_array(ctx, uint8_t, ctx->live->definitions_count);
   if (defs && !tmp_next_use)
      return false;

   bool progress = true;
   while (progress) {
      progress = false;
      foreach_block_rev (block, &ir->block_list) {
         progress |= compute_block_next_distance(ctx, block, tmp_next_use);
      }
   }
   return true;
}'''
    stxt = must_replace(stxt, old_cbnd, new_cbnd, 'compute_block_next_distance/compute_next_distance')

    stxt = must_replace(
        stxt,
        '''      interval->next_use_distance =
         ctx->blocks[block->index].next_use_start[def->name];''',
        '''      interval->next_use_distance =
         spill_unpack_dist(ctx->blocks[block->index].next_use_start[def->name]);''',
        'handle_live_in next_use_start unpack',
    )

    stxt = must_replace(
        stxt,
        '''bool
ir3_spill(struct ir3 *ir, struct ir3_shader_variant *v,
          struct ir3_liveness **live,
          const struct ir3_pressure *limit_pressure)
{
   void *mem_ctx = ralloc_parent(*live);''',
        '''bool
ir3_spill(struct ir3 *ir, struct ir3_shader_variant *v,
          struct ir3_liveness **live,
          const struct ir3_pressure *limit_pressure)
{
   if ((uint64_t)(*live)->block_count * (uint64_t)(*live)->definitions_count > 600000000ULL)
      return false;

   void *mem_ctx = ralloc_parent(*live);''',
        'ir3_spill cap',
    )

    stxt = must_replace(
        stxt,
        '   compute_next_distance(ctx, ir);',
        '   if (!compute_next_distance(ctx, ir)) { ralloc_free(ctx); return false; }',
        'compute_next_distance call',
    )
    spill_c.write_text(stxt)

    ra_c = mesa_src / 'src/freedreno/ir3/ir3_ra.c'
    rtxt = ra_c.read_text()
    old_ra = '''      IR3_PASS(v->ir, ir3_spill, v, &live, &limit_pressure);
      ir3_calc_pressure(v, live, &max_pressure);'''
    new_ra = '''      if (!IR3_PASS(v->ir, ir3_spill, v, &live, &limit_pressure))
         goto fail;
      ir3_calc_pressure(v, live, &max_pressure);
      if (max_pressure.full > limit_pressure.full ||
          max_pressure.half > limit_pressure.half)
         goto fail;'''
    if old_ra not in rtxt:
        raise SystemExit('Failed to match IR3_PASS(ir3_spill) in ir3_ra.c')
    ra_c.write_text(rtxt.replace(old_ra, new_ra, 1))

    pipe_cpp = nm_dir / 'cpp/air-to-nir/src/ir3_pipeline.cpp'
    ptxt = pipe_cpp.read_text()
    old_var = '''    struct ir3_shader_variant *v =
        ir3_shader_get_variant(shader, &key, want_binning, opts.capture_disasm, nullptr, nullptr);
    if (!v || !v->bin || v->info.size == 0 || v->info.sizedwords == 0) {'''
    new_var = '''    struct ir3_shader_variant *v =
        ir3_shader_get_variant(shader, &key, want_binning, opts.capture_disasm, nullptr, nullptr);
    if ((!v || !v->bin || v->info.size == 0 || v->info.sizedwords == 0) && spill_retry_nir) {
        struct ir3_shader_options single_opts = sh_opts;
        single_opts.api_wavesize = IR3_SINGLE_ONLY;
        single_opts.real_wavesize = IR3_SINGLE_ONLY;
        struct ir3_shader *s_fb = ir3_shader_from_nir(compiler, spill_retry_nir, &single_opts);
        spill_retry_nir = nullptr;
        if (s_fb) {
            struct ir3_shader_variant *v_fb =
                ir3_shader_get_variant(s_fb, &key, want_binning, opts.capture_disasm, nullptr, nullptr);
            if (v_fb && v_fb->bin && v_fb->info.size > 0 && v_fb->info.sizedwords > 0) {
                ir3_shader_destroy(shader);
                shader = s_fb;
                v = v_fb;
                sh_opts = single_opts;
            } else {
                ir3_shader_destroy(s_fb);
            }
        }
    }
    if (!v || !v->bin || v->info.size == 0 || v->info.sizedwords == 0) {'''
    if old_var not in ptxt:
        raise SystemExit('Failed to match ir3_shader_get_variant in ir3_pipeline.cpp')
    ptxt = ptxt.replace(old_var, new_var, 1)

    # Fast cold boot on giant iOS 27 QuartzCore uber-shaders (>2500 NIR instructions):
    # skip speculative multi-pass optimization clones (which recompiled 4859-block shaders
    # 6-8x in a row = ~60s on boot) while keeping all passes for normal shaders and keeping
    # the wave64 failure fallback intact.
    def must_rep_pipe(old: str, new: str, label: str) -> None:
        nonlocal ptxt
        if old not in ptxt:
            raise SystemExit(f'Failed to match {label} in ir3_pipeline.cpp')
        ptxt = ptxt.replace(old, new, 1)

    must_rep_pipe(
        '''    nir_shader *pre_licm_nir = nullptr;
    bool licm_changed = false;
    if (!legacy_v34_mode() && !s_disable_licm && shader_has_loop(nir)) {''',
        '''    const bool fast_small_shader = nir_instr_count_at_most(nir, 2500u);
    nir_shader *pre_licm_nir = nullptr;
    bool licm_changed = false;
    if (!legacy_v34_mode() && !s_disable_licm && fast_small_shader && shader_has_loop(nir)) {''',
        'pre_licm_nir fast_small_shader guard',
    )
    must_rep_pipe(
        '''    nir_shader *pre_f2f32_phi_nir = nullptr;
    if (!legacy_v34_mode() && shader_has_loop(nir)) {''',
        '''    nir_shader *pre_f2f32_phi_nir = nullptr;
    if (!legacy_v34_mode() && fast_small_shader && shader_has_loop(nir)) {''',
        'pre_f2f32_phi_nir fast_small_shader guard',
    )
    must_rep_pipe(
        '''    nir_shader *pre_hoist_nir =
        (!legacy_v34_mode() &&
         (entry.stage == AirStage::Compute || entry.stage == AirStage::Fragment))''',
        '''    nir_shader *pre_hoist_nir =
        (!legacy_v34_mode() && fast_small_shader &&
         (entry.stage == AirStage::Compute || entry.stage == AirStage::Fragment))''',
        'pre_hoist_nir fast_small_shader guard',
    )
    must_rep_pipe(
        '''    nir_shader *pre_global_ir3_nir =
        (!legacy_v34_mode() &&
         (entry.stage == AirStage::Compute || entry.stage == AirStage::Fragment))''',
        '''    nir_shader *pre_global_ir3_nir =
        (!legacy_v34_mode() && fast_small_shader &&
         (entry.stage == AirStage::Compute || entry.stage == AirStage::Fragment))''',
        'pre_global_ir3_nir fast_small_shader guard',
    )
    must_rep_pipe(
        '''    const bool eligible_occ_clone = eligible_w128_retry || eligible_cs_w8_occ_retry;''',
        '''    const bool eligible_occ_clone = fast_small_shader && (eligible_w128_retry || eligible_cs_w8_occ_retry);''',
        'eligible_occ_clone fast_small_shader guard',
    )
    # NOTE: Keep safe_delay_nir ALWAYS enabled (even on giant >2500-instr Liquid Glass FP16 shaders):
    # ir3_bin_uses_relgpr_a0() triggers a mandatory Adreno FP16 delay-slot correctness workaround.
    must_rep_pipe(
        '''    if (spill_retry_nir) {
        if (v->info.double_threadsize && v->pvtmem_size > 0u) {''',
        '''    if (spill_retry_nir) {
        if (fast_small_shader && v->info.double_threadsize && v->pvtmem_size > 0u) {''',
        'spill_retry_nir speculative guard',
    )
    pipe_cpp.write_text(ptxt)

    # Persistent iOS disk shader cache fix in NativeAdrenoMetalV2.mm:
    # 1) Never route iOS daemons (backboardd) into volatile /private/var/tmp/NativeAdrenoMetal.cache/air-v3
    #    (which launchd dirs_cleaner wipes on every reboot).
    # 2) On iOS (!TARGET_OS_OSX), always try persistent ~/Library/Caches/<ident>/<subName> and
    #    /private/var/mobile/Library/Caches/<ident>/<subName> FIRST before NSTemporaryDirectory().
    mm_path = nm_dir / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
    mmtxt = mm_path.read_text()

    def must_rep_mm(old: str, new: str, label: str) -> None:
        nonlocal mmtxt
        if old not in mmtxt:
            raise SystemExit(f'Failed to match {label} in NativeAdrenoMetalV2.mm')
        mmtxt = mmtxt.replace(old, new, 1)

    must_rep_mm(
        '''    const BOOL darwinCacheVolatile = darwinCache.length == 0 || [darwinCache containsString:@"/tmp/"] ||
                                     [darwinCache hasSuffix:@"/tmp"];
    if (darwinCacheVolatile) {
        NSString *home = NSHomeDirectory();
        const char *prog = getprogname();
        NSString *ident = bundleId.length > 0 ? bundleId
                        : (prog && prog[0] ? [@"com.apple." stringByAppendingString:@(prog)] : nil);
        if (home.length > 1 && ident.length > 0 && ![home containsString:@"/tmp"]) {
            NSString *dir = [[[[home stringByAppendingPathComponent:@"Library"]
                               stringByAppendingPathComponent:@"Caches"]
                              stringByAppendingPathComponent:ident]
                             stringByAppendingPathComponent:subName];
            if (tryDir(dir, nullptr, NO)) return dir;
        }
    }''',
        '''    const BOOL darwinCacheVolatile = darwinCache.length == 0 || [darwinCache containsString:@"/tmp/"] ||
                                     [darwinCache hasSuffix:@"/tmp"];
    {
        NSString *home = NSHomeDirectory();
        const char *prog = getprogname();
        NSString *ident = bundleId.length > 0 ? bundleId
                        : (prog && prog[0] ? [@"com.apple." stringByAppendingString:@(prog)] : nil);
#if !TARGET_OS_OSX
        const BOOL tryPersistentHome = YES;
#else
        const BOOL tryPersistentHome = darwinCacheVolatile;
#endif
        if (tryPersistentHome && ident.length > 0) {
            NSString *verSub = [subName stringByAppendingString:@"-safe2"];
            if (home.length > 1 && ![home containsString:@"/tmp"] && ![home isEqualToString:@"/var/empty"]) {
                NSString *dir = [[[[home stringByAppendingPathComponent:@"Library"]
                                   stringByAppendingPathComponent:@"Caches"]
                                  stringByAppendingPathComponent:ident]
                                 stringByAppendingPathComponent:verSub];
                if (tryDir(dir, nullptr, NO)) return dir;
            }
#if !TARGET_OS_OSX
            NSString *mobileDir = [[@"/private/var/mobile/Library/Caches" stringByAppendingPathComponent:ident]
                                   stringByAppendingPathComponent:verSub];
            if (tryDir(mobileDir, nullptr, NO)) return mobileDir;
#endif
        }
    }''',
        'iOS persistent Library/Caches priority',
    )
    must_rep_mm(
        '''        const uid_t euid = geteuid();
        if ((euid == 88u || euid == 0u) &&
            access("/private/var/tmp/NativeAdrenoMetal.cache", W_OK | X_OK) == 0) {''',
        '''#if TARGET_OS_OSX
        const uid_t euid = geteuid();
        if ((euid == 88u || euid == 0u) &&
            access("/private/var/tmp/NativeAdrenoMetal.cache", W_OK | X_OK) == 0) {''',
        'sysWrite TARGET_OS_OSX open',
    )
    must_rep_mm(
        '''                if (len > 0 && len < sizeof(sCacheDir)) {
                    memcpy(sCacheDir, utf8, len + 1u);
                    sCacheEnabled = YES;
                    return;
                }
            }
        }

        // Prefer reboot-persistent per-user cache directories first''',
        '''                if (len > 0 && len < sizeof(sCacheDir)) {
                    memcpy(sCacheDir, utf8, len + 1u);
                    sCacheEnabled = YES;
                    return;
                }
            }
        }
#endif

        // Prefer reboot-persistent per-user cache directories first''',
        'sysWrite TARGET_OS_OSX close',
    )
    must_rep_mm(
        '''__attribute__((constructor)) static void nm_v2_init_ca_pacing_from_bootargs(void) {''',
        '''static BOOL (*gOrigInitBLControl)(id, SEL, long long) = nullptr;
static BOOL (*gOrigSetPropForKeyClient)(id, SEL, id, id, id) = nullptr;
static id (*gOrigCopyPropForKeyClient)(id, SEL, id, id) NS_RETURNS_RETAINED = nullptr;
static id (*gOrigCopyPropForKey)(id, SEL, id) NS_RETURNS_RETAINED = nullptr;
static void (*gOrigSendNotifForKeyVal)(id, SEL, id, id) = nullptr;
static io_service_t gDadaBlService = IO_OBJECT_NULL;
static std::atomic<uint32_t> gDadaBlBridgeLogs{0};
static std::atomic<float> gDadaLastBrightness01{0.38f};

static NSDictionary *dada_make_bl_dict(id orig) {
    const float b = gDadaLastBrightness01.load(std::memory_order_relaxed);
    const float nits = 2.0f + b * 498.0f;
    if ([orig isKindOfClass:[NSDictionary class]]) {
        NSMutableDictionary *mut = [static_cast<NSDictionary *>(orig) mutableCopy];
        mut[@"Brightness"] = @(b);
        mut[@"Nits"] = @(nits);
        mut[@"NitsPhysical"] = @(nits);
        return [mut copy];
    }
    return @{@"Brightness": @(b), @"Nits": @(nits), @"NitsPhysical": @(nits)};
}

static void dada_send_bl_q16(float level01, NSString *key, id rawVal, bool rememberSlider) {
    if (level01 < 0.0f) level01 = 0.0f;
    if (level01 > 1.0f) level01 = 1.0f;
    if (rememberSlider) {
        gDadaLastBrightness01.store(level01, std::memory_order_relaxed);
    }
    const int32_t q16 = static_cast<int32_t>(level01 * 65536.0f + 0.5f);
    if (gDadaBlService == IO_OBJECT_NULL) {
        gDadaBlService = IOServiceGetMatchingService(static_cast<mach_port_t>(0),
                                                     IOServiceMatching("AppleARMBacklight"));
        if (gDadaBlService == IO_OBJECT_NULL) {
            gDadaBlService = IOServiceGetMatchingService(static_cast<mach_port_t>(0),
                                                         IOServiceMatching("IOMobileFramebufferLegacy"));
        }
    }
    kern_return_t kr = KERN_FAILURE;
    using SetPropFn = kern_return_t (*)(io_registry_entry_t, CFStringRef, CFTypeRef);
    static SetPropFn sSetProp = reinterpret_cast<SetPropFn>(dlsym(RTLD_DEFAULT, "IORegistryEntrySetCFProperty"));
    if (gDadaBlService != IO_OBJECT_NULL && sSetProp != nullptr) {
        NSNumber *num = @(q16);
        kr = sSetProp(gDadaBlService, CFSTR("IOMFBBrightnessLevel"), (__bridge CFTypeRef)num);
    }
    const uint32_t n = gDadaBlBridgeLogs.fetch_add(1u, std::memory_order_relaxed);
    if (n < 16u || kr != KERN_SUCCESS) {
        os_log(nm_v2_os_log(), "dada-bl-bridge: key=%{public}@ val=%{public}@ q16=%d svc=0x%x kr=0x%x",
               key, rawVal, q16, static_cast<unsigned>(gDadaBlService), static_cast<unsigned>(kr));
    }
}

static BOOL dada_hook_initBLControl(id self, SEL _cmd, long long mode) {
    os_log(nm_v2_os_log(), "dada-bl-bridge: initBLControl:%lld -> %lld", mode, mode == 3 ? 1LL : mode);
    return gOrigInitBLControl ? gOrigInitBLControl(self, _cmd, mode == 3 ? 1LL : mode) : NO;
}

static BOOL dada_hook_setPropForKeyClient(id self, SEL _cmd, id prop, id key, id client) {
    BOOL handledDisplayBrt = NO;
    if ([key isKindOfClass:[NSString class]]) {
        NSString *k = static_cast<NSString *>(key);
        if ([k isEqualToString:@"DisplayBrightness"] || [k isEqualToString:@"DisplayBrightness2"]) {
            if ([prop isKindOfClass:[NSDictionary class]]) {
                id b = [static_cast<NSDictionary *>(prop) objectForKey:@"Brightness"];
                if ([b isKindOfClass:[NSNumber class]]) {
                    dada_send_bl_q16([static_cast<NSNumber *>(b) floatValue], k, prop, true);
                    handledDisplayBrt = YES;
                }
            } else if ([prop isKindOfClass:[NSNumber class]]) {
                dada_send_bl_q16([static_cast<NSNumber *>(prop) floatValue], k, prop, true);
                handledDisplayBrt = YES;
            }
        } else if ([k isEqualToString:@"DisplayBrightnessFactor"] ||
                   [k isEqualToString:@"DisplayBrightnessFactorWithFade"]) {
            if ([prop isKindOfClass:[NSNumber class]]) {
                const float f = [static_cast<NSNumber *>(prop) floatValue];
                if (f <= 0.001f) dada_send_bl_q16(0.0f, k, prop, false);
            }
        }
    }
    const BOOL origOk = gOrigSetPropForKeyClient ? gOrigSetPropForKeyClient(self, _cmd, prop, key, client) : NO;
    if (handledDisplayBrt) {
        if (gOrigSendNotifForKeyVal) {
            gOrigSendNotifForKeyVal(self, sel_registerName("sendNotificationForKey:withValue:"),
                                    key, dada_make_bl_dict(prop));
        }
        return YES;
    }
    return origOk;
}

static NS_RETURNS_RETAINED id dada_hook_copyPropForKeyClient(id self, SEL _cmd, id key, id client) {
    id orig = gOrigCopyPropForKeyClient ? gOrigCopyPropForKeyClient(self, _cmd, key, client) : nil;
    if ([key isKindOfClass:[NSString class]]) {
        NSString *k = static_cast<NSString *>(key);
        if ([k isEqualToString:@"DisplayBrightness"] || [k isEqualToString:@"DisplayBrightness2"]) {
            return dada_make_bl_dict(orig);
        }
    }
    return orig;
}

static NS_RETURNS_RETAINED id dada_hook_copyPropForKey(id self, SEL _cmd, id key) {
    id orig = gOrigCopyPropForKey ? gOrigCopyPropForKey(self, _cmd, key) : nil;
    if ([key isKindOfClass:[NSString class]]) {
        NSString *k = static_cast<NSString *>(key);
        if ([k isEqualToString:@"DisplayBrightness"] || [k isEqualToString:@"DisplayBrightness2"]) {
            return dada_make_bl_dict(orig);
        }
    }
    return orig;
}

static void dada_hook_sendNotifForKeyVal(id self, SEL _cmd, id key, id val) {
    if ([key isKindOfClass:[NSString class]]) {
        NSString *k = static_cast<NSString *>(key);
        if ([k isEqualToString:@"DisplayBrightness"] || [k isEqualToString:@"DisplayBrightness2"]) {
            val = dada_make_bl_dict(val);
        }
    }
    if (gOrigSendNotifForKeyVal) gOrigSendNotifForKeyVal(self, _cmd, key, val);
}

static void dada_install_corebrightness_bridge(void) {
    @autoreleasepool {
        dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
        Class cls = objc_getClass("BrightnessSystemInternal");
        if (!cls) {
            os_log(nm_v2_os_log(), "dada-bl-bridge: BrightnessSystemInternal not found");
            return;
        }
        if (Method m = class_getInstanceMethod(cls, sel_registerName("initBLControl:"))) {
            gOrigInitBLControl = reinterpret_cast<decltype(gOrigInitBLControl)>(
                method_setImplementation(m, reinterpret_cast<IMP>(dada_hook_initBLControl)));
        }
        if (Method m = class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:client:"))) {
            gOrigSetPropForKeyClient = reinterpret_cast<decltype(gOrigSetPropForKeyClient)>(
                method_setImplementation(m, reinterpret_cast<IMP>(dada_hook_setPropForKeyClient)));
        }
        if (Method m = class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:client:"))) {
            gOrigCopyPropForKeyClient = reinterpret_cast<decltype(gOrigCopyPropForKeyClient)>(
                method_setImplementation(m, reinterpret_cast<IMP>(dada_hook_copyPropForKeyClient)));
        }
        if (Method m = class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:"))) {
            gOrigCopyPropForKey = reinterpret_cast<decltype(gOrigCopyPropForKey)>(
                method_setImplementation(m, reinterpret_cast<IMP>(dada_hook_copyPropForKey)));
        }
        if (Method m = class_getInstanceMethod(cls, sel_registerName("sendNotificationForKey:withValue:"))) {
            gOrigSendNotifForKeyVal = reinterpret_cast<decltype(gOrigSendNotifForKeyVal)>(
                method_setImplementation(m, reinterpret_cast<IMP>(dada_hook_sendNotifForKeyVal)));
        }
        os_log(nm_v2_os_log(), "dada-bl-bridge: installed init=%d set=%d copyC=%d copy=%d notif=%d",
               gOrigInitBLControl != nullptr, gOrigSetPropForKeyClient != nullptr,
               gOrigCopyPropForKeyClient != nullptr, gOrigCopyPropForKey != nullptr,
               gOrigSendNotifForKeyVal != nullptr);
    }
}

__attribute__((constructor)) static void nm_v2_init_ca_pacing_from_bootargs(void) {
    {
        char a830Args[2048] = {};
        size_t a830Sz = sizeof(a830Args) - 1;
        if (sysctlbyname("kern.bootargs", a830Args, &a830Sz, nullptr, 0) == 0) {
            if (const char *tok = nm_v2_bootarg_token(a830Args, "a830-safe=")) {
                const unsigned long mask = strtoul(tok + 10, nullptr, 0);
                if (mask & 1u) setenv("NM_A830_CONCURRENT_BIN", "0", 1);
                if (mask & 2u) setenv("NATIVE_METAL_DISABLE_HW_VSC", "1", 1);
                if (mask & 4u) {
                    setenv("NATIVE_METAL_DISABLE_A830_GENERIC_CLEAR", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_A750_GENERIC_CLEAR", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_SYSMEM_CLEAR_CLIP", "1", 1);
                }
                if (mask & 8u) {
                    setenv("NATIVE_METAL_DISABLE_LAZY_PASS_SYNC", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_FAST_SYNC", "1", 1);
                    setenv("NM_A830_NO_PC1_WFI", "1", 1);
                }
                if (mask & 16u) {
                    setenv("NATIVE_METAL_DISABLE_A750_LINEAR_FB_GMEM", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_A750_FB_VSC", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_VSC_EMPTY_TILE_SKIP", "1", 1);
                    setenv("NATIVE_METAL_NO_DEFER_FB_SYNC", "1", 1);
                }
                if (mask & 32u) setenv("NM_DISABLE_A830_FASTPATH", "1", 1);
                if (mask & 64u) setenv("NATIVE_METAL_PREFER_SYSMEM_1X", "1", 1);
                if (mask & 128u) {
                    setenv("NM_A830_NO_SUBPASS_FENCE", "1", 1);
                    setenv("NATIVE_METAL_FB_FETCH_PER_DRAW_WFI", "1", 1);
                }
                if (mask & 256u) setenv("NM_V2_DISABLE_BB_ASYNC", "1", 1);
                if (mask & 512u) {
                    setenv("NATIVE_METAL_DISABLE_A830_TURNIP_AUTOTUNE", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_A830_SYSMEM_FBFETCH_1DRAW", "1", 1);
                    setenv("NATIVE_METAL_TILE_END_WFI", "1", 1);
                }
                if (mask & 1024u) {
                    setenv("NATIVE_METAL_DISABLE_UBWC", "1", 1);
                    setenv("NM_A830_NO_PRIVATE_UBWC", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_A830_DEPTH_UBWC", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_D32FS8_UBWC", "1", 1);
                }
                if (mask & 2048u) {
                    setenv("NATIVE_METAL_DISABLE_HEAP_TILED", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_TILED_MIPS", "1", 1);
                }
                if (mask & 4096u) {
                    setenv("NM_DISABLE_SDS", "1", 1);
                    setenv("NM_DISABLE_BINNING_VS", "1", 1);
                    setenv("NM_DISABLE_UBER_SPEC", "1", 1);
                    setenv("NM_A830_NO_PC4A_UBO", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_EMPTY_PASS_ELIDE", "1", 1);
                    setenv("NATIVE_METAL_DISABLE_INLINE_FB_LOAD", "1", 1);
                }
                if (mask & 8192u) {
                    setenv("NM_A830_NO_WS_ASYNC_SUBMIT", "1", 1);
                    setenv("NM_V2_WS_INLINE_COMMIT", "1", 1);
                    setenv("NM_V2_WS_SYNC_CAW", "1", 1);
                    setenv("NM_V2_DISABLE_BB_ASYNC", "1", 1);
                }
                if (mask & 16384u) {
                    setenv("NATIVE_METAL_SINGLE_SAMPLE", "0", 1);
                }
            }
            if (nm_v2_bootarg_token(a830Args, "a830-trace=1") != nullptr) {
                setenv("NM_A830_CC_TRACE", "1", 1);
            }
        }
    }
    if (const char *p = getprogname(); p != nullptr && strcmp(p, "backboardd") == 0) {
        dada_install_corebrightness_bridge();
    }''',
        'a830-safe boot-arg kill-switches',
    )
    must_rep_mm(
        '''- (void)endEncoding {
    if (_ended) return;
    NM_CPUPROF_SCOPE(kNmProfEndEnc);''',
        '''- (void)endEncoding {
    if (_ended) return;
    static const BOOL sCcTrace = []() -> BOOL {
        const char *e = getenv("NM_A830_CC_TRACE");
        return (e && e[0] != '\\0' && e[0] != '0' && nm_v2_is_window_server_proc()) ? YES : NO;
    }();
    if (__builtin_expect(sCcTrace, 0)) {
        static std::atomic<uint64_t> sTraceWinSec{0};
        static std::atomic<uint32_t> sTraceWinCnt{0};
        const uint64_t sec = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 2000000000ULL;
        uint64_t prev = sTraceWinSec.load(std::memory_order_relaxed);
        if (sec != prev && sTraceWinSec.compare_exchange_strong(prev, sec, std::memory_order_relaxed)) {
            sTraceWinCnt.store(0u, std::memory_order_relaxed);
        }
        const uint32_t seq = sTraceWinCnt.fetch_add(1u, std::memory_order_relaxed);
        if (seq < 48u) {
            NMV2Texture *c0 = _colorAttachments[0];
            const MTLScissorRect sc = (_slots && _scissorCount > 0u) ? _slots->scissors[0] : MTLScissorRect{0, 0, 0, 0};
            os_log(nm_v2_os_log(),
                   "cc-rp #%u %ux%u c=%u ds=%u m=%u c0(f=%u mf=%lu l=%u %lux%lu ld=%u st=%u ios=%d) res=0x%x fb=0x%x full=%d sc=(%lu,%lu %lux%lu) cbD=%u",
                   seq, _savedRp.render_width, _savedRp.render_height, _savedRp.color_count, _savedRp.has_depth_stencil,
                   _savedRp.render_mode, c0 ? (unsigned)c0->_nmPixelFormat : 0u,
                   c0 ? (unsigned long)c0->_desc.pixelFormat : 0ul, c0 ? (unsigned)c0->_layout : 0u,
                   c0 ? (unsigned long)c0->_desc.width : 0ul, c0 ? (unsigned long)c0->_desc.height : 0ul,
                   _savedRp.color_count > 0u ? (unsigned)_savedRp.colors[0].load_action : 0u,
                   _savedRp.color_count > 0u ? (unsigned)_savedRp.colors[0].store_action : 0u,
                   (c0 && (c0->_iosurface || c0->_iosurfaceRoot || c0->_iosurfaceShadowRoot)) ? 1 : 0,
                   _savedResolveMask, _fbDirtyMask, (int)_fbDirtyFullRt,
                   (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height,
                   _cmdBuf ? _cmdBuf->_diagDrawCount : 0u);
        }
    }
    NM_CPUPROF_SCOPE(kNmProfEndEnc);''',
        'a830-trace backboardd render pass tracer',
    )
    must_rep_mm(
        '''            _lastPendingDrawIb = ib;
            _fbDirtyMask |= _pipeline->_fsColorWriteMask;
            _cmdBuf->_diagDrawCount += 1u;''',
        '''            _lastPendingDrawIb = ib;
            if (_pipeline->_fsColorWriteMask != 0u) {
                _fbDirtyMask |= _pipeline->_fsColorWriteMask;
                _fbDirtyFullRt = YES;
                _fbDirtyRectCount = 0u;
            }
            _cmdBuf->_diagDrawCount += 1u;''',
        'fast-path indexed draw _fbDirtyFullRt tracking',
    )
    mm_path.write_text(mmtxt)

    # Adreno 830 FB-fetch raster-order & unaligned partial LINEAR clear correctness fixes:
    emit_path = nm_dir / 'cpp/pm4-a740/src/emitter.cpp'
    etxt = emit_path.read_text()
    def must_rep_file(txt: str, old: str, new: str, label: str) -> str:
        if old not in txt:
            raise SystemExit(f'Failed to match {label}')
        return txt.replace(old, new, 1)
    etxt = must_rep_file(
        etxt,
        '''                    const bool want_flush =
                        pstate.pass_raster_order_feedback || (reads_fb && pstate.pass_has_ubwc_color);''',
        '''                    const bool want_flush =
                        pstate.pass_raster_order_feedback || reads_fb;''',
        'emitter.cpp SYSMEM FB-fetch want_flush',
    )
    etxt = must_rep_file(
        etxt,
        '''                            const bool gmem_fb_order = raster_order_feedback;''',
        '''                            const bool gmem_fb_order = raster_order_feedback || (gmem_fb_fetch_mask != 0u);''',
        'emitter.cpp GMEM FB-fetch gmem_fb_order',
    )
    etxt = must_rep_file(
        etxt,
        '''                    cur_pass_state.pass_raster_order_feedback = raster_order_feedback;
                    cur_pass_state.single_prim_flush_active = raster_order_feedback;''',
        '''                    cur_pass_state.pass_raster_order_feedback = raster_order_feedback;
                    cur_pass_state.single_prim_flush_active = sys_fb_raster_order;''',
        'emitter.cpp single_prim_flush_active init',
    )
    emit_path.write_text(etxt)

    sys3d_path = nm_dir / 'cpp/pm4-a740/src/sysmem_3d.cpp'
    s3txt = sys3d_path.read_text()
    s3txt = must_rep_file(
        s3txt,
        '''    if (att.layout == NM_LAYOUT_TILED_6_3) {
        return (clear_w % 16u) == 0u && (clear_h % 4u) == 0u;
    }''',
        '''    if (att.layout == NM_LAYOUT_TILED_6_3 || att.layout == NM_LAYOUT_LINEAR) {
        return (clear_w % 16u) == 0u && (clear_h % 4u) == 0u;
    }''',
        'sysmem_3d.cpp LINEAR generic clear alignment',
    )
    sys3d_path.write_text(s3txt)

    # Critical Adreno 830 fix: prepare_submit_ib_segments_with_manifest (the production raw-tunnel
    # submit path) must accept CP_SET_AMBLE(BIN_PREAMBLE) IB2 patches identically to submit_ibs_internal.
    rust_be_path = nm_dir / 'rust/backend-xnu-adreno/src/lib.rs'
    rbtxt = rust_be_path.read_text()
    rbtxt = must_rep_file(
        rbtxt,
        '''                            let pkt_span = if ib1_off.checked_add(3).is_some_and(|e| e <= ib1_words.len())
                                && ib1_words[ib1_off - 1] == CP_INDIRECT_BUFFER_PKT7_HDR_3
                                && ib1_words[ib1_off + 2] == p.ib2_word_count
                            {
                                Some((ib1_off - 1, ib1_off + 3))
                            } else if ib1_off >= 2
                                && ib1_words[ib1_off - 2] == CP_LOAD_STATE6_FRAG_PKT7_HDR_3''',
        '''                            let pkt_span = if ib1_off.checked_add(3).is_some_and(|e| e <= ib1_words.len())
                                && ib1_words[ib1_off - 1] == CP_INDIRECT_BUFFER_PKT7_HDR_3
                                && ib1_words[ib1_off + 2] == p.ib2_word_count
                            {
                                Some((ib1_off - 1, ib1_off + 3))
                            } else if ib1_off.checked_add(3).is_some_and(|e| e <= ib1_words.len())
                                && ib1_words[ib1_off - 1] == CP_SET_AMBLE_PKT7_HDR_3
                                && (ib1_words[ib1_off + 2] & 0x000F_FFFF) == p.ib2_word_count
                                && ((ib1_words[ib1_off + 2] >> 20) & 0x3) <= 2
                                && (ib1_words[ib1_off + 2] & 0xFFC0_0000) == 0
                            {
                                Some((ib1_off - 1, ib1_off + 3))
                            } else if ib1_off >= 2
                                && ib1_words[ib1_off - 2] == CP_LOAD_STATE6_FRAG_PKT7_HDR_3''',
        'backend-xnu-adreno prepare_submit_ib_segments_with_manifest CP_SET_AMBLE',
    )
    rust_be_path.write_text(rbtxt)
    print('Applied ir3_spill 4x compaction, fast-compile guard (>2500 instrs), persistent iOS shader cache, A830 FB-fetch/clear, and CP_SET_AMBLE prepare_submit fixes', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--unixnu', type=Path, required=True, help='UniXNU checkout root')
    parser.add_argument('--a830-patches', type=Path, required=True, help='chashaochang/NativeMetal-Adreno830 checkout')
    parser.add_argument('--trustcache', type=Path, required=True, help='Base IPSW trustcache.bin')
    parser.add_argument('--work', type=Path, required=True, help='Scratch build dir')
    parser.add_argument('--out', type=Path, required=True, help='Output artifact dir')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    args = parser.parse_args()

    unixnu = args.unixnu.resolve()
    patches_repo = args.a830_patches.resolve()
    work = args.work.resolve()
    out = args.out.resolve()
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)

    sdk = capture(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'])
    clang = capture(['xcrun', '--sdk', 'iphoneos', '--find', 'clang'])
    clangxx = capture(['xcrun', '--sdk', 'iphoneos', '--find', 'clang++'])
    ar = capture(['xcrun', '--sdk', 'iphoneos', '--find', 'ar'])
    strip = capture(['xcrun', '--sdk', 'iphoneos', '--find', 'strip'])
    otool = capture(['xcrun', '--sdk', 'iphoneos', '--find', 'otool'])
    codesign = shutil.which('codesign') or '/usr/bin/codesign'
    llvm_as = find_llvm_tool('llvm-as')
    llvm_objcopy = find_llvm_tool('llvm-objcopy')
    bison = find_bison()
    cargo = shutil.which('cargo') or str(Path.home() / '.cargo/bin/cargo')
    print(f'SDK={sdk}\nclang={clang}\nllvm-as={llvm_as}\nllvm-objcopy={llvm_objcopy}\nbison={bison}', flush=True)

    # 1. Prepare patched NativeMetal (9ab2d5a + NativeMetal.patch + shader headers) & Mesa (85fda3b + Mesa.patch)
    nm_dir = work / 'NativeMetal'
    mesa_src = work / 'mesa'
    fetch_commit(nm_dir, 'https://github.com/UniXNU/NativeMetal.git', NM_COMMIT)
    run(['git', '-C', nm_dir, 'apply', '--whitespace=nowarn', patches_repo / 'patches/NativeMetal.patch'])
    generate_shader_headers(patches_repo / 'patches/shaders', nm_dir / 'objc/NativeAdrenoMetalV2', llvm_as)

    fetch_commit(mesa_src, MESA_MIRROR, MESA_COMMIT)
    run(['git', '-C', mesa_src, 'apply', '--whitespace=nowarn', patches_repo / 'patches/Mesa.patch'])
    patch_ir3_spill_safety(mesa_src, nm_dir)

    # 2. Cross-build 11 arm64e iOS 27 Mesa Freedreno/IR3 compiler archives
    venv = work / 'mesa-venv'
    venv_py = venv / 'bin/python'
    if not venv_py.is_file():
        run([sys.executable, '-m', 'venv', venv])
        run([venv_py, '-m', 'pip', 'install', '-q', 'meson', 'mako', 'markupsafe', 'packaging', 'pyyaml', 'ply'])

    mesa_build = work / 'mesa-build'
    flags = ['-target', TRIPLE, '-isysroot', sdk, '-O2', '-DNDEBUG']
    cross = work / 'ios27-mesa.cross'
    cross.write_text(
        f"[binaries]\nc = {clang!r}\ncpp = {clangxx!r}\nobjc = {clang!r}\nar = {ar!r}\nstrip = {strip!r}\n"
        f"pkg-config = '/usr/bin/false'\n"
        "[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n"
        "[properties]\nneeds_exe_wrapper = true\n[built-in options]\n" +
        ''.join(f'{k} = {flags!r}\n' for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args', 'cpp_link_args', 'objc_link_args'))
    )
    mesa_tools = work / 'mesa-tools/bin'
    mesa_tools.mkdir(parents=True, exist_ok=True)
    bison_link = mesa_tools / 'bison'
    bison_link.unlink(missing_ok=True)
    bison_link.symlink_to(bison)

    mesa_env = {k: v for k, v in os.environ.items() if not k.startswith(('IR3_', 'FD_MESA_', 'NIR_', 'MESA_SHADER_', 'TU_'))}
    mesa_env['PATH'] = f"{mesa_tools}:{venv / 'bin'}:{mesa_env.get('PATH', '')}"
    mesa_env['PYTHONHASHSEED'] = '0'
    mesa_env['MESA_GIT_SHA1_OVERRIDE'] = MESA_COMMIT[:10]
    mesa_env.update(CC=clang, CXX=clangxx, CFLAGS='', CXXFLAGS='', CPPFLAGS='', LDFLAGS='')

    run([
        venv / 'bin/meson', 'setup', mesa_build, mesa_src,
        '--cross-file', cross, '--wrap-mode=nodownload',
        '--buildtype=release', '-Db_ndebug=true',
        '-Dgallium-drivers=', '-Dvulkan-drivers=', '-Dplatforms=',
        '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled',
        '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled',
        '-Dllvm=disabled', '-Dshared-glapi=disabled', '-Dxmlconfig=disabled',
        '-Dshader-cache=disabled', '-Dtools=freedreno', '-Dbuild-tests=false',
        '-Dvideo-codecs=', '-Dlibunwind=disabled', '-Dlmsensors=disabled',
        '-Dvalgrind=disabled', '-Dexpat=disabled', '-Dzstd=disabled', '-Dzlib=disabled',
    ], env=mesa_env)
    run(['ninja', f'-j{args.jobs}', '-C', mesa_build, *MESA_LIBS], env=mesa_env)
    mesa_archives = [mesa_build / rel for rel in MESA_LIBS]

    # 3. Build Rust native-metal-v2-ffi with native arm64e hardware PAC (matching build_a830_ios_bundle.sh)
    cargo_target = work / 'cargo-target'
    target_spec = patches_repo / 'tools/arm64e-apple-ios-pauth.json'
    cargo_env = dict(
        os.environ,
        RUSTC_BOOTSTRAP='1',
        SDKROOT=sdk,
        IPHONEOS_DEPLOYMENT_TARGET='27.0',
        CC_arm64e_apple_ios_pauth=clang,
        CFLAGS_arm64e_apple_ios_pauth=f'-target {TRIPLE} -isysroot {sdk}',
        AR_arm64e_apple_ios_pauth=ar,
        RUSTFLAGS='-Zpointer-authentication=+calls,+return-addresses,+auth-traps,+intrinsics',
    )
    rust_tc = os.environ.get('UNIXNU_RUST_TOOLCHAIN', '').strip()
    tc_args = [f'+{rust_tc}'] if rust_tc else []
    run([
        cargo, *tc_args, 'build', '--release', f'-j{args.jobs}',
        '-Z', 'json-target-spec', '-Z', 'build-std=std,panic_unwind',
        '--target', target_spec,
        '--manifest-path', nm_dir / 'Cargo.toml',
        '-p', 'native-metal-v2-ffi',
        '--target-dir', cargo_target,
    ], env=cargo_env)
    rust_lib = cargo_target / 'arm64e-apple-ios-pauth/release/libnative_metal_v2_ffi.a'

    # 4. Compile cpp/pm4-a740 (A8XX), cpp/air-to-nir, objc/NativeAdrenoMetalV2.mm (A830 0x44050001)
    obj_dir = work / 'objs'
    shutil.rmtree(obj_dir, ignore_errors=True)
    obj_dir.mkdir(parents=True)
    base_flags = ['-target', TRIPLE, '-isysroot', sdk, '-O2', '-DNDEBUG']

    pm4_dir = nm_dir / 'cpp/pm4-a740'
    air_dir = nm_dir / 'cpp/air-to-nir'
    objc_dir = nm_dir / 'objc/NativeAdrenoMetalV2'
    schema_inc = nm_dir / 'schema/include'

    pm4_flags = [
        clangxx, *base_flags, '-std=c++20', '-DNM_PM4_CHIP=A8XX', '-DNM_DEFAULT_CHIP_ID=0x44050001u',
        '-I', schema_inc, '-I', pm4_dir / 'include',
        '-I', pm4_dir / 'third_party/mesa-registers/generated',
        '-I', pm4_dir / 'third_party/mesa-registers',
    ]
    air_flags = [
        clangxx, *base_flags, '-std=c++20',
        '-DNM_AIR_HAS_MESA=1', '-DHAVE_FUNC_ATTRIBUTE_PACKED=1', '-DMESA_DEBUG=0',
        '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
        '-I', schema_inc, '-I', air_dir / 'include', '-I', air_dir / 'src',
        '-isystem', mesa_src / 'include', '-isystem', mesa_src / 'src',
        '-isystem', mesa_src / 'src/compiler', '-isystem', mesa_src / 'src/compiler/nir',
        '-isystem', mesa_src / 'src/freedreno', '-isystem', mesa_src / 'src/freedreno/common',
        '-isystem', mesa_src / 'src/freedreno/ir3', '-isystem', mesa_src / 'src/freedreno/isa',
        '-isystem', mesa_src / 'src/freedreno/registers',
        '-isystem', mesa_build / 'src', '-isystem', mesa_build / 'src/compiler',
        '-isystem', mesa_build / 'src/compiler/nir', '-isystem', mesa_build / 'src/freedreno/common',
        '-isystem', mesa_build / 'src/freedreno/ir3', '-isystem', mesa_build / 'src/freedreno/isa',
        '-isystem', mesa_build / 'src/freedreno/registers/adreno',
        '-isystem', mesa_build / 'src/util', '-isystem', mesa_build / 'src/util/format',
    ]

    compile_jobs = []
    pm4_objs, air_objs = [], []
    for src in sorted((pm4_dir / 'src').glob('*.cpp')):
        obj = obj_dir / f'pm4_{src.stem}.o'
        pm4_objs.append(obj)
        compile_jobs.append([*pm4_flags, '-c', src, '-o', obj])
    for src in sorted((air_dir / 'src').glob('*.cpp')):
        obj = obj_dir / f'air_{src.stem}.o'
        air_objs.append(obj)
        compile_jobs.append([*air_flags, '-c', src, '-o', obj])

    with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
        list(pool.map(run, compile_jobs))

    objc_obj = obj_dir / 'NativeAdrenoMetalV2.o'
    run([
        clangxx, *base_flags, '-std=c++20', '-fobjc-arc', '-fno-objc-msgsend-selector-stubs',
        '-Wno-deprecated-declarations', '-DNM_PM4_CHIP=A8XX', '-DNM_DEFAULT_CHIP_ID=0x44050001u',
        '-I', unixnu / 'drivers/Adreno740',
        '-I', unixnu / 'drivers/GopFramebuffer',
        '-I', schema_inc,
        '-I', pm4_dir / 'include',
        '-I', pm4_dir / 'third_party/mesa-registers/generated',
        '-I', air_dir / 'include',
        '-I', nm_dir / 'cpp/compiler-shim/include',
        '-I', objc_dir,
        '-x', 'objective-c++', '-c', objc_dir / 'NativeAdrenoMetalV2.mm', '-o', objc_obj,
    ])

    # 5. Link arm64e MH_BUNDLE (native PAC end-to-end), strip, sign (4 KiB pages)
    bundle = out / 'NativeAdrenoMetal.bundle'
    shutil.rmtree(bundle, ignore_errors=True)
    bundle.mkdir(parents=True)
    exe = bundle / 'NativeAdrenoMetal'

    run([
        clangxx, *base_flags, '-bundle',
        objc_obj, *pm4_objs, *air_objs, rust_lib, *mesa_archives,
        '-Wl,-dead_strip',
        '-lz', '-lobjc',
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        '-framework', 'IOKit', '-framework', 'CoreFoundation',
        '-o', exe,
    ])

    run([strip, '-x', exe])

    deps = capture([otool, '-L', exe])
    print('=== otool -L ===\n' + deps, flush=True)
    if re.search(r'PrivateFrameworks|vulkan|freedreno|turnip|gallium|metal2vulkan', deps, re.I):
        raise SystemExit('Forbidden linkage detected in NativeAdrenoMetal!')

    (bundle / 'Info.plist').write_text('''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleExecutable</key>
\t<string>NativeAdrenoMetal</string>
\t<key>CFBundleIdentifier</key>
\t<string>org.blu-sharky.NativeAdrenoMetal</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>1.0</string>
\t<key>CFBundleVersion</key>
\t<string>1</string>
\t<key>MetalPluginClassName</key>
\t<string>NativeAdrenoMetalDevice</string>
\t<key>MinimumOSVersion</key>
\t<string>26.0</string>
\t<key>NSPrincipalClass</key>
\t<string>NativeAdrenoMetalDevice</string>
</dict>
</plist>
''')

    run([codesign, '--force', '--sign', '-', '--pagesize', str(PAGESIZE),
         '--identifier', 'org.blu-sharky.NativeAdrenoMetal', bundle])
    run([codesign, '--verify', '--strict', bundle])
    sig = subprocess.run([codesign, '--display', '--verbose=4', str(bundle)],
                         check=True, capture_output=True, text=True).stderr
    if not re.search(rf'^Page size={PAGESIZE}$', sig, re.M):
        raise SystemExit(f'Expected Page size={PAGESIZE} in codesign output:\n{sig}')
    cdhash = re.search(r'^CDHash=([0-9a-f]{40})$', sig, re.M).group(1)

    # 6. Pack gpu.addon (NGPUADD2) and append CDHash to owner-trust.bundle
    addon = out / 'gpu.addon'
    addon.unlink(missing_ok=True)
    addon_env = dict(os.environ, ADRENO_PLUGIN_DIR=str(out))
    run([sys.executable, unixnu / 'scripts/make-gpu-addon.py', '--no-daemon', '--publish', addon], env=addon_env)

    owner_trust = out / 'owner-trust.bundle'
    run([sys.executable, unixnu / 'scripts/trust-append-module.py', args.trustcache.resolve(), owner_trust, cdhash])

    receipt = {
        'chip_id': '0x44050001',
        'target': TRIPLE,
        'pagesize': PAGESIZE,
        'cdhash': cdhash,
        'bundle_exe_bytes': exe.stat().st_size,
        'bundle_exe_sha256': hashlib.sha256(exe.read_bytes()).hexdigest(),
        'gpu_addon_bytes': addon.stat().st_size,
        'gpu_addon_sha256': hashlib.sha256(addon.read_bytes()).hexdigest(),
        'owner_trust_bytes': owner_trust.stat().st_size,
        'owner_trust_sha256': hashlib.sha256(owner_trust.read_bytes()).hexdigest(),
    }
    (out / 'bundle-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(f'PASS: A830 NativeAdrenoMetal.bundle ({exe.stat().st_size} B, CDHash={cdhash}), '
          f'gpu.addon ({addon.stat().st_size} B), owner-trust.bundle ({owner_trust.stat().st_size} B)', flush=True)


if __name__ == '__main__':
    main()
