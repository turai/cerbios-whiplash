// usbdrive: see usbdrive.h. The partition's device, the queue of its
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
static PDEVICE_OBJECT device;
static KEVENT wake;  // the thread's

static volatile enum {
    LOOKING,  // the bus has not been looked at yet: requests wait
    EMPTY,
    READY,
} state = LOOKING;
static volatile bool wanted;         // a request came while LOOKING
static USBPAD_USB plugged;           // from attach, for the thread
static volatile bool plugged_in, pulled;
static u64 first, length;            // the file system's place on the stick, in sectors
static bool fatx;                    // it is FATX

#define QUEUE_SIZE 64
static PIRP queue[QUEUE_SIZE];
static u32 queue_head, queue_tail;  // DISPATCH_LEVEL

static PIRP next_request(void)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    PIRP irp = queue_head != queue_tail ? queue[queue_head++ % QUEUE_SIZE] : NULL;
    KfLowerIrql(irql);
    return irp;
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT unused, PIRP irp)
{
    (void)unused;
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    bool take = state != EMPTY && queue_tail - queue_head < QUEUE_SIZE;
    if (take) {
        stack_of(irp)[3] |= 1;  // SL_PENDING_RETURNED, before the thread may complete it
        queue[queue_tail++ % QUEUE_SIZE] = irp;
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

static void serve_transfer(PIRP irp, bool write)
{
    const u8 *stack = stack_of(irp);
    u32 bytes = at32(stack, 4), done = 0;
    u64 offset = *(const u64 *)(stack + 0xC);
    u8 *buffer = buffer_of(irp);
    if ((bytes | (u32)offset) & (SECTOR - 1) || (offset + bytes) / SECTOR > length) {
        complete(irp, BAD_PARAMETER, 0);
        return;
    }
    while (done < bytes) {
        u32 n = bytes - done < SCSI_MOST ? bytes - done : SCSI_MOST;
        u64 sector = first + (offset + done) / SECTOR;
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

static void serve_control(PIRP irp)
{
    const u8 *stack = stack_of(irp);
    u32 room = at32(stack, 4), code = at32(stack, 0x10);
    u32 *out = *(u32 **)((u8 *)irp + 0x30);
    if (code == IOCTL_GEOMETRY) {  // as the disk driver's: every sector a cylinder
        if (room < 24) {
            complete(irp, TOO_SMALL, 0);
            return;
        }
        out[0] = (u32)length, out[1] = (u32)(length >> 32);
        out[2] = 12, out[3] = 1, out[4] = 1, out[5] = SECTOR;
        complete(irp, 0, 24);
    } else if (code == IOCTL_PARTITION) {
        if (room < 32) {
            complete(irp, TOO_SMALL, 0);
            return;
        }
        for (int i = 0; i < 8; i++) out[i] = 0;
        u64 bytes = length * SECTOR;
        out[2] = (u32)bytes, out[3] = (u32)(bytes >> 32);
        complete(irp, 0, 32);
    } else {
        complete(irp, code == IOCTL_VERIFY ? 0 : BAD_REQUEST, 0);
    }
}

static void serve(PIRP irp)
{
    if (state != READY || scsi.gone) {
        complete(irp, NO_MEDIA, 0);
        return;
    }
    switch (stack_of(irp)[0]) {
    case MAJOR_READ: serve_transfer(irp, false); break;
    case MAJOR_WRITE: serve_transfer(irp, true); break;
    case MAJOR_FLUSH: complete(irp, 0, 0); break;  // nothing is kept back here
    case MAJOR_DEVICE_CONTROL: serve_control(irp); break;
    default: complete(irp, BAD_REQUEST, 0);
    }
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

static bool is_fatx(const u8 *s) { return s[0] == 'F' && s[1] == 'A' && s[2] == 'T' && s[3] == 'X'; }
static u32 little32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* Where FATX is: the whole stick, or a partition of its table. The whole stick
 * too if there is none: fatfsd finds what else may be on it. false: unreadable. */
static bool find_volume(void)
{
    u8 sector[SECTOR];
    if (!scsi_transfer(&scsi, 0, 1, false)) return false;
    copy(sector, scsi.buffer, SECTOR);
    first = 0, length = scsi.sectors, fatx = true;
    if (is_fatx(sector)) return true;
    if (sector[510] == 0x55 && sector[511] == 0xAA)
        for (int i = 0; i < 4; i++) {
            const u8 *entry = sector + 446 + 16 * i;
            u64 start = little32(entry + 8), size = little32(entry + 12);
            if (!entry[4] || !start || !size || start + size > scsi.sectors) continue;
            if (!scsi_transfer(&scsi, start, 1, false)) return false;
            if (!is_fatx(scsi.buffer)) continue;
            first = start, length = size;
            return true;
        }
    fatx = false;
    return true;
}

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

static void bring_up(void)
{
    scsi.usb = usb;
    scsi.device = plugged;
    scsi.sectors = 0;
    pulled = false;
    plugged_in = false;
    u64 start = KeQueryInterruptTime();
    bool good = scsi_start(&scsi) && find_volume();
    if (good) note("%s, %u MB from sector %u; ready after %u ms", fatx ? "FATX" : "not FATX (for fatfsd.dll)", (ULONG)(length >> 11),
                   (ULONG)first, (ULONG)(KeQueryInterruptTime() - start) / 10000);
    else if (!scsi.gone) note("the drive cannot be read");
    if (measure && !scsi.gone && scsi.sectors) note_speed();
    if (good) state = READY;
}

static void drop(void)
{
    pulled = false;
    scsi.device.id = 0;
    if (state != READY) return;
    // First, so that what the file system still asks for while it lets go ends at once
    state = EMPTY;
    for (PIRP irp; (irp = next_request());) complete(irp, NO_MEDIA, 0);
    NTSTATUS status = device->MountedOrSelfDevice ? IoDismountVolume(device) : 0;
    note("drive pulled (dismount %x)", (ULONG)status);
}

#define USBPAD_WAIT_MS 5000   // it loads after us, or is not there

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
            if (usb && !usb->usb_class(&class_driver)) usb = NULL, note("usbpad has a class driver already"), state = EMPTY;
            else if (!usb && KeQueryInterruptTime() - start > USBPAD_WAIT_MS * 10000ull) note("needs the usbpad.dll of the same build"), state = EMPTY;
        }
        if (pulled) drop();
        if (plugged_in) bring_up();
        // Everything plugged in has been offered: without a stick by now, there is none.
        if (state == LOOKING && usb && wanted && usb->usb_start() && !plugged_in) state = EMPTY;
        if (state == LOOKING) continue;
        for (PIRP irp; (irp = next_request());) {
            serve(irp);
            if (pulled) drop();
        }
    }
}

// --- the partition --------------------------------------------------------------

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

static char letter_of(ULONG partition) { return (char)('F' + partition - 6); }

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
    ULONG partition = 0;
    measure = ini_bool(ini, "USBDRIVE_LOG", false);
    if (set && ini_upper(*set) >= 'F' && ini_upper(*set) <= 'N') partition = 6 + ini_upper(*set) - 'F';
    ini_free(ini);
    if (partition && partition_there(partition)) {
        note("USBDRIVE_LETTER is a partition of the hard disk: the first free letter is used");
        partition = 0;
    }
    for (ULONG n = 6; !partition && n <= 14; n++)
        if (!partition_there(n)) partition = n;
    if (!partition) {
        note("no free drive letter");
        return STATUS_UNSUCCESSFUL;
    }

    static DRIVER_OBJECT driver;
    for (int i = 0; i < MAJOR_COUNT; i++) driver.MajorFunction[i] = dispatch;
    scsi.buffer = MmAllocateContiguousMemory(SCSI_MOST);
    scsi.wrappers = MmAllocateContiguousMemory(4096);
    ANSI_STRING name;
    RtlInitAnsiString(&name, "\\Device\\UsbDrive");
    if (!scsi.buffer || !scsi.wrappers || !NT_SUCCESS(IoCreateDevice(&driver, 0, &name, 7 /* FILE_DEVICE_DISK */, FALSE, &device))) {
        note("no memory");
        return STATUS_UNSUCCESSFUL;
    }
    device->Flags |= 4;  // DO_DIRECT_IO: requests come with the caller's buffer
    device->SectorSize = SECTOR;
    device->AlignmentRequirement = 1;
    device->Flags &= ~0x10u;  // DO_DEVICE_INITIALIZING

    KeInitializeEvent(&wake, SynchronizationEvent, FALSE);
    HANDLE thread;
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, NULL, drive_thread, NULL, FALSE))) return STATUS_UNSUCCESSFUL;
    NtClose(thread);
    ((PDEVICE_OBJECT volatile *)build->disk_partitions)[partition] = device;
    char letter[2] = { letter_of(partition), 0 };
    note("the USB drive is %s: (partition %u)", letter, partition);
    return STATUS_SUCCESS;
}
