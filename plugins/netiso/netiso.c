#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../vdisk.h"
#include "../ini.h"
#include "aoe.h"
#define NETCORE_CLIENT_IMPLEMENTATION
#include "../netcore/client.h"
#include "log.h"
#include "dash.h"

#define TRIGGER_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\netiso.txt"
#define DEVICE_NAME "\\Device\\NetIso0"
#define IOCTL_NETISO_LIST 0x4E490001u    // the images' names, each NUL-terminated, then an empty one
#define IOCTL_NETISO_TITLES 0x4E490002u  // the same, "<title id, 8 hex><title>;<name>"; no "<title>;" and id 0: not known

#define MAX_TARGETS 8
#define BOUNCE_SIZE 32768
#define XDVDFS_HEADER_SECTOR (0x10000 / 512)
#define REDUMP_GAME_PARTITION_SECTOR (0x18300000 / 512)

#define STATUS_IO_DEVICE_ERROR_ ((NTSTATUS)0xC0000185L)
#define FILE_OPENED_ 1
#define FILE_DEVICE_UNKNOWN_ 0x22
#define DO_DEVICE_INITIALIZING_ 0x10

enum {
    MAJOR_CREATE = 0x0,
    MAJOR_CLOSE = 0x1,
    MAJOR_READ = 0x2,
    MAJOR_QUERY_INFORMATION = 0x4,
    MAJOR_DEVICE_CONTROL = 0xA,
    MAJOR_CLEANUP = 0xD,
    MAJOR_COUNT = 0xE,
};

typedef struct {
    u8 *irp, *stack;
} Request;

static Request request_of(PIRP irp)
{
    u8 *raw = (u8 *)irp;
    return (Request){ raw, *(u8 **)(raw + 0x5C) };
}

static u8 major_of(Request r) { return r.stack[0]; }
static ULONG parameter(Request r, ULONG offset) { return *(ULONG *)(r.stack + offset); }
static void *user_buffer(Request r) { return *(void **)(r.irp + 0x30); }
static u8 *file_object(Request r) { return *(u8 **)(r.stack + 0x1C); }
static const OBJECT_STRING *remaining_name(Request r) { return *(OBJECT_STRING **)(r.stack + 0x10); }
static u64 read_offset(Request r) { return *(u64 *)(r.stack + 0xC); }

static AOE_TARGET *target_of(u8 *file) { return file ? *(AOE_TARGET **)(file + 8) : NULL; }
static void set_target(u8 *file, AOE_TARGET *target) { if (file) *(AOE_TARGET **)(file + 8) = target; }

static DRIVER_OBJECT driver;
static AOE_TARGET *targets[MAX_TARGETS];
static char pending_mount[AOE_NAME_MAX + 1];

static ULONG length_of(const char *s)
{
    ULONG n = 0;
    while (s[n]) n++;
    return n;
}

static bool name_equals(const char *name, ULONG length, const char *target)
{
    for (ULONG i = 0; i < length; i++)
        if (name[i] != target[i]) return false;
    return target[length] == 0;
}

static void copy(void *destination, const void *source, ULONG length)
{
    u8 *to = destination;
    const u8 *from = source;
    while (length--) *to++ = *from++;
}

static void zero(void *destination, ULONG length)
{
    u8 *to = destination;
    while (length--) *to++ = 0;
}

static const char *locate_game_data(AOE_TARGET *target);

// One user of the NIC at a time. Callers at PASSIVE or APC level (all file
// system requests) wait on an event and poll the NIC preemptibly, so DPCs
// (the title's audio) and other threads keep running however long the network
// takes. Only a caller already above APC level raises to DISPATCH instead.
static KEVENT network_free;
#define HELD_BY_EVENT 0xFF

static KIRQL lock_network(void)
{
    if (KeGetCurrentIrql() > APC_LEVEL) {
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        nic_reading(1);
        return irql;
    }
    // Not suspended while it is held (the suspension comes at the end of the
    // region): the overlay pauses the title's threads, then asks for the list.
    KeEnterCriticalRegion();
    KeWaitForSingleObject(&network_free, Executive, KernelMode, FALSE, NULL);
    nic_reading(1);
    return HELD_BY_EVENT;
}

static void unlock_network(KIRQL irql)
{
    nic_reading(0);
    if (irql != HELD_BY_EVENT) {
        KfLowerIrql(irql);
        return;
    }
    KeSetEvent(&network_free, 0, FALSE);
    KeLeaveCriticalRegion();
}

// The console's address, and the server's when plugins.ini names one
// (NETISO_SERVER = a.b.c.d); without it servers are found by broadcast. Under
// the network lock, NIC up.
static NET_PEER server;  // port 0: none set
static u32 noted_changes;

