#pragma once
/* fsd: other file systems than FATX, on any disk of the console. Which ones is
 * up to the plugins beside it (api.h): fatfsd has FAT32 and exFAT.
 *
 * The kernel mounts a disk's file system when the disk is first used, and
 * FATX is the only one it knows. fsd stands at that place: a disk whose
 * content FATX does not recognize is offered to the file system plugins. If one
 * knows it, the disk gets a volume device of fsd's, and files are opened, read
 * and written there from then on. That works for a partition of the hard disk
 * as for usbdrive's stick; nothing above notices a difference but the names,
 * which may be longer than FATX's 42 characters.
 *
 * All file systems run in one thread, the worker (fsd.c): a request is queued
 * and the caller waits. So a paused title (the overlay's menu) never holds a
 * file system, and they need no locks and little of a title's stack. */
#include "api.h"
#include "../note.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define SECTOR FSD_SECTOR

// A file or folder somebody has open, once for all who do.
typedef struct Node {
    struct Node *next;
    enum { A_FILE, A_FOLDER, THE_VOLUME } kind;
    FSD_PLACE place;       // so that two names of one file are one node
    u32 objects, handles;  // file objects that point here; those whose handle is still open
    SHARE_ACCESS share;
    bool remove;           // goes with the last handle
    bool writable;
    char *path;            // the file system's: "3:\folder\file", UTF-8
    void *file;            // the file system's; NULL: a folder, or it could not be opened again
} Node;

typedef struct Listing Listing;  // files.c

typedef struct Volume {
    FSD_DISK disk;
    u64 all, first;         // sectors of the target; where `disk` begins on it
    const FSD_SYSTEM *system;
    FSD_VOLUME is;
    u32 root_length;
    PDEVICE_OBJECT target;  // the disk; NULL: dismounted
    PDEVICE_OBJECT device;  // ours, on which files are opened. This struct is its extension
    struct Volume *next;
    Node *nodes;
    Listing *listings;
    Node whole;             // the volume opened by its own name
    u64 written;            // when the file system last wrote something, 0: it has had its rest() since
} Volume;
extern Volume *volumes;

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
void files_let_go(Volume *v);         // closes all the file system has open; the nodes stay for who has them open

bool disk_start(void);                // disk.c: its memory, before the first volume
void disk_stop(void);                 // gives it back: no volume
#define DISK_PARTS 16
/* Makes v->disk all of the target (0) or a partition in its table, MBR or GPT (1
 * to DISK_PARTS): a stick has one, a partition of the Xbox's hard disk has not.
 * false: there is no such partition. */
bool disk_part(Volume *v, u32 number);
bool disk_transfer(Volume *v, u8 *buffer, u64 sector, u32 count, bool write);  // past the cache, on the target
bool disk_finish(const Volume *v);    // writes what still waits in the cache; false: v->disk.trouble
void disk_forget(const Volume *v);    // what the cache has of it

// names.c. The Xbox's names are bytes, which its programs show as Latin-1; a file system is given UTF-8.
char *path_make(const char *base, const char *name, u32 length, NTSTATUS *status);  // NULL: *status
u32 name_show(char *out, const char *name);  // for the Xbox, at most FSD_NAME_MOST bytes; its length
bool name_matches(const char *pattern, u32 length, const char *name, u32 name_length);

static inline u32 length_of(const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    return n;
}
