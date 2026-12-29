// SPDX-License-Identifier: BSD-2-Clause-Patent
// Staged AGXAccelerator (IOAcceleratorES, 136 bytes, V57AP iOS 27.0.1 24A446 ABI)
// routing Metal user-client opens to TurnipMetal's GpuNewUserClient().
#include "../AdrenoMetal/OriginalAcceleratorABI.h"
#include <IOKit/IOUserClient.h>
#include "GpuUserClient.h"

class AGXAccelerator : public IOAcceleratorES {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler) {
    return GpuNewUserClient(this, owningTask, securityID, type, properties, handler);
}

extern "C" IOService *dada_turnip_accelerator_allocate(void) { return new AGXAccelerator; }
extern "C" unsigned dada_turnip_accelerator_instance_size(void) { return sizeof(AGXAccelerator); }