static bool read_server(void)
{
    char *ini = ini_load();
    bool good = ini_ip(ini_value(ini, "NETISO_SERVER"), server.ip);
    ini_free(ini);
    return good;
}

static int network_up(void)
{
    static const char *const sources[] = { "none", "fixed", "DHCP", "the title's DHCP", "last boot, no DHCP answer", "link-local, no DHCP answer" };
    if (nic_init() || ip_up()) return -1;
    const IP_CONFIG *ip = netcore->ip;
    if (ip->changes != noted_changes) {
        noted_changes = ip->changes;
        note("address %u.%u.%u.%u (%s)", ip->address[0], ip->address[1], ip->address[2], ip->address[3],
             ip->source < sizeof sources / sizeof *sources ? sources[ip->source] : "?");
    }
    if (!server.port) return 0;
    if (netcore->resolve(&server)) {
        note("server %u.%u.%u.%u does not answer", server.ip[0], server.ip[1], server.ip[2], server.ip[3]);
        return -1;
    }
    aoe_set_server(&server);
    return 0;
}

static AOE_TARGET *find_target(const char *name, ULONG length)
{
    for (int i = 0; i < MAX_TARGETS; i++)
        if (targets[i] && name_equals(name, length, targets[i]->name)) return targets[i];
    if (length > AOE_NAME_MAX) return NULL;

    int slot = 0;
    while (slot < MAX_TARGETS && targets[slot]) slot++;
    if (slot == MAX_TARGETS) return NULL;

    AOE_TARGET *target = ExAllocatePool(sizeof *target);
    if (!target) return NULL;

    char wanted[AOE_NAME_MAX + 1];
    copy(wanted, name, length);
    wanted[length] = 0;

    KIRQL irql = lock_network();
    int result = network_up() ? -1 : aoe_find(wanted, target, 3000);
    const char *layout = result ? NULL : locate_game_data(target);
    unlock_network(irql);

    if (result) {
        note("target '%s' not found", wanted);
        ExFreePool(target);
        return NULL;
    }
    const u8 *from = target->server.ip;
    note("'%s' = e%u.%u at %u.%u.%u.%u, %u sectors, %s", wanted, target->major, target->minor, from[0], from[1], from[2], from[3],
         (ULONG)target->sectors, layout);
    return targets[slot] = target;
}

static bool has_xbox_header(const AOE_TARGET *target, u64 lba)
{
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
    u8 sector[512];
    if (lba >= target->sectors || aoe_read(target, lba, 1, sector)) return false;
    for (ULONG i = 0; i < sizeof magic - 1; i++)
        if (sector[i] != (u8)magic[i]) return false;
    return true;
}

// An XISO has the Xbox header at 0x10000. A full (redump) image starts with the
// video partition and has it at 0x18310000, in the game partition; reads are
// then shifted so the device shows only the game partition, as an XISO would.
static const char *locate_game_data(AOE_TARGET *target)
{
    target->first_sector = 0;
    if (has_xbox_header(target, XDVDFS_HEADER_SECTOR)) return "XISO";
    if (has_xbox_header(target, REDUMP_GAME_PARTITION_SECTOR + XDVDFS_HEADER_SECTOR)) {
        target->first_sector = REDUMP_GAME_PARTITION_SECTOR;
        return "redump image, game partition at 0x18300000";
    }
    return "no Xbox header found, served as is";
}

static u64 image_size(const AOE_TARGET *target) { return (target->sectors - target->first_sector) << 9; }

static NTSTATUS complete(Request r, NTSTATUS status, ULONG information)
{
    *(volatile NTSTATUS *)(r.irp + 0x10) = status;
    *(volatile ULONG *)(r.irp + 0x14) = information;
    IofCompleteRequest((PIRP)r.irp, 0);
    return status;
}

// Sectors read per hold of the network lock. Held from a thread, the lock lets
// everything else run, so pieces are large and the request window stays full;
// held at DISPATCH, pieces stay small so pending DPCs (audio) run in between.
#define SECTORS_PER_PIECE 512
#define SECTORS_PER_PIECE_RAISED 32

