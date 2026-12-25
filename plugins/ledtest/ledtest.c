#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"

#define SMC_ADDRESS 0x20
#define SMC_LED_SEQUENCE 0x08
#define SMC_LED_OVERRIDE 0x07
#define LED_RED_BLINK 0xA0

static VOID NTAPI blink(PVOID context)
{
    (void)context;
    LARGE_INTEGER one_second = { .QuadPart = -10000000LL };
    for (int i = 0; i < 20; i++) {
        HalWriteSMBusValue(SMC_ADDRESS, SMC_LED_SEQUENCE, FALSE, LED_RED_BLINK);
        HalWriteSMBusValue(SMC_ADDRESS, SMC_LED_OVERRIDE, FALSE, 1);
        KeDelayExecutionThread(KernelMode, FALSE, &one_second);
    }
    HalWriteSMBusValue(SMC_ADDRESS, SMC_LED_OVERRIDE, FALSE, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;

    HANDLE thread;
    NTSTATUS status = PsCreateSystemThread(&thread, NULL, blink, NULL, FALSE);
    if (NT_SUCCESS(status)) NtClose(thread);
    return status;
}
