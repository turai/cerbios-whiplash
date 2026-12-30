// usbdrive: see usbdrive.h. The partitions' devices, the queue of their
// requests and the thread that serves them.
#include "usbdrive.h"
#include "../plugin.h"
#include "../cerbios.h"
#include "../ini.h"

#define NO_MEDIA ((NTSTATUS)0xC0000013L)      // STATUS_NO_MEDIA_IN_DEVICE
#define IO_ERROR ((NTSTATUS)0xC0000185L)
#define BAD_REQUEST ((NTSTATUS)0xC0000010L)
#define BAD_PARAMETER ((NTSTATUS)0xC000000DL)
#define TOO_SMALL ((NTSTATUS)0xC0000023L)
#define PENDING ((NTSTATUS)0x00000103L)

enum { MAJOR_READ = 2, MAJOR_WRITE = 3, MAJOR_FLUSH = 6, MAJOR_DEVICE_CONTROL = 10, MAJOR_COUNT = 14 };
#define IOCTL_GEOMETRY 0x70000
#define IOCTL_VERIFY 0x70014
#define IOCTL_PARTITION 0x74004

// --- requests ----------------------------------------------------------------

/* An IRP's stack location as the kernel's disk driver reads it (3.1.0,
 * 0x8002A516): +4 length, +8 where in the buffer, +0xC the byte offset. Flag
 * 0x80: +8 is the buffer's address itself. */
static u8 *stack_of(PIRP irp) { return *(u8 **)((u8 *)irp + 0x5C); }
static u32 at32(const u8 *p, u32 offset) { return *(const u32 *)(p + offset); }
static u8 *buffer_of(PIRP irp)
{
    const u8 *stack = stack_of(irp);
    return stack[2] & 0x80 ? (u8 *)at32(stack, 8) : *(u8 **)((u8 *)irp + 0x30) + at32(stack, 8);
}

static NTSTATUS complete(PIRP irp, NTSTATUS status, u32 information)
{
    *(volatile NTSTATUS *)((u8 *)irp + 0x10) = status;
    *(volatile u32 *)((u8 *)irp + 0x14) = information;
    IofCompleteRequest(irp, 1);
    return status;
}

// --- the drive ------------------------------------------------------------------

static const USBPAD *usb;
static Scsi scsi;
static KEVENT wake;  // the thread's

typedef struct Partition {  // a device's extension
    PDEVICE_OBJECT device;
    u32 number;         // 6 is F:
    u64 first, length;  // on the drive, in sectors; length 0: there is no such partition
} Partition;
#define LETTERS 9  // F: to N:
static Partition *partitions[LETTERS];  // for the letters the hard disk leaves free
static u32 letters, used;

static volatile enum {
    LOOKING,  // the bus has not been looked at yet: all letters are there, and requests wait
    EMPTY,
    READY,
} state = LOOKING;
static volatile bool wanted;         // a request came while LOOKING
static USBPAD_USB plugged;           // from attach, for the thread
static volatile bool plugged_in, pulled;

static PDEVICE_OBJECT volatile *kernel_table;  // Partition0 to 19 of the first hard disk

// Whether programs find the partition. Its device stays when it is hidden: links to it may be left.
static void show(const Partition *p, bool on)
{
    if (kernel_table[p->number] == (on ? NULL : p->device)) kernel_table[p->number] = on ? p->device : NULL;
}

static void show_used(void)
{
    for (u32 i = 0; i < letters; i++) show(partitions[i], i < used);
}

#define QUEUE_SIZE 64
typedef struct Request { const Partition *partition; PIRP irp; } Request;
static Request queue[QUEUE_SIZE];
static u32 queue_head, queue_tail;  // DISPATCH_LEVEL

static bool next_request(Request *request)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    bool any = queue_head != queue_tail;
    if (any) *request = queue[queue_head++ % QUEUE_SIZE];
    KfLowerIrql(irql);
    return any;
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    bool take = state != EMPTY && queue_tail - queue_head < QUEUE_SIZE;
    if (take) {
        stack_of(irp)[3] |= 1;  // SL_PENDING_RETURNED, before the thread may complete it
        queue[queue_tail++ % QUEUE_SIZE] = (Request){ device->DeviceExtension, irp };
        if (state == LOOKING) wanted = true;
    }
    KfLowerIrql(irql);
    if (!take) return complete(irp, state == EMPTY ? NO_MEDIA : (NTSTATUS)0xC000009AL, 0);
    KeSetEvent(&wake, 1, FALSE);
    return PENDING;
}

