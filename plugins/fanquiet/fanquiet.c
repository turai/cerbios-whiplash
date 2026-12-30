#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../note.h"
#include "../cerbios.h"
#include "../ini.h"

#define OVERCLOCK_BRANCH_OFFSET 0x0E  // in CerbiosSetFan: the "jbe" taken at or below 733 MHz

#define SMC_WRITE 0x20
#define SMC_READ 0x21
#define SMC_FAN_MODE 0x05
#define SMC_FAN_SPEED 0x06
#define SMC_CPU_TEMP 0x09
#define SMC_FAN_ACTUAL 0x10
#define FAN_MODE_AUTO 0
#define FAN_MODE_MANUAL 1
#define DEFAULT_IDLE_PERCENT 20

// CerbiosSetFan's start: cmp dword [cpu_hz], 734 MHz; mov cl, [esp+4]; jbe.
static const unsigned char expected_setfan[] = {
    0x81, 0x3D, 0, 0, 0, 0, 0x80, 0xF3, 0xBF, 0x2B,
    0x8A, 0x4C, 0x24, 0x04,
    0x76, 0x18,
};

static bool known_build(void)
{
    const CERBIOS_BUILD *build = cerbios_build();
    if (!build) return false;
    const unsigned char *code = (const unsigned char *)build->set_fan;
    for (ULONG i = 0; i < sizeof expected_setfan; i++)
        if (i < 2 || i >= 6 ? code[i] != expected_setfan[i] : code[i] != (unsigned char)(build->cpu_hz >> (8 * (i - 2))))
            return false;
    return true;
}

static UCHAR percent_to_speed(ULONG percent)
{
    ULONG speed = percent / 2;
    return speed < 1 ? 1 : speed > 50 ? 50 : (UCHAR)speed;
}

static ULONG smc_read(UCHAR reg)
{
    ULONG value = 0;
    HalReadSMBusValue(SMC_READ, reg, FALSE, &value);
    return value;
}

static void set_fan(UCHAR mode, UCHAR speed)
{
    HalWriteSMBusValue(SMC_WRITE, SMC_FAN_MODE, FALSE, FAN_MODE_MANUAL);
    KeStallExecutionProcessor(1000);
    HalWriteSMBusValue(SMC_WRITE, SMC_FAN_SPEED, FALSE, speed);
    if (mode == FAN_MODE_AUTO) {
        KeStallExecutionProcessor(100000);
        HalWriteSMBusValue(SMC_WRITE, SMC_FAN_MODE, FALSE, FAN_MODE_AUTO);
    }
    KeStallExecutionProcessor(1000);
}

static void apply_fan_setting(ULONG idle_percent)
{
    ULONG fixed = CerbiosConfig->override_fan ? CerbiosConfig->fan_speed : 0;
    ULONG before = smc_read(SMC_FAN_ACTUAL) * 2;

    if (fixed) set_fan(FAN_MODE_MANUAL, percent_to_speed(fixed));
    else set_fan(FAN_MODE_AUTO, percent_to_speed(idle_percent));
    note("fan %u%%, before %u%%, %s %u%%; CPU %u C", smc_read(SMC_FAN_ACTUAL) * 2, before, fixed ? "fixed at" : "automatic from",
         fixed ? fixed : idle_percent, smc_read(SMC_CPU_TEMP));
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);

    char *ini = ini_load();
    const char *boost = ini_value(ini, "OCFANBOOST");
    bool disabled = boost && ini_is_false(boost);
    ULONG idle_percent = DEFAULT_IDLE_PERCENT;
    ini_number(ini_value(ini, "FANIDLE"), &idle_percent);
    ini_free(ini);

    if (!disabled) {
        note("OCFANBOOST not disabled, leaving the fan alone");
        return STATUS_UNSUCCESSFUL;
    }
    if (!known_build()) {
        note("unknown Cerbios build, not patching");
        return STATUS_UNSUCCESSFUL;
    }

    static const unsigned char jump = 0xEB;
    info->patch_bytes((void *)(cerbios_build()->set_fan + OVERCLOCK_BRANCH_OFFSET), &jump, 1);
    apply_fan_setting(idle_percent);
    return STATUS_SUCCESS;
}