static NTSTATUS read_sectors(const AOE_TARGET *target, u64 lba, ULONG count, void *buffer)
{
    u8 *out = buffer;
    ULONG most = KeGetCurrentIrql() <= APC_LEVEL ? SECTORS_PER_PIECE : SECTORS_PER_PIECE_RAISED;
    while (count) {
        ULONG piece = count < most ? count : most;
        u64 first = target->first_sector + lba;
        KIRQL irql = lock_network();
        // nic_init takes the NIC back if the title reset it; a piece that fails
        // anyway (the title reset it mid-read) is tried once more.
        int result = nic_init() ? -1 : aoe_read(target, first, piece, out);
        if (result && !nic_init()) result = aoe_read(target, first, piece, out);
        unlock_network(irql);
        if (result) return STATUS_IO_DEVICE_ERROR_;
        lba += piece;
        out += piece * 512;
        count -= piece;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS read_bytes(const AOE_TARGET *target, u64 offset, ULONG length, u8 *buffer, ULONG *done)
{
    u64 size = image_size(target);
    *done = 0;
    if (offset >= size) return STATUS_END_OF_FILE;
    if (offset + length > size) length = (ULONG)(size - offset);

    if (!(offset & 511) && !(length & 511)) {
        NTSTATUS status = read_sectors(target, offset >> 9, length >> 9, buffer);
        if (NT_SUCCESS(status)) *done = length;
        return status;
    }

    u8 *bounce = ExAllocatePool(BOUNCE_SIZE);
    if (!bounce) return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS status = STATUS_SUCCESS;
    while (*done < length && NT_SUCCESS(status)) {
        u64 position = offset + *done;
        ULONG skip = (ULONG)position & 511, wanted = length - *done;
        ULONG sectors = (skip + wanted + 511) >> 9;
        if (sectors > BOUNCE_SIZE / 512) sectors = BOUNCE_SIZE / 512;

        status = read_sectors(target, position >> 9, sectors, bounce);
        if (!NT_SUCCESS(status)) break;

        ULONG chunk = sectors * 512 - skip;
        if (chunk > wanted) chunk = wanted;
        copy_to_reader(buffer + *done, bounce + skip, chunk);
        *done += chunk;
    }
    ExFreePool(bounce);
    return status;
}

static NTSTATUS handle_create(Request r)
{
    const OBJECT_STRING *path = remaining_name(r);
    const char *name = path ? path->Buffer : NULL;
    ULONG length = path ? path->Length : 0;
    while (length && *name == '\\') name++, length--;

    AOE_TARGET *target = NULL;
    if (length && !(target = find_target(name, length))) return complete(r, STATUS_OBJECT_NAME_NOT_FOUND, 0);
    u8 *file = file_object(r);
    set_target(file, target);
    // Without the FILE_OBJECT's ReadAccess, which is the driver's to set, NtReadFile refuses every
    // read (c0000022). Cerbios's vdisk sends its reads here directly, the overlay's check does not.
    if (file && target) file[2] |= 0x02;
    return complete(r, STATUS_SUCCESS, FILE_OPENED_);
}

static NTSTATUS handle_query(Request r)
{
    AOE_TARGET *target = target_of(file_object(r));
    ULONG info_class = parameter(r, 8), length = parameter(r, 4);
    u8 *out = user_buffer(r);
    if (!target || !out) return complete(r, STATUS_INVALID_PARAMETER, 0);
    u64 size = image_size(target);

    if (info_class == FileNetworkOpenInformation && length >= 0x38) {
        zero(out, 0x38);
        *(u64 *)(out + 0x20) = size;
        *(u64 *)(out + 0x28) = size;
        *(ULONG *)(out + 0x30) = FILE_ATTRIBUTE_READONLY;
        return complete(r, STATUS_SUCCESS, 0x38);
    }
    if (info_class == FileStandardInformation && length >= 0x18) {
        zero(out, 0x18);
        *(u64 *)(out + 0) = size;
        *(u64 *)(out + 8) = size;
        *(ULONG *)(out + 0x10) = 1;
        return complete(r, STATUS_SUCCESS, 0x18);
    }
    if (info_class == FilePositionInformation && length >= 8) {
        *(u64 *)out = 0;
        return complete(r, STATUS_SUCCESS, 8);
    }
    return complete(r, STATUS_INVALID_PARAMETER, 0);
}

// Debug trace of every read, found from gdb by its magic: what was asked for and
// a hash of what the reader's buffer holds afterwards, to compare with the image.
#define READ_TRACE 0
#if READ_TRACE
#define TRACE_ENTRIES 4096
typedef struct {
    u32 offset_low, offset_high, length, done, status, hash, buffer, irp_flags;
} TraceEntry;
static struct {
    u32 magic, count;
    TraceEntry entries[TRACE_ENTRIES];
} trace = { 0x4352544E, 0 };

static u32 hash_bytes(const u8 *data, u32 length)
{
    u32 h = 2166136261u;
    while (length--) h = (h ^ *data++) * 16777619u;
    return h;
}

static void trace_read(Request r, u64 offset, ULONG length, const u8 *buffer, NTSTATUS status, ULONG done)
{
    TraceEntry *e = &trace.entries[trace.count++ % TRACE_ENTRIES];
    *e = (TraceEntry){ (u32)offset, (u32)(offset >> 32), length, done, (u32)status,
                       NT_SUCCESS(status) && buffer ? hash_bytes(buffer, done) : 0, (u32)buffer, *(u32 *)(r.irp + 4) | nic_stats.reclaims << 16 };
}
#else
#define trace_read(...) ((void)0)
#endif

// Copies four bytes at a time: sector data is most of the CPU a read costs.
static void move(void *destination, const void *source, u32 length)
{
    u32 dwords = length >> 2, bytes = length & 3;
    __asm__ volatile("cld; rep movsl; mov %3, %%ecx; rep movsb"
                     : "+D"(destination), "+S"(source), "+c"(dwords)
                     : "r"(bytes)
                     : "memory");
}

// The file-system cache maps its pages read-only and real drives fill them by
// DMA, so a CPU copy into a cache read needs write protection lifted, with
// interrupts off so nothing else runs while it is.
void copy_to_reader(void *destination, const void *source, u32 length)
{
    u32 flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
    move(destination, source, length);
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0));
    __asm__ volatile("push %0; popf" ::"r"(flags) : "cc");
}

