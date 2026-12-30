// fatfsd: see fatfsd.h. The way into the kernel's mount, the worker and its
// queue, volumes coming and going.
#include "fatfsd.h"
#include "../plugin.h"
#include "../cerbios.h"

#define IOCTL_PARTITION 0x74004
#define FILE_SYSTEM_DEVICE 8   // FILE_DEVICE_DISK_FILE_SYSTEM
#define DIRECT_IO 4            // DEVICE_OBJECT.Flags: the caller's buffer is held in memory
#define SHUTDOWN_WAIT_MS 3000

static PKTHREAD worker;
static KEVENT wake;                     // the worker's
static LIST_ENTRY requests, jobs;       // IRPs; Jobs. DISPATCH_LEVEL
static DRIVER_OBJECT driver;
static NTSTATUS(NTAPI *fatx_mount)(PDEVICE_OBJECT disk);
static const CERBIOS_BUILD *build;
static void *(NTAPI *patch_branch)(void *site, void *target);
static HAL_SHUTDOWN_REGISTRATION shutdown;

// What the worker does besides requests, for a caller that waits.
typedef struct Job {
    LIST_ENTRY entry;
    enum { MOUNT, DISMOUNT, FLUSH, REQUEST } what;
    PDEVICE_OBJECT device;
    PIRP irp;
    NTSTATUS result;
    KEVENT done;
} Job;

static void queue(LIST_ENTRY *list, LIST_ENTRY *entry)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    InsertTailList(list, entry);
    KfLowerIrql(irql);
    KeSetEvent(&wake, 1, FALSE);
}

static LIST_ENTRY *next(LIST_ENTRY *list)
{
    KIRQL irql = KeRaiseIrqlToDpcLevel();
    LIST_ENTRY *entry = list->Flink != list ? list->Flink : NULL;
    if (entry) RemoveEntryList(entry);
    KfLowerIrql(irql);
    return entry;
}

static bool run(Job *job, LARGE_INTEGER *most)
{
    KeInitializeEvent(&job->done, NotificationEvent, FALSE);
    queue(&jobs, &job->entry);
    return KeWaitForSingleObject(&job->done, Executive, KernelMode, FALSE, most) == STATUS_SUCCESS;
}

/* Cerbios' virtual disc, when an ISO lies on the volume, gives its reads a
 * completion routine whose context is in its own stack frame, and that frame
 * is gone once its last read is "pending" (docs/cerbios-vdisk.md). So the read
 * gets a copy. A read across the end of a split ISO's part is two, which count
 * themselves down in that one context: the first is waited for, then the
 * second is the only one left.
 * The reader of compressed images (every other completion routine) waits for each
 * read itself, but is woken without a boost: behind a busy title that costs up
 * to 20 ms a read of 4 KB. Waited for here, it is woken with one. */
typedef struct { PIRP irp; u32 left; } DiscContext;
static DiscContext *disc_context(PIRP irp)
{
    const Stack *s = stack_of(irp);
    return (u32)s->completion == build->vdisk_completion ? s->context : NULL;
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    (void)device;
    // Completing a request can close a file, in the worker itself: nobody else would do it.
    if (KeGetCurrentThread() == worker) return serve(irp);
    stack_of(irp)->control |= 1;  // SL_PENDING_RETURNED
    if (stack_of(irp)->completion) {
        DiscContext *context = disc_context(irp);
        DiscContext *copy = context && context->left == 1 ? ExAllocatePool(sizeof *copy) : NULL;
        if (!copy) {
            Job job = { .what = REQUEST, .irp = irp };
            run(&job, NULL);
            return STATUS_PENDING;
        }
        *copy = *context;
        stack_of(irp)->context = copy;
    }
    queue(&requests, &irp->Tail.Overlay.ListEntry);
    return STATUS_PENDING;
}

// --- volumes --------------------------------------------------------------------

static void note_volume(const Volume *v)
{
    char name[] = "a disk";
    for (u32 i = 0; i < 40; i++)
        if (((PDEVICE_OBJECT *)build->disk_partitions)[i] == v->target && i % 20 >= 6 && i % 20 <= 14)
            name[0] = (char)('F' + i % 20 - 6), name[1] = ':', name[2] = 0;
    note("%s %s, %u MB, clusters of %u KB", name,
         v->fs.fs_type == FS_EXFAT ? "exFAT" : v->fs.fs_type == FS_FAT32 ? "FAT32" : "FAT",
         (ULONG)(((u64)(v->fs.n_fatent - 2) * v->fs.csize) >> 11), (ULONG)v->fs.csize / 2);
}

