#pragma once
/* A file system for fsd, as a plugin of its own (fatfsd). fsd has all that is
 * the same for every file system: the way into the kernel's mount, the file
 * requests of the title, who has what open, a small cache. A file system plugin has the
 * rest behind this table, and offers it with fsd_offer(). fsd looks for the
 * tables when a disk is to be mounted, so the order the plugins are loaded in
 * does not matter, and one that is not there costs nothing.
 *
 * All calls come from fsd's one thread, at passive level, one after the other:
 * no locks, and static buffers will do.
 *
 * Paths are UTF-8, begin with the volume's root and have backslashes:
 * root "3:" makes "3:\folder\file". What a name may hold is the file system's
 * to check, and case, if it has none (STATUS_OBJECT_NAME_INVALID). */
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>

#define FSD_DEVICE "\\Device\\FileSystem0"  // and 1, 2...: the first one that is free
#define FSD_SYSTEMS 8
#define FSD_VERSION 1
#define FSD_REST_MS 2000
#define FSD_SECTOR 512u
#define FSD_NAME_MOST 765u  // bytes of a name in UTF-8: 255 characters of up to 3

// The disk below: a partition, or a whole stick (which may be one volume without a table). Small reads come from fsd's cache, and small
// writes may wait there, but not longer than the call from fsd's side takes that caused them.
typedef struct FSD_DISK {
    unsigned long long sectors;
    NTSTATUS trouble;  // of the last transfer that failed
    bool (*read)(struct FSD_DISK *disk, void *buffer, unsigned long long sector, unsigned long count);
    bool (*write)(struct FSD_DISK *disk, const void *buffer, unsigned long long sector, unsigned long count);
    bool in_order;     // the file system's to set, in mount(): no write waits, for one with a journal
} FSD_DISK;

typedef struct FSD_VOLUME {
    void *own;         // the file system's, for the calls below
    const char *root;  // what paths begin with; stays there until unmount
    const char *kind;  // "exFAT"
    unsigned long long clusters;
    unsigned long cluster_sectors, serial;
} FSD_VOLUME;

typedef struct FSD_INFO {
    unsigned long attributes;        // FILE_ATTRIBUTE_READONLY, _HIDDEN, _SYSTEM, _ARCHIVE, _DIRECTORY
    unsigned long long size;
    LARGE_INTEGER created, written;  // 0: not known
    const char *name;                // list_next only; until the next call
} FSD_INFO;

// A plugin may be compiled for another target than fsd (ntfsd); these are what could differ.
_Static_assert(sizeof(void *) != 4 || (__builtin_offsetof(FSD_VOLUME, clusters) == 16 && __builtin_offsetof(FSD_INFO, size) == 8 && sizeof(FSD_INFO) == 40), "fsd's structures");

// Two names of one file or folder (a short one, other case) have the same.
typedef struct FSD_PLACE {
    unsigned long long place;
    unsigned long entry;
} FSD_PLACE;

enum { FSD_WRITE = 1, FSD_NEW = 2 };  // open: also to write; the file is to be made (and is not there)

