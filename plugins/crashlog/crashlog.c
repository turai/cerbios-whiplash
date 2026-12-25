// crashlog: on a bugcheck, saves what the kernel knew into memory that a quick
// reboot keeps, reboots, and on the next boot writes it to E:\Cerbios\crash.log.
//
// What survives a quick reboot (measured on a 1.6 with Cerbios 3.1.0): the
// kernel image's code and STICKY sections. INIT is unmapped afterwards and a
// plugin is loaded elsewhere, so nothing of crashlog's own memory is kept.
// Kernel code keeping its bytes also means a patch survives: a jump from
// KeBugCheckEx straight into crashlog would point into stale memory after the
// next reboot, until crashlog is loaded again. So the jump goes to a small
// trampoline in the kernel's own code slack (CERBIOS_BUILD code_gap), which
// calls crashlog only while the armed pointer is set (gap word 0, cleared by
// the loader at the start of every boot), and otherwise runs KeBugCheckEx's
// original first instructions.
//
// With netcore.dll loaded the log also goes onto the LAN (EtherType 0x88B5,
// "CRLG"; apps/netstats/listen.py prints it), twice over:
//  - live, from the handler, before the reboot: netcore's send is polled and
//    runs with interrupts off (the virtual NIC sends that way too). If the
//    crash is in netcore or the NIC and the send bugchecks again, that second
//    bugcheck finds the record saved and goes straight to the reboot;
//  - from the next boot, which writes crash.log: 5 more times, in case the
//    live frame never made it out.
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#define NETCORE_CLIENT_IMPLEMENTATION
#include "../netcore/client.h"

#define LOG_PATH "\\Device\\Harddisk0\\Partition1\\Cerbios\\crash.log"
#define FILE_OVERWRITE_IF 5
#define KE_BUG_CHECK_EX 96
#define HAL_RETURN_TO_FIRMWARE 49
#define KF_LOWER_IRQL 161
#define RECORD_MAGIC 0x48535243u  // "CRSH"
#define STACK_WORDS 4
#define ETHERTYPE_CERBIOS 0x88B5  // shared with netstats; told apart by the magic
#define SEND_COUNT 5              // the log is broadcast this many times,
#define SEND_INTERVAL_MS 1000     // this far apart,
#define NIC_WAIT_MS 60000         // once the NIC is up (netcore loads after crashlog), waiting at most this long
#define LIVE_WAIT_US 20000        // the handler waits at most this long for the live frame to leave

// The CERBIOS_BUILD gap, 15 dwords. The handler below writes it by offset.
typedef struct {
    ULONG armed;  // the handler while crashlog is loaded; 0 from boot start (the loader)
    ULONG magic;  // RECORD_MAGIC once a crash was saved
    ULONG code, parameters[4];
    ULONG caller, cr2, esp, title;
    ULONG stack[STACK_WORDS];  // above KeBugCheckEx's arguments
} Record;
static_assert(sizeof(Record) == 60);

// KeBugCheckEx's first instructions: push ebp; mov ebp, esp; push ebx; push esi
static const unsigned char entry_bytes[] = { 0x55, 0x8B, 0xEC, 0x53, 0x56 };
#define TRAMPOLINE_SIZE 21

// Read by the handler, set before it is armed.
static Record *record;
static ULONG *title_id;
static void(__attribute__((stdcall)) * return_to_firmware)(ULONG routine);
static void(__attribute__((fastcall)) * lower_irql)(ULONG irql);
static void live_send(void);