static bool buffer_mapped(const u8 *buffer, ULONG length)
{
    if (!length) return true;
    for (ULONG page = (ULONG)buffer & ~0xFFFu; page <= ((ULONG)buffer + length - 1); page += 0x1000)
        if (!MmIsAddressValid((void *)page)) return false;
    return true;
}

// Read statistics, for finding where time goes without logging during play.
// The reader thread writes them to netiso-title.log once reads have paused
// for a few seconds, and the next boot moves that into netiso.log, so the log
// gets a block per title, even after a power-off.
enum { UNDER_5MS, UNDER_20MS, UNDER_50MS, UNDER_100MS, UNDER_250MS, LONGER, DURATIONS };
typedef struct {
    u32 reads, kilobytes, worst_us, worst_length, worst_wait_us, deepest_queue;
    u32 raised, synchronous, failures;
    u32 durations[DURATIONS];
    u32 worst_tries, worst_slowest_us;  // the worst read's slowest request: times sent, time from its first send
} Stats;
static Stats stats;
static u64 busy_us;
static volatile bool stats_changed;
static u32 vnic_saved;  // vnic.emulated at the last save: the title's networking alone also saves
#define SAVE_AFTER_IDLE_MS 3000
// A long load (Halo 2 uncached) never goes idle, so while reads keep coming
// the stats are also saved this often, between two reads.
#define SAVE_WHILE_BUSY_US 30000000u
static u32 saved_at_us;

// sum / count, for sums whose average fits 32 bits (a plain 64-bit divide needs a library).
static u32 average(u64 sum, u32 count)
{
    if (!count) return 0;
    u32 high = (u32)(sum >> 32) % count, quotient, remainder;
    __asm__("divl %4" : "=a"(quotient), "=d"(remainder) : "a"((u32)sum), "d"(high), "rm"(count));
    return quotient;
}

