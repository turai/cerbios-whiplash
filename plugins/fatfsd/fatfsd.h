#pragma once
/* fatfsd: FAT32 and exFAT (also FAT12 and FAT16) on any disk of the console.
 *
 * The kernel mounts a disk's file system when the disk is first used, and
 * FATX is the only one it knows. fatfsd stands at that place: a disk whose
 * content FATX does not recognize is offered to FatFs (fatfs.lib). If FatFs knows
 * it, the disk gets a volume device of fatfsd's, and files are opened, read
 * and written there from then on. That works for a partition of the hard disk
 * as for usbdrive's stick; nothing above notices a difference but the names,
 * which may be longer than FATX's 42 characters.
 *
 * All of FatFs runs in one thread, the worker (fatfsd.c): a request is queued
 * and the caller waits. So a paused title (the overlay's menu) never holds the
 * file system, and FatFs needs no locks and little of a title's stack. */
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>
#include "ff.h"
#include "../note.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define SECTOR 512u

// A file or folder somebody has open, once for all who do.
typedef struct Node {
    struct Node *next;
    enum { A_FILE, A_FOLDER, THE_VOLUME } kind;
    u64 place;             // where its directory entry is (of a folder: its first cluster), so
    u32 entry;             // that two names of one file (a short one, other case) are one node
    u32 objects, handles;  // file objects that point here; those whose handle is still open
    SHARE_ACCESS share;
    bool remove;           // goes with the last handle
    bool open, writable;   // `file` below
    bool no_map;           // too many pieces for a map, or the file grows
    char *path;            // FatFs's: "3:\folder\file", UTF-8; the root is "3:"
    DWORD *map;            // FatFs's list of the file's pieces, for seeking far
    FIL file;
} Node;

typedef struct Volume {
    FATFS fs;
    PDEVICE_OBJECT target;  // the disk; NULL: dismounted
    PDEVICE_OBJECT device;  // ours, on which files are opened. This struct is its extension
    char root[3];           // "3:"
    u64 sectors;            // of the target
    NTSTATUS trouble;       // of the last transfer that failed
    Node *nodes;
    Node whole;             // the volume opened by its own name
} Volume;
extern Volume *volumes[FF_VOLUMES];  // by FatFs's drive number

// The kernel's IO_STACK_LOCATION (3.1.0: written by IoParseDevice and the Nt file calls).
typedef struct Stack {
    u8 major, minor, flags, control;
    union {
        struct { ACCESS_MASK access; u32 options; u16 attributes, share; const OBJECT_STRING *name; } create;
        struct { u32 length, buffer_offset, offset[2]; } transfer;
        struct { u32 length, class; PFILE_OBJECT folder; } information;
        struct { u32 length; const OBJECT_STRING *pattern; u32 class; } listing;
        struct { u32 out_length; void *in; u32 in_length, code; } control_code;
        u32 parameters[5];
    };
    PDEVICE_OBJECT device;
    PFILE_OBJECT file;
    void *completion, *context;
} Stack;
_Static_assert(sizeof(Stack) == 0x28 && __builtin_offsetof(Stack, device) == 0x18, "stack location");
_Static_assert(__builtin_offsetof(IRP, Tail.Overlay.ListEntry) == 0x54, "IRP");
_Static_assert(__builtin_offsetof(IRP, UserBuffer) == 0x30, "IRP");
_Static_assert(__builtin_offsetof(FILE_OBJECT, FsContext) == 8, "file object");
_Static_assert(__builtin_offsetof(DEVICE_OBJECT, DeviceExtension) == 0x18 && __builtin_offsetof(DEVICE_OBJECT, SectorSize) == 0x20, "device object");
static inline Stack *stack_of(PIRP irp) { return *(Stack **)((u8 *)irp + 0x5C); }
// The header has these two fields of a FILE_OBJECT 4 bytes too far.
typedef long long Position __attribute__((aligned(4)));
static inline Position *position_of(PFILE_OBJECT file) { return (Position *)((u8 *)file + 0x14); }
static inline PFILE_OBJECT related_to(PFILE_OBJECT file) { return *(PFILE_OBJECT *)((u8 *)file + 0x1C); }

enum {
    MAJOR_CREATE, MAJOR_CLOSE, MAJOR_READ, MAJOR_WRITE, MAJOR_QUERY_INFORMATION, MAJOR_SET_INFORMATION, MAJOR_FLUSH,
    MAJOR_QUERY_VOLUME, MAJOR_DIRECTORY, MAJOR_FS_CONTROL, MAJOR_DEVICE_CONTROL, MAJOR_CLEANUP = 13, MAJOR_COUNT,
};

// The worker's side, all of it at passive level.
NTSTATUS serve(PIRP irp);             // files.c: carries out a request and completes it
void files_flush(Volume *v);          // what is written so far, to the disk
void files_let_go(Volume *v);         // closes FatFs's files; the nodes stay for who has them open

bool disk_start(void);                // disk.c: its memory, at the first volume
bool disk_transfer(Volume *v, u8 *buffer, u64 sector, u32 count, bool write);
void disk_forget(const Volume *v);    // what the cache has of it
void disk_gather(Volume *v);          // before a file's data: transfers side by side become one,
bool disk_settle(void);               // which is done at the latest here; false: it failed

// names.c. The Xbox's names are bytes, which its programs show as Latin-1; FatFs is given UTF-8.
char *path_make(const char *base, const char *name, u32 length, NTSTATUS *status);  // NULL: *status
u32 name_show(char *out, const char *name);  // FatFs's for the Xbox, at most FF_LFN_BUF bytes; its length
bool name_matches(const char *pattern, u32 length, const char *name, u32 name_length);
bool path_inside(const char *path, const char *folder);

// What the kernel's header leaves out
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xC0000002)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xC0000003)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xC000000F)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xC0000056)
#define STATUS_DISK_FULL ((NTSTATUS)0xC000007F)
#define STATUS_DIRECTORY_NOT_EMPTY ((NTSTATUS)0xC0000101)
#define STATUS_FILE_CORRUPT_ERROR ((NTSTATUS)0xC0000102)
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xC0000103)
#define STATUS_CANNOT_DELETE ((NTSTATUS)0xC0000121)
#define STATUS_FILE_CLOSED ((NTSTATUS)0xC0000128)
#define STATUS_UNRECOGNIZED_VOLUME ((NTSTATUS)0xC000014F)
#define STATUS_VOLUME_DISMOUNTED ((NTSTATUS)0xC000026E)

static inline void *allocate(u32 bytes)
{
    u8 *memory = ExAllocatePool(bytes);
    for (u32 i = 0; memory && i < bytes; i++) memory[i] = 0;
    return memory;
}
static inline u32 length_of(const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