// Entered by a jump in place of KeBugCheckEx: [esp] is the caller, then code and the 4 parameters.
__attribute__((naked)) static void handler(void)
{
    __asm__ volatile(
        "cli\n"
        "movl %[record], %%edx\n"
        // a second bugcheck (rebooting from a DPC raises 0xB8): keep the first record
        "cmpl %[magic], 4(%%edx)\n"
        "je 1f\n"
        "movl (%%esp), %%eax\n   movl %%eax, 28(%%edx)\n"   // caller
        "movl 4(%%esp), %%eax\n  movl %%eax, 8(%%edx)\n"    // code
        "movl 8(%%esp), %%eax\n  movl %%eax, 12(%%edx)\n"   // parameters
        "movl 12(%%esp), %%eax\n movl %%eax, 16(%%edx)\n"
        "movl 16(%%esp), %%eax\n movl %%eax, 20(%%edx)\n"
        "movl 20(%%esp), %%eax\n movl %%eax, 24(%%edx)\n"
        "movl %%cr2, %%eax\n     movl %%eax, 32(%%edx)\n"
        "movl %%esp, 36(%%edx)\n"
        "movl %[title], %%eax\n  movl (%%eax), %%eax\n movl %%eax, 40(%%edx)\n"
        "movl 24(%%esp), %%eax\n movl %%eax, 44(%%edx)\n"   // stack above the arguments
        "movl 28(%%esp), %%eax\n movl %%eax, 48(%%edx)\n"
        "movl 32(%%esp), %%eax\n movl %%eax, 52(%%edx)\n"
        "movl 36(%%esp), %%eax\n movl %%eax, 56(%%edx)\n"
        "movl %[magic], 4(%%edx)\n"
        "wbinvd\n"
        "call %P[live]\n"     // saved first: a bugcheck in here lands at 1 below
        "movl %[record], %%edx\n"
        "1:\n"
        "movl $0, (%%edx)\n"  // disarmed: crashlog's memory is gone after the reboot
        // The quick reboot waits (disk, shutdown notifications), which a DPC or
        // raised IRQL may not do: from a crashed DPC it bugchecked again (0xB8,
        // a switch from a DPC) and hung. The system is going down anyway, so
        // let it wait: no DPC running (KPRCB DpcRoutineActive, KPCR + 0x58),
        // IRQL back to passive, interrupts on.
        "movl %%fs:0x1C, %%eax\n"  // KPCR SelfPcr
        "movl $0, 0x58(%%eax)\n"
        "xorl %%ecx, %%ecx\n"      // KfLowerIrql(PASSIVE_LEVEL), fastcall
        "call *%[lower]\n"
        "sti\n"
        "pushl $2\n"          // HalQuickRebootRoutine
        "call *%[reboot]\n"
        "2:\n"
        "hlt\n"
        "jmp 2b\n"
        :
        : [record] "m"(record), [title] "m"(title_id), [reboot] "m"(return_to_firmware), [lower] "m"(lower_irql), [magic] "i"(RECORD_MAGIC), [live] "i"(live_send));
}

static char text[1024];
static ULONG text_length;

// The crash log frame: Ethernet header, then this header and the text of crash.log.
static struct __attribute__((packed)) {
    u8 destination[6], source[6];
    u8 type[2];
    char magic[4];   // "CRLG" (Cerbios crash log)
    u8 version, reserved;
    u16 length;      // of the text
    u32 sequence;    // 0: live, from the crash; 1..SEND_COUNT: repeated from the next boot
    u32 title_id;    // the crashed title
    char text[sizeof text];
} log_frame;
static_assert(sizeof log_frame <= 1514);

static void put(const char *s)
{
    while (*s && text_length < sizeof text) text[text_length++] = *s++;
}

static void put_hex(ULONG value)
{
    char hex[11] = "0x";
    for (int i = 0; i < 8; i++) hex[9 - i] = "0123456789abcdef"[value >> (4 * i) & 15];
    hex[10] = 0;
    put(hex);
}

static void put_value(const char *label, ULONG value)
{
    put(label);
    put_hex(value);
    put("\n");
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
    NtWriteFile(file, NULL, NULL, NULL, &io, text, text_length, &offset);
    NtFlushBuffersFile(file, &io);
    NtClose(file);
}

static void format(const Record *saved)
{
    text_length = 0;
    put_value("bugcheck ", saved->code);
    for (int i = 0; i < 4; i++) put_value("  parameter ", saved->parameters[i]);
    put_value("caller ", saved->caller);
    put_value("cr2 ", saved->cr2);
    put_value("esp ", saved->esp);
    put_value("title ", saved->title);
    put("stack above the arguments:");
    for (int i = 0; i < STACK_WORDS; i++) {
        put(" ");
        put_hex(saved->stack[i]);
    }
    put("\n");
}

static void report_previous_crash(const PLUGIN_INFO *info, Record *saved)
{
    if (saved->magic != RECORD_MAGIC) return;
    format(saved);
    write_log();

    static const Record empty = { 0 };
    info->patch_bytes(&saved->magic, &empty.magic, sizeof empty - sizeof empty.armed);
}

