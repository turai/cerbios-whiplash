#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../ini.h"

#define OVERCLOCK_BRANCH_OFFSET 0x0E  // in CerbiosSetFan: the "jbe" taken at or below 733 MHz
#define LOG_PATH "\\Device\\Harddisk0\\Partition1\\Cerbios\\fanquiet.log"
#define FILE_OVERWRITE_IF 5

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

static char log_buffer[256];
static ULONG log_length;

static void log_text(const char *text)
{
    while (*text && log_length < sizeof log_buffer) log_buffer[log_length++] = *text++;
}

static void log_number(const char *label, ULONG value)
{
    char digits[12], *at = digits + sizeof digits;
    *--at = 0;
    *--at = '\n';
    do *--at = '0' + value % 10; while (value /= 10);
    log_text(label);
    log_text(at);
}

static void write_log(void)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, LOG_PATH);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                 FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return;
    LARGE_INTEGER offset = { .QuadPart = 0 };
    NtWriteFile(file, NULL, NULL, NULL, &io, log_buffer, log_length, &offset);
    NtFlushBuffersFile(file, &io);
    NtClose(file);
}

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
    log_number("fan before % ", smc_read(SMC_FAN_ACTUAL) * 2);

    if (fixed) {
        set_fan(FAN_MODE_MANUAL, percent_to_speed(fixed));
        log_number("fixed % ", fixed);
    } else {
        set_fan(FAN_MODE_AUTO, percent_to_speed(idle_percent));
        log_number("auto from idle % ", idle_percent);
    }

    log_number("fan after % ", smc_read(SMC_FAN_ACTUAL) * 2);
    log_number("cpu temp C ", smc_read(SMC_CPU_TEMP));
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;

    char *ini = ini_load();
    const char *boost = ini_value(ini, "OCFANBOOST");
    bool disabled = boost && ini_is_false(boost);
    ULONG idle_percent = DEFAULT_IDLE_PERCENT;
    ini_number(ini_value(ini, "FANIDLE"), &idle_percent);
    ini_free(ini);

    log_text("fanquiet\n");
    if (!disabled) {
        log_text("OCFANBOOST not disabled, leaving the fan alone\n");
        write_log();
        return STATUS_UNSUCCESSFUL;
    }
    if (!known_build()) {
        log_text("unknown Cerbios build, not patching\n");
        write_log();
        return STATUS_UNSUCCESSFUL;
    }

    static const unsigned char jump = 0xEB;
    info->patch_bytes((void *)(cerbios_build()->set_fan + OVERCLOCK_BRANCH_OFFSET), &jump, 1);
    apply_fan_setting(idle_percent);
    write_log();
    return STATUS_SUCCESS;
}