static void save_stats(void)
{
    stats_changed = false;
    saved_at_us = now_us();
    snapshot_begin();
    snapshot_line("last title (%08x): %u reads, %u KB in %u ms of reading (%u ms of it waiting for frames); worst %u ms for %u KB; "
                  "longest queue wait %u ms, deepest queue %u", CerbiosTitleId, stats.reads, stats.kilobytes, (u32)(busy_us / 1000),
                  (u32)(nic_stats.waited_us / 1000), stats.worst_us / 1000, stats.worst_length / 1024, stats.worst_wait_us / 1000,
                  stats.deepest_queue);
    snapshot_line("last title: reads <5ms %u, <20ms %u, <50ms %u, <100ms %u, <250ms %u, longer %u", stats.durations[0],
                  stats.durations[1], stats.durations[2], stats.durations[3], stats.durations[4], stats.durations[5]);
    snapshot_line("last title: resends %u, receiver restarts %u, NIC register reads %u, frame waits %u (timed out %u), nic_stats.reclaims %u, "
                  "raised-IRQL requests %u, served in caller %u, failed %u", aoe_resends, nic_stats.rx_restarts, nic_stats.register_reads, nic_stats.frame_waits,
                  nic_stats.frame_timeouts, nic_stats.reclaims, stats.raised, stats.synchronous, stats.failures);
    snapshot_line("last title: lost-frame search: sends failed %u, receive descriptors dropped %u (flags %08x), NIC missed "
                  "frames %u, responses matching no request %u, short responses %u",
                  nic_stats.tx_failures, nic_stats.rx_dropped, nic_stats.rx_drop_flags, nic_stats.rx_missed, aoe_strays, aoe_short);
    snapshot_line("last title: transmit: frames sent %u, waits that found a frame stuck in the ring %u (kicked again), "
                  "resends whose first request had not gone out %u; sent with error %u, after retries %u (status bits %08x)",
                  nic_stats.tx_sent, nic_stats.tx_stalls, aoe_unsent, nic_stats.tx_errors, nic_stats.tx_retried, nic_stats.tx_status);
    snapshot_line("last title: first-resend timer (from the round trip) %u ms at the end, %u ms at most; worst read's slowest "
                  "request sent %u times, answered %u ms after its first send", aoe_retry_us / 1000, aoe_retry_max_us / 1000,
                  stats.worst_tries, stats.worst_slowest_us / 1000);
    snapshot_line("last title: %u request datagrams for %u answers; round trip %u us on average (%u measured), first answer of a read after %u us, "
                  "%u.%u requests in flight on average", aoe_datagrams, aoe_answers, average(aoe_round_trip_us, aoe_round_trips), aoe_round_trips,
                  average(aoe_first_answer_us, aoe_reads), average(aoe_in_flight, aoe_answers), average(aoe_in_flight * 10, aoe_answers) % 10);
    snapshot_line("last title: receive ring put back in step %u times", nic_stats.rx_resyncs);
    snapshot_line("last title: request window %u at the end, lowest %u, highest %u", aoe_window, aoe_window_min, aoe_window_max);
    snapshot_line("last title: virtual NIC %x (0 on, ffffffff not tried, else why not): register accesses emulated %u, passed to the chip %u, "
                  "not decoded %u; frames sent %u (dropped %u), received %u (dropped %u, no buffer %u); interrupts %u, resets %u",
                  nic_stats.vnic_result, vnic.emulated, vnic.passed, vnic.unknown, vnic.tx_frames, vnic.tx_dropped, vnic.rx_frames,
                  vnic.rx_dropped, vnic.rx_no_buffer, vnic.interrupts, vnic.resets);
    snapshot_line("last title: virtual NIC timing: longest pause received %u ms (%u over 1 s), sent %u ms (%u over 1 s); "
                  "found by a disc read %u; longest from the real interrupt %u us, %u over 10 ms",
                  vnic.rx_gap_max_ms, vnic.rx_gaps_1s, vnic.tx_gap_max_ms, vnic.tx_gaps_1s, vnic.rx_by_reader,
                  vnic.rx_delay_max_us, vnic.rx_delay_10ms);
    vnic_saved = vnic.emulated;
    snapshot_save();
}

static void count_read(ULONG length, NTSTATUS status, u32 queued_us, u32 took_us)
{
    stats.reads++;
    stats.kilobytes += length / 1024;
    busy_us += took_us;
    if (!NT_SUCCESS(status)) stats.failures++;
    if (took_us > stats.worst_us) {
        stats.worst_us = took_us, stats.worst_length = length;
        stats.worst_tries = aoe_most_tries, stats.worst_slowest_us = aoe_slowest_us;
    }
    if (queued_us > stats.worst_wait_us) stats.worst_wait_us = queued_us;
    static const u32 limits[] = { 5000, 20000, 50000, 100000, 250000 };
    int bucket = 0;
    while (bucket < LONGER && took_us >= limits[bucket]) bucket++;
    stats.durations[bucket]++;
    stats_changed = true;
}

static NTSTATUS serve_read(Request r, u32 queued_at)
{
    AOE_TARGET *target = target_of(file_object(r));
    u8 *buffer = user_buffer(r);
    ULONG length = parameter(r, 4), done;
    u64 offset = read_offset(r);
    u32 start = now_us();
    aoe_most_tries = aoe_slowest_us = 0;
    NTSTATUS status = read_bytes(target, offset, length, buffer, &done);
    trace_read(r, offset, length, buffer, status, done);
    count_read(length, status, start - queued_at, now_us() - start);
    return complete(r, status, done);
}

// Reads are served the way a drive serves them: the request is queued and
// answered "pending", the caller goes on (a title's overlapped read keeps its
// thread rendering), and the reader thread completes it when the data is in.
// The reader runs at real-time priority, as a drive's completion DPC would
// run above every thread, and sleeps on the NIC interrupt meanwhile.
//
// Cerbios's vdisk (the CdRom0 the title reads) calls netiso with a completion
// routine whose context is in its own stack frame: {original IRP, parts left}.
// It returns "pending" and leaves that frame right away, so the context is
// only good until netiso returns. Its routine is fine otherwise; netiso copies
// the context and points the request at the copy while the frame still lives.
#define QUEUE_SIZE 32
#define SL_PENDING_RETURNED_ 0x01
#define STATUS_PENDING_ ((NTSTATUS)0x00000103L)
#define COMPLETION_ROUTINE 0x20  // in the IRP's stack location for this driver
#define COMPLETION_CONTEXT 0x24
typedef struct {
    u32 words[2];
} VdiskContext;
static struct {
    PIRP irp;
    u32 queued_at;
    VdiskContext context;
} queue[QUEUE_SIZE];