static NTSTATUS mount_volume(PDEVICE_OBJECT disk)
{
    u32 number = 0, partition[8];
    while (number < FF_VOLUMES && volumes[number]) number++;
    if (number == FF_VOLUMES || !disk_start()) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = IoSynchronousDeviceIoControlRequest(IOCTL_PARTITION, disk, NULL, 0, partition, sizeof partition, NULL, FALSE);
    if (!NT_SUCCESS(status)) return status;
    PDEVICE_OBJECT device;
    status = IoCreateDevice(&driver, sizeof(Volume), NULL, FILE_SYSTEM_DEVICE, FALSE, &device);
    if (!NT_SUCCESS(status)) return status;
    Volume *v = device->DeviceExtension;
    v->target = disk;
    v->device = device;
    v->sectors = ((u64)partition[3] << 32 | partition[2]) / SECTOR;
    v->root[0] = (char)('0' + number), v->root[1] = ':';
    v->whole.kind = THE_VOLUME;
    v->whole.path = v->root;
    v->trouble = STATUS_UNRECOGNIZED_VOLUME;
    volumes[number] = v;
    if (f_mount(&v->fs, v->root, 1) != FR_OK) {
        status = v->trouble;
        f_mount(NULL, v->root, 0);
        disk_forget(v);
        volumes[number] = NULL;
        IoDeleteDevice(device);
        return status;
    }
    device->SectorSize = SECTOR;
    if (device->AlignmentRequirement < disk->AlignmentRequirement) device->AlignmentRequirement = disk->AlignmentRequirement;
    device->Flags = (device->Flags | DIRECT_IO) & ~0x10u;  // DO_DEVICE_INITIALIZING
    ObfReferenceObject(disk);
    disk->MountedOrSelfDevice = device;  // from here on it is found
    note_volume(v);
    return STATUS_SUCCESS;
}

static NTSTATUS dismount_volume(PDEVICE_OBJECT device)
{
    Volume *v = device->DeviceExtension;
    PDEVICE_OBJECT disk = v->target;
    if (!disk) return STATUS_VOLUME_DISMOUNTED;
    files_let_go(v);
    f_mount(NULL, v->root, 0);
    disk_forget(v);
    volumes[v->root[0] - '0'] = NULL;
    v->target = NULL;
    disk->MountedOrSelfDevice = NULL;
    ObfDereferenceObject(disk);
    IoDeleteDevice(device);  // goes when the last file on it is closed
    return STATUS_SUCCESS;
}

// In place of the kernel's call of its FATX, in the thread that opens something on the disk.
static NTSTATUS NTAPI mount(PDEVICE_OBJECT disk)
{
    KeEnterCriticalRegion();  // so that a pause of the title waits for the end, as FATX's own mount
    NTSTATUS status = fatx_mount(disk);
    if (status == STATUS_UNRECOGNIZED_VOLUME) {
        Job job = { .what = MOUNT, .device = disk };
        run(&job, NULL);
        status = job.result;
    }
    KeLeaveCriticalRegion();
    return status;
}

static NTSTATUS NTAPI dismount(PDEVICE_OBJECT device)
{
    Job job = { .what = DISMOUNT, .device = device };
    run(&job, NULL);
    return job.result;
}

static VOID NTAPI worker_thread(PVOID context)
{
    (void)context;
    worker = KeGetCurrentThread();
    // Above the title's threads, as a disk's completions are: whoever waits for it may be urgent.
    KeSetPriorityThread(worker, LOW_REALTIME_PRIORITY);
    for (;;) {
        KeWaitForSingleObject(&wake, Executive, KernelMode, FALSE, NULL);
        for (LIST_ENTRY *entry;;) {
            if ((entry = next(&jobs))) {
                Job *job = CONTAINING_RECORD(entry, Job, entry);
                if (job->what == MOUNT) job->result = mount_volume(job->device);
                else if (job->what == DISMOUNT) job->result = dismount_volume(job->device);
                else if (job->what == REQUEST) serve(job->irp);
                else for (u32 i = 0; i < FF_VOLUMES; i++) if (volumes[i]) files_flush(volumes[i]);
                KeSetEvent(&job->done, 1, FALSE);
            } else if ((entry = next(&requests))) {
                PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
                DiscContext *copy = disc_context(irp);
                serve(irp);
                if (copy) ExFreePool(copy);
            } else {
                break;
            }
        }
    }
}

/* Before every reboot, a crash's too. The kernel's code survives a quick
 * reboot and this plugin does not: the call goes back to FATX. What programs
 * left open is brought to the disk, unless this is a crash. */
static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    patch_branch((void *)build->mount_call, (void *)build->fatx_mount);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || KeGetCurrentThread() == worker) return;
    static Job job = { .what = FLUSH };
    LARGE_INTEGER most = { .QuadPart = -SHUTDOWN_WAIT_MS * 10000ll };
    run(&job, &most);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    build = cerbios_build();
    const u8 *site = build ? (const u8 *)build->mount_call : NULL;
    if (!site || *site != 0xE8) {
        note("unknown Cerbios build");
        return STATUS_UNSUCCESSFUL;
    }
    patch_branch = info->patch_branch;
    fatx_mount = (NTSTATUS(NTAPI *)(PDEVICE_OBJECT))build->fatx_mount;
    for (int i = 0; i < MAJOR_COUNT; i++) driver.MajorFunction[i] = dispatch;
    driver.DriverDismountVolume = dismount;
    InitializeListHead(&requests);
    InitializeListHead(&jobs);
    KeInitializeEvent(&wake, SynchronizationEvent, FALSE);
    HANDLE thread;
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, NULL, worker_thread, NULL, FALSE))) {
        note("no memory");
        return STATUS_UNSUCCESSFUL;
    }
    NtClose(thread);
    patch_branch((void *)site, (void *)mount);
    shutdown.NotificationRoutine = on_shutdown;
    shutdown.Priority = 1;  // while the stick's bus still runs: usbpad's is 0
    HalRegisterShutdownNotification(&shutdown, TRUE);
    return STATUS_SUCCESS;
}