/* The file-system cache maps its pages read-only and real drives fill them by
 * DMA, so a copy into them needs write protection lifted, with interrupts off
 * meanwhile (as netiso's copy_to_reader). */
static void copy_to_reader(u8 *to, const u8 *from, u32 bytes)
{
    while (bytes) {
        u32 n = bytes < 4096 ? bytes : 4096, dwords = n / 4, flags, cr0;
        void *d = to;
        const void *s = from;
        __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
        __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
        __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
        __asm__ volatile("cld; rep movsl" : "+D"(d), "+S"(s), "+c"(dwords)::"memory");
        __asm__ volatile("mov %0, %%cr0" ::"r"(cr0));
        __asm__ volatile("push %0; popf" ::"r"(flags) : "cc");
        to += n, from += n, bytes -= n;
    }
}

static void copy(void *to, const void *from, u32 bytes)
{
    u32 dwords = bytes / 4;
    __asm__ volatile("cld; rep movsl" : "+D"(to), "+S"(from), "+c"(dwords)::"memory");
}

static void serve_transfer(const Partition *p, PIRP irp, bool write)
{
    const u8 *stack = stack_of(irp);
    u32 bytes = at32(stack, 4), done = 0;
    u64 offset = *(const u64 *)(stack + 0xC);
    u8 *buffer = buffer_of(irp);
    if ((bytes | (u32)offset) & (SECTOR - 1) || (offset + bytes) / SECTOR > p->length) {
        complete(irp, BAD_PARAMETER, 0);
        return;
    }
    while (done < bytes) {
        u32 n = bytes - done < SCSI_MOST ? bytes - done : SCSI_MOST;
        u64 sector = p->first + (offset + done) / SECTOR;
        bool good = false;
        for (int t = 0; t < 3 && !good && !scsi.gone; t++) {
            if (write) copy(scsi.buffer, buffer + done, n);
            good = scsi_transfer(&scsi, sector, n / SECTOR, write);
        }
        if (!good) {
            complete(irp, scsi.gone ? NO_MEDIA : IO_ERROR, 0);
            return;
        }
        if (!write) copy_to_reader(buffer + done, scsi.buffer, n);
        done += n;
    }
    complete(irp, 0, bytes);
}

static void serve_control(const Partition *p, PIRP irp)
{
    const u8 *stack = stack_of(irp);
    u32 room = at32(stack, 4), code = at32(stack, 0x10);
    u32 *out = *(u32 **)((u8 *)irp + 0x30);
    if (code == IOCTL_GEOMETRY) {  // as the disk driver's: every sector a cylinder
        if (room < 24) {
            complete(irp, TOO_SMALL, 0);
            return;
        }
        out[0] = (u32)p->length, out[1] = (u32)(p->length >> 32);
        out[2] = 12, out[3] = 1, out[4] = 1, out[5] = SECTOR;
        complete(irp, 0, 24);
    } else if (code == IOCTL_PARTITION) {
        if (room < 32) {
            complete(irp, TOO_SMALL, 0);
            return;
        }
        for (int i = 0; i < 8; i++) out[i] = 0;
        u64 bytes = p->length * SECTOR;
        out[2] = (u32)bytes, out[3] = (u32)(bytes >> 32);
        complete(irp, 0, 32);
    } else {
        complete(irp, code == IOCTL_VERIFY ? 0 : BAD_REQUEST, 0);
    }
}

static void serve(const Request *request)
{
    const Partition *p = request->partition;
    PIRP irp = request->irp;
    if (state != READY || scsi.gone || !p->length) {
        complete(irp, NO_MEDIA, 0);
        return;
    }
    switch (stack_of(irp)[0]) {
    case MAJOR_READ: serve_transfer(p, irp, false); break;
    case MAJOR_WRITE: serve_transfer(p, irp, true); break;
    case MAJOR_FLUSH: complete(irp, 0, 0); break;  // nothing is kept back here
    case MAJOR_DEVICE_CONTROL: serve_control(p, irp); break;
    default: complete(irp, BAD_REQUEST, 0);
    }
}

// --- what is on the drive -------------------------------------------------------

static u32 little32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 little64(const u8 *p) { return little32(p) | (u64)little32(p + 4) << 32; }

static bool says(const u8 *sector, u32 at, const char *text)
{
    while (*text)
        if (sector[at++] != (u8)*text++) return false;
    return true;
}