// Moves the vdisk's completion context into *keep. Done at DISPATCH level.
static void keep_completion_context(PIRP irp, VdiskContext *keep)
{
    u8 *stack = request_of(irp).stack;
    if (*(u32 *)(stack + COMPLETION_ROUTINE) != cerbios_build()->vdisk_completion) return;
    VdiskContext **context = (VdiskContext **)(stack + COMPLETION_CONTEXT);
    *keep = **context;
    *context = keep;
}
static u32 queue_head, queue_tail;  // taken from head, added at tail; guarded by DISPATCH level
static KSEMAPHORE queued_reads;
static bool reader_running;

static bool enqueue_read(PIRP irp)
{
    if (!reader_running) return false;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    u32 depth = queue_tail - queue_head;
    bool room = depth < QUEUE_SIZE;
    if (room) {
        // Marked before it is queued: the reader may complete it before
        // dispatch returns.
        request_of(irp).stack[3] |= SL_PENDING_RETURNED_;
        queue[queue_tail % QUEUE_SIZE].irp = irp;
        queue[queue_tail % QUEUE_SIZE].queued_at = now_us();
        keep_completion_context(irp, &queue[queue_tail % QUEUE_SIZE].context);
        queue_tail++;
        if (depth + 1 > stats.deepest_queue) stats.deepest_queue = depth + 1;
    }
    KfLowerIrql(irql);
    if (room) KeReleaseSemaphore(&queued_reads, 0, 1, FALSE);
    return room;
}

static VOID NTAPI reader_thread(PVOID context)
{
    (void)context;
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    for (;;) {
        LARGE_INTEGER idle = { .QuadPart = -10000LL * SAVE_AFTER_IDLE_MS };
        if (KeWaitForSingleObject(&queued_reads, Executive, KernelMode, FALSE, &idle) == STATUS_TIMEOUT) {
            netcore->ip_service();
            // Networking alone: now and then, not every 3 s of an online game.
            if (stats_changed || (vnic.emulated != vnic_saved && now_us() - saved_at_us >= SAVE_WHILE_BUSY_US)) save_stats();
            continue;
        }
        // The slot is free for reuse once taken, so the context moves again,
        // into this thread's stack, which lives until the request completes.
        VdiskContext context;
        KIRQL irql = KeRaiseIrqlToDpcLevel();
        PIRP irp = queue[queue_head % QUEUE_SIZE].irp;
        u32 queued_at = queue[queue_head % QUEUE_SIZE].queued_at;
        keep_completion_context(irp, &context);
        queue_head++;
        KfLowerIrql(irql);
        serve_read(request_of(irp), queued_at);
        if (stats_changed && now_us() - saved_at_us >= SAVE_WHILE_BUSY_US) {
            save_stats();
            netcore->ip_service();
        }
    }
}

static void start_reader(void)
{
    KeInitializeSemaphore(&queued_reads, 0, QUEUE_SIZE);
    HANDLE thread;
    NTSTATUS status = PsCreateSystemThread(&thread, NULL, reader_thread, NULL, FALSE);
    if (!NT_SUCCESS(status)) {
        note("no reader thread (%08x): reads are served in the caller's thread", status);
        return;
    }
    NtClose(thread);
    reader_running = true;
}

