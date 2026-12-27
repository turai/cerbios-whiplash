// Contiguous memory above 64 MB, on a 128 MB console with this loader (module/loader.c,
// allow_high_memory): a lowest address of 64 MB or more asks for it. NULL on 64 MB, with
// an older loader, or when there is none. The GPU reaches it only in titles whose D3D set
// it up that way (gpu.c: reaches_high_memory); no other hardware was tried with it.
#pragma once
#include <xboxkrnl/xboxkrnl.h>

#define HIGH_MEMORY 0x04010000u  // the first 64 KB above 64 MB hold the kernel's page table

static inline void *high_memory(unsigned long bytes, unsigned long protect)
{
    void *memory = MmAllocateContiguousMemoryEx(bytes, HIGH_MEMORY, 0xFFFFFFFF, 0, protect);
    if (memory && MmGetPhysicalAddress(memory) < HIGH_MEMORY) {  // an unchanged kernel may find one page below
        MmFreeContiguousMemory(memory);
        memory = NULL;
    }
    return memory;
}