static void forget_partitions(void)
{
    used = 0;
    for (u32 i = 0; i < letters; i++) partitions[i]->length = 0;
}

// The next free letter for this part of the drive.
static void add(u64 first, u64 length)
{
    if (!first || !length || first >= scsi.sectors || length > scsi.sectors - first) return;
    if (used == letters) {
        note("%u MB from sector %u: no free drive letter", (ULONG)(length >> 11), (ULONG)first);
        return;
    }
    Partition *p = partitions[used++];
    p->first = first, p->length = length;
}

// The partitions PCs keep for themselves get no letter.
static bool is_private(u32 type)  // MBR
{
    return type == 0x82 /* Linux swap */ || type == 0x27 /* Windows recovery */ || type == 0xEF /* EFI */;
}
static bool is_private_guid(const u8 *guid)  // GPT: the first part of the type's GUID, no two known ones share it
{
    static const u32 types[] = {
        0xC12A7328, 0x21686148,              // EFI, BIOS boot
        0xE3C9E316, 0xDE94BBA4, 0x5808C8AA,  // Microsoft: reserved, recovery, dynamic disks' database
        0x0657FD6D,                          // Linux swap
    };
    for (u32 i = 0; i < sizeof types / sizeof *types; i++)
        if (little32(guid) == types[i]) return true;
    return false;
}

#define IS_EXTENDED(type) ((type) == 0x05 || (type) == 0x0F || (type) == 0x85)
#define LOGICAL_MOST 64  // a chain that goes round ends too

// The logical partitions: a chain of small tables, each with one of them and the way to the next.
static bool find_logical(u64 extended)
{
    u64 at = extended;
    for (u32 i = 0; i < LOGICAL_MOST && at < scsi.sectors; i++) {
        if (!scsi_transfer(&scsi, at, 1, false)) return false;
        const u8 *entry = scsi.buffer + 446, *next = entry + 16;
        if (scsi.buffer[510] != 0x55 || scsi.buffer[511] != 0xAA) break;
        u32 start = little32(entry + 8), more = IS_EXTENDED(next[4]) ? little32(next + 8) : 0;
        if (entry[4] && start && !is_private(entry[4])) add(at + start, little32(entry + 12));
        if (!more) break;
        at = extended + more;
    }
    return true;
}

static bool find_gpt(void)
{
    if (!scsi_transfer(&scsi, 1, 1, false)) return false;
    const u8 *header = scsi.buffer;
    if (!says(header, 0, "EFI PART")) return true;
    u64 at = little64(header + 72);
    u32 count = little32(header + 80), size = little32(header + 84);
    if (size < 128 || size > SECTOR || size & (size - 1) || at >= scsi.sectors) return true;
    if (count > SCSI_MOST / size) count = SCSI_MOST / size;
    if (!scsi_transfer(&scsi, at, (count * size + SECTOR - 1) / SECTOR, false)) return false;
    for (u32 i = 0; i < count; i++) {
        const u8 *entry = scsi.buffer + i * size;
        u64 first = little64(entry + 32), last = little64(entry + 40);
        if (little64(entry) | little64(entry + 8) && !is_private_guid(entry) && last >= first) add(first, last + 1 - first);
    }
    return true;
}

// A partition table, and not a file system's first sector, which can end the same way.
static bool is_table(const u8 *s)
{
    if (s[510] != 0x55 || s[511] != 0xAA) return false;
    if (says(s, 3, "NTFS    ") || says(s, 3, "EXFAT   ") || says(s, 54, "FAT1") || says(s, 82, "FAT32")) return false;
    for (int i = 0; i < 4; i++)
        if (s[446 + 16 * i] & 0x7F) return false;
    return true;
}

// The drive's partitions (GPT, or MBR with logical ones), or all of it as one if it
// has no table. What is in them is for the file systems to find out. false: unreadable.
static bool find_partitions(void)
{
    u8 sector[SECTOR];
    forget_partitions();
    if (!scsi_transfer(&scsi, 0, 1, false)) return false;
    copy(sector, scsi.buffer, SECTOR);
    bool table = false;
    if (!says(sector, 0, "FATX") && is_table(sector))
        for (int i = 0; i < 4; i++) {
            const u8 *entry = sector + 446 + 16 * i;
            u32 type = entry[4], start = little32(entry + 8);
            if (!type || !start || start >= scsi.sectors) continue;
            table = true;
            if (type == 0xEE) {  // GPT; what else is in this table is there again
                forget_partitions();
                if (!find_gpt()) return false;
                break;
            }
            if (IS_EXTENDED(type)) {
                if (!find_logical(start)) return false;
            } else if (!is_private(type)) {
                add(start, little32(entry + 12));
            }
        }
    if (!table) partitions[0]->first = 0, partitions[0]->length = scsi.sectors, used = 1;
    return true;
}