static NTSTATUS handle_read(Request r)
{
    AOE_TARGET *target = target_of(file_object(r));
    if (!target) return complete(r, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (!buffer_mapped(user_buffer(r), parameter(r, 4))) return complete(r, STATUS_INVALID_PARAMETER, 0);
    if (KeGetCurrentIrql() > APC_LEVEL) stats.raised++;

    if (enqueue_read((PIRP)r.irp)) return STATUS_PENDING_;
    stats.synchronous++;
    return serve_read(r, now_us());
}

typedef struct {
    u8 *out;
    ULONG capacity, used, left_out;
    int with;  // LIST_* (dash.h)
} NameList;

static void add_name(const AOE_TARGET *target, void *context)
{
    NameList *list = context;
    ULONG title = list->with != LIST_NAMES ? length_of(target->title) : 0;
    ULONG id = list->with == LIST_IDS ? 8 : 0;
    ULONG length = id + (title ? title + 1 : 0) + length_of(target->name) + 1;
    if (list->used + length + 1 > list->capacity) {
        list->left_out++;
        return;
    }
    u8 *at = list->out + list->used;
    for (ULONG i = 0; i < id; i++) *at++ = "0123456789ABCDEF"[target->title_id >> (28 - 4 * i) & 15];
    if (title) {  // "<title>;<name>", the title without the separators ';' and '|'
        for (ULONG i = 0; i < title; i++)
            if (target->title[i] != ';' && target->title[i] != '|') *at++ = target->title[i];
        *at++ = ';';
    }
    copy(at, target->name, length_of(target->name) + 1);
    list->used = at + length_of(target->name) + 1 - list->out;
}

/* Is there an Ethernet link? The kernel's PHY functions share one busy flag,
 * and PhyInitialize fails with "busy" (0x800700AA) while another thread is in
 * one of them. If that is the title's network start, the title gives up: UIX
 * showed Error 21 at most boots without a link, when the read takes longest and
 * the lister, below the dashboard's priority, was preempted inside it
 * (2026-12-23). So the read is not left to wait for the CPU. */
static bool link_there(void)
{
    LONG priority = KeSetPriorityThread(KeGetCurrentThread(), 15);
    bool link = PhyGetLinkState(TRUE) & XNET_ETHERNET_LINK_ACTIVE;
    KeSetPriorityThread(KeGetCurrentThread(), priority);
    return link;
}

/* The network, started before the title's first instruction, so that none of
 * the PHY calls in it can meet the title's own. false: no link, only shared
 * (a few reads, as the PHY's link bit reports an earlier loss once). */
bool netiso_start_network(void)
{
    if (nic_up()) return true;
    bool link = false;
    for (int i = 0; i < 5 && !link; i++) {
        if (i) KeStallExecutionProcessor(10000);
        link = link_there();
    }
    if (!link) {
        // The dashboard's own network must not start on the NIC the lister will take once there is a link:
        // it went on with a dead one, no address and a red X, until the next title (2026-12-23).
        if (netcore->version >= 3) netcore->share();
        return false;
    }
    KIRQL irql = lock_network();
    int result = nic_init();
    unlock_network(irql);
    return result == 0;
}

ULONG netiso_names(u8 *out, ULONG capacity, int with)
{
    NameList list = { out, capacity, .with = with };
    // No link and netcore not up yet: nic_init would reset the PHY
    // (PhyInitialize) and stall up to 3 s waiting for a link, under the
    // title's own network stack. The next request tries again.
    if (!nic_up() && !link_there()) {
        note("list: no Ethernet link, not asking");
        list.out[list.used++] = 0;
        return list.used;
    }
    // Above the overlay's menu, which can take all of the CPU at 60 frames a
    // second: at a low priority this waited until the menu closed (2026-12-23).
    // It sleeps between the answers, so the menu and the dashboard keep moving.
    LONG priority = KeSetPriorityThread(KeGetCurrentThread(), 15);
    KIRQL irql = lock_network();
    int nic = network_up();
    if (!nic) aoe_list(add_name, &list, 1000);
    unlock_network(irql);
    KeSetPriorityThread(KeGetCurrentThread(), priority);
    if (list.left_out) note("list: no room for %u more images", list.left_out);
    ULONG link = nic_link();
    note("list: network %u, %u bytes of names; link %s %s duplex", (ULONG)nic, list.used,
         link & XNET_ETHERNET_LINK_100MBPS ? "100M" : link & XNET_ETHERNET_LINK_10MBPS ? "10M" : "?",
         link & XNET_ETHERNET_LINK_FULL_DUPLEX ? "full" : link & XNET_ETHERNET_LINK_HALF_DUPLEX ? "half" : "?");

    list.out[list.used++] = 0;
    return list.used;
}

static NTSTATUS handle_control(Request r)
{
    ULONG code = parameter(r, 0x10);
    if (code != IOCTL_NETISO_LIST && code != IOCTL_NETISO_TITLES) return complete(r, STATUS_INVALID_DEVICE_REQUEST, 0);
    u8 *out = user_buffer(r);
    ULONG capacity = parameter(r, 4);
    if (!out || capacity < 2) return complete(r, STATUS_BUFFER_TOO_SMALL, 0);
    return complete(r, STATUS_SUCCESS, netiso_names(out, capacity, code == IOCTL_NETISO_TITLES ? LIST_IDS : LIST_NAMES));
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    (void)device;
    Request r = request_of(irp);
    switch (major_of(r)) {
    case MAJOR_CREATE:            return handle_create(r);
    case MAJOR_CLOSE:
    case MAJOR_CLEANUP:           return complete(r, STATUS_SUCCESS, 0);
    case MAJOR_QUERY_INFORMATION: return handle_query(r);
    case MAJOR_READ:              return handle_read(r);
    case MAJOR_DEVICE_CONTROL:    return handle_control(r);
    default:                      return complete(r, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

static void object_attributes(OBJECT_ATTRIBUTES *attributes, ANSI_STRING *name, const char *path)
{
    RtlInitAnsiString(name, path);
    InitializeObjectAttributes(attributes, name, OBJ_CASE_INSENSITIVE, NULL, NULL);
}

static HANDLE open_file(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE handle;
    object_attributes(&attributes, &name, path);
    NTSTATUS status = NtOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attributes, &io, FILE_SHARE_READ,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    return NT_SUCCESS(status) ? handle : NULL;
}

static bool is_space(char c) { return c == ' ' || c == '\t'; }

static void read_trigger(void)
{
    HANDLE file = open_file(TRIGGER_FILE);
    if (!file) return;

    char text[AOE_NAME_MAX + 2];
    IO_STATUS_BLOCK io;
    LARGE_INTEGER offset = { .QuadPart = 0 };
    if (NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, text, sizeof text - 1, &offset))) {
        ULONG length = (ULONG)io.Information, start = 0;
        if (length >= 3 && (u8)text[0] == 0xEF && (u8)text[1] == 0xBB && (u8)text[2] == 0xBF) start = 3;

        ULONG end = start;
        while (end < length && text[end] != '\r' && text[end] != '\n') end++;
        while (end > start && is_space(text[end - 1])) end--;
        while (start < end && is_space(text[start])) start++;

        copy(pending_mount, text + start, end - start);
        pending_mount[end - start] = 0;
    }
    NtClose(file);
}

static void delete_trigger(void)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    object_attributes(&attributes, &name, TRIGGER_FILE);
    NtDeleteFile(&attributes);
}

NTSTATUS netiso_mount(const char *name)
{
    static char part[sizeof DEVICE_NAME + 1 + AOE_NAME_MAX + 1];
    ULONG prefix = sizeof DEVICE_NAME - 1, length = length_of(name);
    if (!length || length > AOE_NAME_MAX) return STATUS_INVALID_PARAMETER;
    copy(part, DEVICE_NAME, prefix);
    part[prefix] = '\\';
    copy(part + prefix + 1, name, length + 1);

    const char *parts[] = { part };
    NTSTATUS status = vdisk_mount(parts, 1, CERBIOS_MEDIA_DVD);
    if (NT_SUCCESS(status)) note("mounted %s", part);
    else note("mount of %s failed (%08x)", part, status);
    return status;
}

static void mount_pending(void)
{
    if (NT_SUCCESS(netiso_mount(pending_mount))) delete_trigger();
    else note("netiso.txt kept");
}

static void title_vdisk_setup(void)
{
    ((void (*)(void))cerbios_build()->title_start_setup)();
    if (!pending_mount[0]) return;
    mount_pending();
    pending_mount[0] = 0;
}

static bool known_build(void)
{
    const CERBIOS_BUILD *build = cerbios_build();
    return build && *(const u8 *)build->title_start_call == 0xE8;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    snapshot_restore();
    if (!known_build()) {
        note("at %08x: unknown Cerbios build, not loading", (ULONG)info->base);
        return STATUS_UNSUCCESSFUL;
    }
    if (netcore_attach()) {
        note("at %08x: netcore.dll is not loaded or older than this netiso.dll (it must sort before netiso.dll), not loading", (ULONG)info->base);
        return STATUS_UNSUCCESSFUL;
    }
    nic_claim_udp(AOE_PORT);
    if (read_server()) server.port = AOE_PORT;
    note("at %08x, Cerbios %s", (ULONG)info->base, cerbios_build()->version);
    if (!nic_stats.interrupt_hooked) note("KeConnectInterrupt is not the known build; titles keep their NIC interrupt");
#if READ_TRACE
    void *trace_address = &trace;
    copy_to_reader((void *)(cerbios_build()->gap + 8), &trace_address, 4);  // where gdb finds the read trace
#endif
    KeInitializeEvent(&network_free, SynchronizationEvent, TRUE);
    start_reader();
    for (int i = 0; i < MAJOR_COUNT; i++) driver.MajorFunction[i] = dispatch;

    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, DEVICE_NAME);
    NTSTATUS status = IoCreateDevice(&driver, 0, &name, FILE_DEVICE_UNKNOWN_, FALSE, &device);
    if (!NT_SUCCESS(status)) {
        note("IoCreateDevice failed (%08x)", status);
        return status;
    }
    device->Flags &= ~DO_DEVICE_INITIALIZING_;

    read_trigger();
    if (pending_mount[0]) note("will mount '%s' at title start", pending_mount);
    info->patch_branch((void *)cerbios_build()->title_start_call, (void *)title_vdisk_setup);
    dash_install(info);
    return STATUS_SUCCESS;
}