typedef struct FSD_SYSTEM {
    unsigned long version;  // FSD_VERSION
    /* STATUS_UNRECOGNIZED_VOLUME: another file system may try. The disk stays
     * there until unmount. */
    NTSTATUS (*mount)(FSD_DISK *disk, FSD_VOLUME *volume);
    void (*unmount)(void *own);
    NTSTATUS (*space)(void *own, unsigned long long *clusters);  // free ones

    // Never asked about the root, which is a folder. STATUS_OBJECT_NAME_NOT_FOUND, _PATH_NOT_FOUND
    NTSTATUS (*look)(void *own, const char *path, FSD_INFO *info);
    NTSTATUS (*place)(void *own, const char *path, FSD_PLACE *place);  // a folder's
    /* attributes: 0 leaves them, FILE_ATTRIBUTE_NORMAL is none. Times: 0 and -1 leave them. */
    NTSTATUS (*change)(void *own, const char *path, const FSD_INFO *to);
    NTSTATUS (*make_folder)(void *own, const char *path);
    NTSTATUS (*remove)(void *own, const char *path);  // a file nobody has open, or an empty folder; may refuse a read-only one
    NTSTATUS (*rename)(void *own, const char *from, const char *to);  // STATUS_OBJECT_NAME_COLLISION: `to` is there, and is another one

    // Files. One is opened once, however many programs have it open.
    NTSTATUS (*open)(void *own, const char *path, unsigned long how, void **file, FSD_PLACE *place);
    void (*close)(void *file);
    unsigned long long (*size)(void *file);
    NTSTATUS (*read)(void *file, unsigned long long offset, void *buffer, unsigned long length, unsigned long *moved);
    /* All of it, or STATUS_DISK_FULL and the file is as long as it was. Writing
     * behind the end makes it longer. */
    NTSTATUS (*write)(void *file, unsigned long long offset, const void *buffer, unsigned long length);
    NTSTATUS (*resize)(void *file, unsigned long long size);
    NTSTATUS (*sync)(void *file);

    // A folder's content, without "." and "..". list_next: STATUS_NO_MORE_FILES at the end
    NTSTATUS (*list_open)(void *own, const char *path, void **list);
    NTSTATUS (*list_next)(void *list, FSD_INFO *info);
    NTSTATUS (*list_restart)(void *list);
    void (*list_close)(void *list);

    /* May be NULL. Nothing has been written for FSD_REST_MS, or the console is about to
     * restart: leave the disk as if it were unmounted now, but go on. */
    void (*rest)(void *own);
} FSD_SYSTEM;

// PluginEntry's last step. Kept by pointer, for as long as the title runs.
static inline NTSTATUS fsd_offer(const FSD_SYSTEM *system)
{
    static DRIVER_OBJECT driver;
    static char text[] = FSD_DEVICE;
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    for (int i = 0; i < FSD_SYSTEMS && !NT_SUCCESS(status); i++) {
        text[sizeof text - 2] = (char)('0' + i);
        RtlInitAnsiString(&name, text);
        status = IoCreateDevice(&driver, sizeof system, &name, 0x22 /* FILE_DEVICE_UNKNOWN */, FALSE, &device);
    }
    if (!NT_SUCCESS(status)) return status;
    *(const FSD_SYSTEM **)device->DeviceExtension = system;
    device->Flags &= ~0x10u;  // DO_DEVICE_INITIALIZING
    return STATUS_SUCCESS;
}

/* A reader's page may be mapped read-only (the disc file system's cache, when an
 * ISO lies on the volume), which disks fill by DMA: a copy needs write
 * protection lifted, with interrupts off meanwhile (as netiso's copy_to_reader). */
static inline void fsd_copy_to_reader(void *to, const void *from, unsigned long bytes)
{
    unsigned long flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000ul));
    __asm__ volatile("cld; rep movsb" : "+D"(to), "+S"(from), "+c"(bytes)::"memory");
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0));
    __asm__ volatile("push %0; popf" ::"r"(flags) : "cc");
}

// What the kernel's header leaves out
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xC0000002)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xC0000003)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xC000000F)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056)
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)0xC00000A2)
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007F)
#define STATUS_DIRECTORY_NOT_EMPTY ((NTSTATUS)0xC0000101)
#define STATUS_FILE_CORRUPT_ERROR ((NTSTATUS)0xC0000102)
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xC0000103)
#define STATUS_CANNOT_DELETE ((NTSTATUS)0xC0000121)
#define STATUS_FILE_CLOSED ((NTSTATUS)0xC0000128)
#define STATUS_UNRECOGNIZED_VOLUME ((NTSTATUS)0xC000014F)
#define STATUS_VOLUME_DISMOUNTED ((NTSTATUS)0xC000026E)

static inline void *fsd_allocate(unsigned long bytes)
{
    unsigned char *memory = ExAllocatePool(bytes);
    for (unsigned long i = 0; memory && i < bytes; i++) memory[i] = 0;
    return memory;
}