// --- sticks coming and going ----------------------------------------------------

static bool attach(const USBPAD_USB *found)
{
    // SCSI commands in bulk-only wrappers: what every stick and disk speaks
    if (found->klass != 8 || found->protocol != 0x50 || (found->subclass != 6 && found->subclass != 5 && found->subclass != 2)) return false;
    if (plugged_in || (state == READY && !pulled)) return false;  // one drive
    plugged = *found;
    plugged_in = true;
    KeSetEvent(&wake, 1, FALSE);
    return true;
}

static void detach(int id)
{
    if (plugged_in && plugged.id == id) plugged_in = false;
    if (scsi.device.id == id) pulled = true;
    KeSetEvent(&wake, 1, FALSE);
}

static const USBPAD_CLASS class_driver = { attach, detach };

static bool measure;  // USBDRIVE_LOG

// How fast the stick reads, for the log: pieces of 64 KB, then of 4 KB as the file system's own.
static void note_speed(void)
{
    static const struct { u32 sectors, pieces; } runs[] = { { 128, 32 }, { 8, 64 } };
    for (int k = 0; k < 2; k++) {
        u32 n = runs[k].sectors, pieces = runs[k].pieces;
        if ((u64)n * pieces > scsi.sectors) return;
        u64 start = KeQueryInterruptTime();
        for (u32 i = 0; i < pieces; i++)
            if (!scsi_transfer(&scsi, (u64)i * n, n, false)) return;
        u32 ms = (u32)(KeQueryInterruptTime() - start) / 10000;
        note("reads of %u KB: %u KB/s", (ULONG)(n / 2), (ULONG)(n / 2 * pieces * 1000 / (ms ? ms : 1)));
    }
}

static char letter_of(const Partition *p) { return (char)('F' + p->number - 6); }

static void bring_up(void)
{
    scsi.usb = usb;
    scsi.device = plugged;
    scsi.sectors = 0, scsi.apart = false;
    pulled = false;
    u64 start = KeQueryInterruptTime();
    bool good = scsi_start(&scsi) && find_partitions();
    if (good) note("ready after %u ms, partitions: %u", (ULONG)(KeQueryInterruptTime() - start) / 10000, (ULONG)used);
    else if (!scsi.gone) note("the drive cannot be read");
    for (u32 i = 0; good && i < used; i++) {
        char letter[2] = { letter_of(partitions[i]), 0 };
        note("%s: %u MB from sector %u", letter, (ULONG)(partitions[i]->length >> 11), (ULONG)partitions[i]->first);
    }
    if (measure && !scsi.gone && scsi.sectors) note_speed();
    if (good) state = READY, show_used();
    // Not earlier: attach() would take a second drive while this one is read
    if (plugged.id == scsi.device.id) plugged_in = false;
}

// No drive (any more): its letters go, and what waits for it ends.
static void none(void)
{
    state = EMPTY;
    used = 0;
    show_used();
    for (Request r; next_request(&r);) complete(r.irp, NO_MEDIA, 0);
}

static void drop(void)
{
    pulled = false;
    scsi.device.id = 0;
    if (state != READY) return;
    // First, so that what the file systems still ask for while they let go ends at once
    none();
    for (u32 i = 0; i < letters; i++) {
        PDEVICE_OBJECT device = partitions[i]->device;
        NTSTATUS status = device->MountedOrSelfDevice ? IoDismountVolume(device) : 0;
        if (!NT_SUCCESS(status)) note("dismount %x", (ULONG)status);
    }
    note("drive pulled");
}

#define USBPAD_WAIT_MS 5000  // it loads after us, or is not there
#define HOLD_MS 20000        // for so long all letters are there if nobody asks for one: titles have started USB by then