static void sleep_ms(u32 ms)
{
    LARGE_INTEGER delay = { .QuadPart = -10000LL * ms };
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

// Builds the frame from text and queues it. Any IRQL, interrupts on or off.
static void send_log(u32 sequence, u32 title)
{
    for (int i = 0; i < 6; i++) log_frame.destination[i] = 0xFF;
    nic_mac(log_frame.source);
    log_frame.type[0] = ETHERTYPE_CERBIOS >> 8;
    log_frame.type[1] = ETHERTYPE_CERBIOS & 0xFF;
    log_frame.magic[0] = 'C', log_frame.magic[1] = 'R', log_frame.magic[2] = 'L', log_frame.magic[3] = 'G';
    log_frame.version = 1;
    log_frame.length = (u16)text_length;
    log_frame.sequence = sequence;
    log_frame.title_id = title;
    for (ULONG i = 0; i < text_length; i++) log_frame.text[i] = text[i];
    u32 length = sizeof log_frame - sizeof log_frame.text + text_length;
    if (length < 60) length = 60;
    nic_send(&log_frame, length);
}

// Called by the handler, interrupts off, once the record is saved: no kernel
// calls but the stall, nothing that waits on another thread.
static void live_send(void)
{
    if (!netcore || !nic_up()) return;
    format(record);
    u32 sequence = nic_tx_sequence();
    send_log(0, record->title);
    for (u32 waited = 0; nic_frame_pending(sequence) && waited < LIVE_WAIT_US; waited += 100) stall_us(100);
}

// netcore.dll sorts after crashlog.dll: wait for it, for the handler. After a
// crash, also wait for a client to bring the NIC up and repeat the log.
// Not nic_init here: that may reprogram the rings under netiso.
static VOID NTAPI watcher(PVOID context)
{
    ULONG crashed_title = (ULONG)context;
    for (u32 waited = 0; !netcore || (text_length && !nic_up()); waited += 500) {
        if (waited >= NIC_WAIT_MS) return;
        sleep_ms(500);
        if (!netcore) netcore_attach();
    }
    if (!text_length) return;
    for (u32 i = 1; i <= SEND_COUNT; i++) {
        send_log(i, crashed_title);
        sleep_ms(SEND_INTERVAL_MS);
    }
}

static bool same(const unsigned char *a, const unsigned char *b, ULONG length)
{
    for (ULONG i = 0; i < length; i++)
        if (a[i] != b[i]) return false;
    return true;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    const CERBIOS_BUILD *build = cerbios_build();
    if (!build || build->gap_size < sizeof(Record) || build->code_gap_size < TRAMPOLINE_SIZE) return STATUS_UNSUCCESSFUL;
    Record *saved = (Record *)build->gap;
    ULONG crashed_title = saved->title;
    report_previous_crash(info, saved);

    unsigned char *entry = info->kexport(KE_BUG_CHECK_EX);
    return_to_firmware = info->kexport(HAL_RETURN_TO_FIRMWARE);
    lower_irql = info->kexport(KF_LOWER_IRQL);
    if (!entry || !return_to_firmware || !lower_irql) return STATUS_UNSUCCESSFUL;
    unsigned char *trampoline = (unsigned char *)build->code_gap;

    //  0: mov eax, [armed]    5: test eax, eax   7: jz 11   9: jmp eax
    // 11: KeBugCheckEx's first 5 bytes          16: jmp KeBugCheckEx + 5
    unsigned char code[TRAMPOLINE_SIZE] = { 0xA1, 0, 0, 0, 0, 0x85, 0xC0, 0x74, 0x02, 0xFF, 0xE0 };
    ULONG armed_at = (ULONG)&saved->armed, back = (ULONG)entry + 5 - ((ULONG)trampoline + TRAMPOLINE_SIZE);
    for (int i = 0; i < 4; i++) code[1 + i] = (unsigned char)(armed_at >> (8 * i));
    for (ULONG i = 0; i < sizeof entry_bytes; i++) code[11 + i] = entry_bytes[i];
    code[16] = 0xE9;
    for (int i = 0; i < 4; i++) code[17 + i] = (unsigned char)(back >> (8 * i));

    unsigned char jump[5] = { 0xE9 };
    ULONG there = (ULONG)trampoline - ((ULONG)entry + 5);
    for (int i = 0; i < 4; i++) jump[1 + i] = (unsigned char)(there >> (8 * i));

    // Kernel code keeps its bytes across a quick reboot: after the first boot
    // the trampoline and the jump are already there.
    static const unsigned char zero[TRAMPOLINE_SIZE] = { 0 };
    bool installed = same(trampoline, code, sizeof code);
    if (!installed && !same(trampoline, zero, sizeof zero)) return STATUS_UNSUCCESSFUL;  // slack in use by someone else
    bool hooked = same(entry, jump, sizeof jump);
    if (!hooked && !same(entry, entry_bytes, sizeof entry_bytes)) return STATUS_UNSUCCESSFUL;  // not the KeBugCheckEx we know

    record = saved;
    title_id = (ULONG *)build->title_id;
    if (!installed) info->patch_bytes(trampoline, code, sizeof code);
    ULONG armed = (ULONG)handler;
    info->patch_bytes(&saved->armed, &armed, sizeof armed);
    if (!hooked) info->patch_bytes(entry, jump, sizeof jump);

    HANDLE thread;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, watcher, (PVOID)crashed_title, FALSE))) NtClose(thread);
    return STATUS_SUCCESS;
}