static VOID NTAPI drive_thread(PVOID context)
{
    (void)context;
    // Above the title's threads, as a hard disk's completions are; it sleeps while a transfer runs.
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    u64 start = KeQueryInterruptTime();
    for (;;) {
        LARGE_INTEGER soon = { .QuadPart = -200000 };  // 20 ms
        KeWaitForSingleObject(&wake, Executive, KernelMode, FALSE, state == LOOKING ? &soon : NULL);
        if (!usb && state == LOOKING) {
            usb = usbpad_find();
            if (usb && !usb->usb_class(&class_driver)) usb = NULL, note("usbpad has a class driver already"), none();
            else if (!usb && KeQueryInterruptTime() - start > USBPAD_WAIT_MS * 10000ull) note("needs the usbpad.dll of the same build"), none();
        }
        if (pulled) drop();
        if (plugged_in) bring_up();
        // Everything plugged in has been offered: without a stick by now, there is none.
        bool asked = wanted || KeQueryInterruptTime() - start > HOLD_MS * 10000ull;
        if (state == LOOKING && usb && asked && usb->usb_start() && !plugged_in) none();
        if (state == LOOKING) continue;
        for (Request r; next_request(&r);) {
            serve(&r);
            if (pulled) drop();
        }
    }
}

// --- the letters ----------------------------------------------------------------

static bool partition_there(ULONG number)
{
    char path[] = "\\Device\\Harddisk0\\Partition??";
    ULONG n = sizeof path - 3;
    if (number >= 10) path[n++] = (char)('0' + number / 10);
    path[n++] = (char)('0' + number % 10);
    path[n] = 0;
    ANSI_STRING name;
    PVOID object;
    RtlInitAnsiString(&name, path);
    // the device alone: opening the partition would mount it
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, &object))) return false;
    ObfDereferenceObject(object);
    return true;
}

// A device for this partition number, not in the kernel's table yet.
static bool add_letter(DRIVER_OBJECT *driver, ULONG number)
{
    static char text[] = "\\Device\\UsbDrive";  // the first one's: by its driver the overlay knows the others
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, text);
    if (!NT_SUCCESS(IoCreateDevice(driver, sizeof(Partition), letters ? NULL : &name, 7 /* FILE_DEVICE_DISK */, FALSE, &device))) return false;
    device->Flags |= 4;  // DO_DIRECT_IO: requests come with the caller's buffer
    device->SectorSize = SECTOR;
    device->AlignmentRequirement = 1;
    device->Flags &= ~0x10u;  // DO_DEVICE_INITIALIZING
    Partition *p = device->DeviceExtension;
    *p = (Partition){ .device = device, .number = number };
    partitions[letters++] = p;
    return true;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    const CERBIOS_BUILD *build = cerbios_build();
    if (!build) {
        note("unknown Cerbios build");
        return STATUS_UNSUCCESSFUL;
    }
    char *ini = ini_load();
    const char *set = ini_value(ini, "USBDRIVE_LETTER");
    ULONG from = 6;
    measure = ini_bool(ini, "USBDRIVE_LOG", false);
    if (set && ini_upper(*set) >= 'F' && ini_upper(*set) <= 'N') from = 6 + ini_upper(*set) - 'F';
    ini_free(ini);

    static DRIVER_OBJECT driver;
    for (int i = 0; i < MAJOR_COUNT; i++) driver.MajorFunction[i] = dispatch;
    scsi.buffer = MmAllocateContiguousMemory(SCSI_MOST);
    scsi.wrappers = MmAllocateContiguousMemory(4096);
    bool memory = scsi.buffer && scsi.wrappers;
    for (; memory && !letters && from; from = from > 6 ? 6 : 0)  // from F: if there is none after USBDRIVE_LETTER
        for (ULONG n = from; memory && n <= 14; n++)
            if (!partition_there(n)) memory = add_letter(&driver, n);
    if (!memory || !letters) {
        note(memory ? "no free drive letter" : "no memory");
        return STATUS_UNSUCCESSFUL;
    }

    KeInitializeEvent(&wake, SynchronizationEvent, FALSE);
    // All letters until the bus has been looked at: a title that starts from the drive is opened before that
    kernel_table = (PDEVICE_OBJECT volatile *)build->disk_partitions;
    for (u32 i = 0; i < letters; i++) show(partitions[i], true);
    char letter[2] = { letter_of(partitions[0]), 0 };
    note("USB drives: letters from %s: on", letter);
    HANDLE thread;
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, NULL, drive_thread, NULL, FALSE))) {
        none();
        return STATUS_UNSUCCESSFUL;
    }
    NtClose(thread);
    return STATUS_SUCCESS;
}
