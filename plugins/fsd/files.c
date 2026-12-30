// fsd: see fsd.h. The requests a volume gets, carried out with its file system.
// Only the worker is here, one request after the other: static buffers do.
#include "fsd.h"

#define OPEN_TARGET_FOLDER 4  // stack flag: for a rename, the folder of the name is meant
#define RESTART_SCAN 1
#define FILE_IS_SYNCHRONOUS 1  // FILE_OBJECT.Flags
#define FILE_IS_CLEANED_UP 0x10

enum { DISPOSITION_SUPERSEDE, DISPOSITION_OPEN, DISPOSITION_CREATE, DISPOSITION_OPEN_IF, DISPOSITION_OVERWRITE, DISPOSITION_OVERWRITE_IF };
enum { DID_OPEN = 1, DID_CREATE, DID_OVERWRITE, DOES_EXIST, DOES_NOT_EXIST };  // IO_STATUS_BLOCK.Information

#define SETTABLE (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE)

static FSD_INFO info;

// A folder somebody reads: the file object's FsContext2.
struct Listing {
    Listing *next;  // of its volume's
    void *list;     // the file system's; NULL: dismounted
    u32 length;
    char pattern[];  // empty: everything
};

static bool is_root(const Volume *v, const char *path) { return !path[v->root_length]; }

static NTSTATUS look(Volume *v, const char *path)
{
    if (!is_root(v, path)) return v->system->look(v->is.own, path, &info);
    info = (FSD_INFO){ .attributes = FILE_ATTRIBUTE_DIRECTORY };
    return STATUS_SUCCESS;
}

// --- open files and folders -----------------------------------------------------

static void close_file(Volume *v, Node *node)
{
    if (node->file) v->system->close(node->file);
    node->file = NULL;
}

static NTSTATUS open_file(Volume *v, Node *node, u32 how)
{
    NTSTATUS status = v->system->open(v->is.own, node->path, how, &node->file, &node->place);
    if (!NT_SUCCESS(status)) node->file = NULL;
    return status;
}

// Nobody has a handle any more: other openers get a new node.
static void forget(Volume *v, Node *node)
{
    close_file(v, node);
    for (Node **n = &v->nodes; *n; n = &(*n)->next)
        if (*n == node) {
            *n = node->next;
            break;
        }
    if (node->objects) return;
    ExFreePool(node->path);
    ExFreePool(node);
}

/* The node of a file or folder that exists (or is to be made: FSD_NEW). Takes
 * path over. */
static Node *node_of(Volume *v, char *path, bool folder, u32 how, NTSTATUS *status)
{
    Node *node = fsd_allocate(sizeof *node);
    if (!node) {
        ExFreePool(path);
        *status = STATUS_INSUFFICIENT_RESOURCES;
        return NULL;
    }
    node->path = path;
    if (folder) {
        node->kind = A_FOLDER;
        *status = v->system->place(v->is.own, path, &node->place);
    } else {
        node->writable = how & FSD_WRITE;
        *status = open_file(v, node, how);
    }
    Node *same = NULL;
    for (Node *n = v->nodes; NT_SUCCESS(*status) && n && !same; n = n->next)
        if (n->kind == node->kind && n->place.place == node->place.place && n->place.entry == node->place.entry) same = n;
    if (!NT_SUCCESS(*status) || same) {
        forget(v, node);
        return same;
    }
    node->next = v->nodes;
    return v->nodes = node;
}

static NTSTATUS take_share(Node *node, const Stack *s)
{
    if (node->handles) return IoCheckShareAccess(s->create.access, s->create.share, s->file, &node->share, TRUE);
    IoSetShareAccess(s->create.access, s->create.share, s->file, &node->share);
    return STATUS_SUCCESS;
}

static NTSTATUS attach(Node *node, const Stack *s)
{
    s->file->FsContext = node;
    s->file->FsContext2 = NULL;
    node->objects++;
    node->handles++;
    return STATUS_SUCCESS;
}

static NTSTATUS set_attributes(Volume *v, const char *path, u32 attributes)
{
    FSD_INFO to = { .attributes = attributes & SETTABLE ? attributes & SETTABLE : FILE_ATTRIBUTE_NORMAL };
    return v->system->change(v->is.own, path, &to);
}

static NTSTATUS open_volume(Volume *v, const Stack *s, u32 options, u32 disposition, u32 *information)
{
    if (disposition != DISPOSITION_OPEN && disposition != DISPOSITION_OPEN_IF) return STATUS_ACCESS_DENIED;
    if (options & FILE_DIRECTORY_FILE) return STATUS_NOT_A_DIRECTORY;
    if (options & FILE_DELETE_ON_CLOSE) return STATUS_CANNOT_DELETE;
    if (s->flags & OPEN_TARGET_FOLDER) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = take_share(&v->whole, s);
    if (!NT_SUCCESS(status)) return status;
    *information = DID_OPEN;
    return attach(&v->whole, s);
}

static NTSTATUS create(Volume *v, const Stack *s, u32 *information)
{
    const OBJECT_STRING *name = s->create.name;
    u32 options = s->create.options & 0xFFFFFF, disposition = s->create.options >> 24;
    const Node *base = related_to(s->file) ? related_to(s->file)->FsContext : NULL;
    bool slash = name->Length && name->Buffer[name->Length - 1] == '\\', parent = s->flags & OPEN_TARGET_FOLDER;

    if (options & FILE_OPEN_BY_FILE_ID) return STATUS_NOT_IMPLEMENTED;
    if (!base && !name->Length) return open_volume(v, s, options, disposition, information);
    if (base && base->kind != A_FOLDER) return STATUS_INVALID_PARAMETER;
    if (base && base->remove) return STATUS_DELETE_PENDING;
    if (name->Length && (name->Buffer[0] == '\\') == (base != NULL)) return STATUS_OBJECT_NAME_INVALID;
    NTSTATUS status;
    char *path = path_make(base ? base->path : v->is.root, name->Buffer, name->Length, &status);
    if (!path) return status;

    status = look(v, path);
    if (parent) {
        if (is_root(v, path)) status = STATUS_OBJECT_NAME_INVALID;
        if (NT_SUCCESS(status) || status == STATUS_OBJECT_NAME_NOT_FOUND) {
            *information = NT_SUCCESS(status) ? DOES_EXIST : DOES_NOT_EXIST;
            u32 end = length_of(path);
            while (path[--end] != '\\') {}
            path[end] = 0;
            info.attributes = FILE_ATTRIBUTE_DIRECTORY;
            status = STATUS_SUCCESS;
        }
    }
    if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ExFreePool(path);
        return status;
    }

    if (!NT_SUCCESS(status)) {
        status = disposition == DISPOSITION_OPEN || disposition == DISPOSITION_OVERWRITE ? STATUS_OBJECT_NAME_NOT_FOUND
                 : slash && !(options & FILE_DIRECTORY_FILE)                             ? STATUS_OBJECT_NAME_INVALID
                                                                                         : STATUS_SUCCESS;
        bool folder = options & FILE_DIRECTORY_FILE;
        if (NT_SUCCESS(status) && folder) status = v->system->make_folder(v->is.own, path);
        if (!NT_SUCCESS(status)) {
            ExFreePool(path);
            return status;
        }
        Node *node = node_of(v, path, folder, FSD_NEW | FSD_WRITE, &status);
        if (!node) return status;
        if (s->create.attributes & (SETTABLE & ~FILE_ATTRIBUTE_ARCHIVE))
            set_attributes(v, node->path, s->create.attributes | (folder ? 0 : FILE_ATTRIBUTE_ARCHIVE));
        take_share(node, s);
        if (options & FILE_DELETE_ON_CLOSE && !folder) node->remove = true;
        *information = DID_CREATE;
        return attach(node, s);
    }

    bool folder = info.attributes & FILE_ATTRIBUTE_DIRECTORY, locked = info.attributes & FILE_ATTRIBUTE_READONLY;
    bool only_open = disposition == DISPOSITION_OPEN || disposition == DISPOSITION_OPEN_IF;
    status = parent                                                     ? STATUS_SUCCESS
             : disposition == DISPOSITION_CREATE || (folder && !only_open) ? STATUS_OBJECT_NAME_COLLISION
             : folder && options & FILE_NON_DIRECTORY_FILE              ? STATUS_FILE_IS_A_DIRECTORY
             : !folder && (slash || options & FILE_DIRECTORY_FILE)      ? STATUS_NOT_A_DIRECTORY
             : locked && options & FILE_DELETE_ON_CLOSE                 ? STATUS_CANNOT_DELETE
             : locked && !folder && (!only_open || s->create.access & (FILE_WRITE_DATA | FILE_APPEND_DATA)) ? STATUS_ACCESS_DENIED
                                                                        : STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) {
        ExFreePool(path);
        return status;
    }
    Node *node = node_of(v, path, folder, locked ? 0 : FSD_WRITE, &status);
    if (!node) return status;
    status = take_share(node, s);
    if (NT_SUCCESS(status) && !folder && !only_open) {
        status = node->file ? v->system->resize(node->file, 0) : STATUS_FILE_CORRUPT_ERROR;
        if (NT_SUCCESS(status)) status = set_attributes(v, node->path, s->create.attributes | FILE_ATTRIBUTE_ARCHIVE);
        if (!NT_SUCCESS(status)) IoRemoveShareAccess(s->file, &node->share);
    }
    if (!NT_SUCCESS(status)) {
        if (!node->handles) forget(v, node);
        return status;
    }
    if (options & FILE_DELETE_ON_CLOSE && !folder) node->remove = true;
    if (!parent) *information = only_open ? DID_OPEN : DID_OVERWRITE;
    return attach(node, s);
}

static NTSTATUS cleanup(Volume *v, const Stack *s)
{
    Node *node = s->file->FsContext;
    IoRemoveShareAccess(s->file, &node->share);
    s->file->Flags |= FILE_IS_CLEANED_UP;
    if (--node->handles || node->kind == THE_VOLUME) return STATUS_SUCCESS;
    bool remove = node->remove && v->target;
    if (v->target) close_file(v, node);
    if (remove) {
        NTSTATUS status = v->system->remove(v->is.own, node->path);
        if (!NT_SUCCESS(status)) note("a file was not deleted (%x)", (ULONG)status);
    }
    forget(v, node);
    return STATUS_SUCCESS;
}

static NTSTATUS close(Volume *v, const Stack *s)
{
    Node *node = s->file->FsContext;
    Listing *listing = s->file->FsContext2;
    if (listing) {
        for (Listing **l = &v->listings; *l; l = &(*l)->next)
            if (*l == listing) {
                *l = listing->next;
                break;
            }
        if (listing->list) v->system->list_close(listing->list);
        ExFreePool(listing);
    }
    s->file->FsContext = s->file->FsContext2 = NULL;
    if (--node->objects || node->kind == THE_VOLUME) return STATUS_SUCCESS;
    ExFreePool(node->path);
    ExFreePool(node);
    return STATUS_SUCCESS;
}

// --- reading and writing --------------------------------------------------------

// The volume opened by its name: sectors, past the file system (programs that format).
static NTSTATUS transfer_raw(Volume *v, u8 *buffer, u32 length, u64 offset, bool write, u32 *done)
{
    if ((length | (u32)offset) & (SECTOR - 1)) return STATUS_INVALID_PARAMETER;
    u64 sector = offset / SECTOR;
    if (sector >= v->all) return STATUS_END_OF_FILE;
    u32 count = length / SECTOR;
    if (count > v->all - sector) count = (u32)(v->all - sector);
    if (write) disk_forget(v);
    if (!disk_transfer(v, buffer, sector, count, write)) return v->disk.trouble;
    *done = count * SECTOR;
    return STATUS_SUCCESS;
}

static NTSTATUS transfer(Volume *v, PIRP irp, const Stack *s, u32 *done)
{
    Node *node = s->file->FsContext;
    bool write = s->major == MAJOR_WRITE;
    u32 length = s->transfer.length;
    u64 offset = (u64)s->transfer.offset[1] << 32 | s->transfer.offset[0];
    u8 *buffer = (u8 *)irp->UserBuffer + s->transfer.buffer_offset;
    if (node->kind == A_FOLDER) return STATUS_INVALID_DEVICE_REQUEST;
    if (!length) return STATUS_SUCCESS;
    if (node->kind == THE_VOLUME) return transfer_raw(v, buffer, length, offset, write, done);
    if (!node->file) return STATUS_FILE_CORRUPT_ERROR;

    u64 size = v->system->size(node->file);
    unsigned long moved = length;
    NTSTATUS status;
    if (!write) {
        if (offset >= size) return STATUS_END_OF_FILE;
        status = v->system->read(node->file, offset, buffer, length, &moved);
    } else {
        if (!node->writable) return STATUS_ACCESS_DENIED;
        if (offset == ~0ull) offset = size;  // "to the end"
        status = v->system->write(node->file, offset, buffer, length);
    }
    if (!NT_SUCCESS(status)) return status;
    *done = moved;
    if (s->file->Flags & FILE_IS_SYNCHRONOUS) *position_of(s->file) = (long long)(offset + moved);
    return STATUS_SUCCESS;
}

static NTSTATUS flush(Volume *v, const Stack *s)
{
    Node *node = s->file->FsContext;
    if (node->file) {
        NTSTATUS status = v->system->sync(node->file);
        if (!NT_SUCCESS(status)) return status;
    }
    return IoSynchronousFsdRequest(MAJOR_FLUSH, v->target, NULL, 0, NULL);
}

static NTSTATUS control(Volume *v, PIRP irp, const Stack *s, u32 *returned)
{
    ULONG n = 0;
    NTSTATUS status = IoSynchronousDeviceIoControlRequest(s->control_code.code, v->target, s->control_code.in, s->control_code.in_length,
                                                          irp->UserBuffer, s->control_code.out_length, &n, FALSE);
    *returned = n;
    return status;
}

// --- what is known about files --------------------------------------------------

static u32 attributes_shown(void)
{
    u32 a = info.attributes & (SETTABLE | FILE_ATTRIBUTE_DIRECTORY);
    return a ? a : FILE_ATTRIBUTE_NORMAL;
}

static NTSTATUS query(Volume *v, const Stack *s, void *out, u32 *length)
{
    Node *node = s->file->FsContext;
    if (s->information.class == FilePositionInformation) {
        *(Position *)out = *position_of(s->file);
        *length = sizeof(FILE_POSITION_INFORMATION);
        return STATUS_SUCCESS;
    }
    if (node->kind == THE_VOLUME) return STATUS_INVALID_PARAMETER;
    if (s->information.class == FileInternalInformation) {
        *(u64 *)out = (u64)(u32)v << 32 | (u32)node;  // a number no other open file has
        *length = sizeof(u64);
        return STATUS_SUCCESS;
    }
    if (s->information.class != FileNetworkOpenInformation) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = look(v, node->path);
    if (!NT_SUCCESS(status)) return status;
    FILE_NETWORK_OPEN_INFORMATION *all = out;
    *all = (FILE_NETWORK_OPEN_INFORMATION){ 0 };
    all->CreationTime = info.created;
    all->LastWriteTime = all->LastAccessTime = all->ChangeTime = info.written;
    if (node->kind == A_FILE) all->EndOfFile.QuadPart = all->AllocationSize.QuadPart = (LONGLONG)(node->file ? v->system->size(node->file) : info.size);
    all->FileAttributes = attributes_shown();
    *length = 0x38;
    return STATUS_SUCCESS;
}

static NTSTATUS set_basic(Volume *v, Node *node, const FILE_BASIC_INFORMATION *from)
{
    if (is_root(v, node->path)) return STATUS_INVALID_PARAMETER;
    // What was written so far gets its time now, not at the end, over the one set here
    if (node->file) v->system->sync(node->file);
    FSD_INFO to = { .created = from->CreationTime, .written = from->LastWriteTime };
    if (from->FileAttributes) to.attributes = from->FileAttributes & SETTABLE ? from->FileAttributes & SETTABLE : FILE_ATTRIBUTE_NORMAL;
    return v->system->change(v->is.own, node->path, &to);
}

static NTSTATUS set_size(Volume *v, Node *node, u64 size)
{
    if (!node->writable) return STATUS_ACCESS_DENIED;
    return size == v->system->size(node->file) ? STATUS_SUCCESS : v->system->resize(node->file, size);
}

static NTSTATUS set_remove(Volume *v, const Stack *s, bool remove)
{
    Node *node = s->file->FsContext;
    if (remove) {
        if (is_root(v, node->path)) return STATUS_CANNOT_DELETE;
        NTSTATUS status = look(v, node->path);
        if (!NT_SUCCESS(status)) return status;
        if (info.attributes & FILE_ATTRIBUTE_READONLY) return STATUS_CANNOT_DELETE;
        if (node->kind == A_FOLDER) {
            void *list;
            status = v->system->list_open(v->is.own, node->path, &list);
            if (!NT_SUCCESS(status)) return status;
            status = v->system->list_next(list, &info);
            v->system->list_close(list);
            if (status != STATUS_NO_MORE_FILES) return NT_SUCCESS(status) ? STATUS_DIRECTORY_NOT_EMPTY : status;
        }
    }
    node->remove = remove;
    s->file->DeletePending = remove;
    return STATUS_SUCCESS;
}

// Whether something is in a folder, however deep and under whichever of its names (a short one).
static bool is_inside(Volume *v, char *path, const Node *folder)
{
    bool inside = false;
    for (char *c = path + v->root_length + 1; !inside && *c; c++) {
        FSD_PLACE place;
        if (*c != '\\') continue;
        *c = 0;
        inside = NT_SUCCESS(v->system->place(v->is.own, path, &place)) && place.place == folder->place.place && place.entry == folder->place.entry;
        *c = '\\';
    }
    return inside;
}

static NTSTATUS rename(Volume *v, const Stack *s, const FILE_RENAME_INFORMATION *to)
{
    Node *node = s->file->FsContext;
    if (is_root(v, node->path)) return STATUS_ACCESS_DENIED;
    const char *name = to->FileName.Buffer;
    u32 length = to->FileName.Length, last;
    if (length && name[length - 1] == '\\') length--;
    if (!length) return STATUS_INVALID_PARAMETER;
    for (last = length; last && name[last - 1] != '\\';) last--;
    // The kernel has opened the folder the name leads to; without one the file stays in its own.
    u32 end = length_of(node->path);
    while (node->path[--end] != '\\') {}
    node->path[end] = 0;
    NTSTATUS status;
    char *path = path_make(s->information.folder ? ((Node *)s->information.folder->FsContext)->path : node->path, name + last, length - last, &status);
    node->path[end] = '\\';
    if (!path) return status;
    if (node->kind == A_FOLDER) {
        bool busy = is_inside(v, path, node);  // into itself
        for (const Node *n = v->nodes; n; n = n->next) busy |= !is_root(v, n->path) && is_inside(v, n->path, node);
        if (busy) {
            ExFreePool(path);
            return STATUS_ACCESS_DENIED;
        }
    }

    close_file(v, node);  // a file system may keep the place of the old name
    status = v->system->rename(v->is.own, node->path, path);
    if (status == STATUS_OBJECT_NAME_COLLISION && to->ReplaceIfExists && NT_SUCCESS(look(v, path)) &&
        !(info.attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))) {
        // A file somebody has open stays
        Node *there = NULL;
        char *copy = path_make(path, "", 0, &status);
        if (copy) there = node_of(v, copy, false, 0, &status);
        if (there && there->handles) status = STATUS_ACCESS_DENIED;
        else if (there) {
            forget(v, there);
            status = v->system->remove(v->is.own, path);
            if (NT_SUCCESS(status)) status = v->system->rename(v->is.own, node->path, path);
        }
    }
    if (NT_SUCCESS(status)) {
        ExFreePool(node->path);
        node->path = path;
    } else {
        ExFreePool(path);
    }
    if (node->kind == A_FILE) open_file(v, node, node->writable ? FSD_WRITE : 0);
    return status;
}

static NTSTATUS set(Volume *v, const Stack *s, const void *in)
{
    Node *node = s->file->FsContext;
    u32 class = s->information.class;
    if (class == FilePositionInformation) {
        *position_of(s->file) = *(const Position *)in;
        return STATUS_SUCCESS;
    }
    if (node->kind == THE_VOLUME) return STATUS_INVALID_PARAMETER;
    if (class == FileBasicInformation) return set_basic(v, node, in);
    if (class == FileRenameInformation) return rename(v, s, in);
    if (class == FileDispositionInformation) return set_remove(v, s, ((const FILE_DISPOSITION_INFORMATION *)in)->DeleteFile);
    if (!node->file) return STATUS_INVALID_PARAMETER;
    if (class == FileEndOfFileInformation) return set_size(v, node, (u64)((const LARGE_INTEGER *)in)->QuadPart);
    return class == FileAllocationInformation ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;  // room is found as it is needed
}

// --- folders --------------------------------------------------------------------

static NTSTATUS list(Volume *v, const Stack *s, void *out, u32 *length)
{
    static char name[FSD_NAME_MOST + 1];
    Node *node = s->file->FsContext;
    Listing *l = s->file->FsContext2;
    bool first = !l;
    u32 header = s->listing.class == FileDirectoryInformation ? __builtin_offsetof(FILE_DIRECTORY_INFORMATION, FileName)
                 : s->listing.class == FileNamesInformation   ? __builtin_offsetof(FILE_NAMES_INFORMATION, FileName) : 0;
    if (node->kind != A_FOLDER) return STATUS_INVALID_PARAMETER;
    if (!header) return STATUS_INVALID_INFO_CLASS;
    if (s->listing.length < header) return STATUS_INFO_LENGTH_MISMATCH;
    if (node->remove) return STATUS_DELETE_PENDING;
    NTSTATUS status = STATUS_SUCCESS;
    if (first) {
        const OBJECT_STRING *pattern = s->listing.pattern;
        u32 n = pattern ? pattern->Length : 0;
        l = fsd_allocate(sizeof *l + n);
        if (!l) return STATUS_INSUFFICIENT_RESOURCES;
        l->length = n;
        for (u32 i = 0; i < n; i++) l->pattern[i] = pattern->Buffer[i];
        status = v->system->list_open(v->is.own, node->path, &l->list);
        if (!NT_SUCCESS(status)) {
            ExFreePool(l);
            return status;
        }
        l->next = v->listings;
        s->file->FsContext2 = v->listings = l;
    } else if (s->flags & RESTART_SCAN) {
        status = v->system->list_restart(l->list);
    }
    u32 n;
    do {
        if (NT_SUCCESS(status)) status = v->system->list_next(l->list, &info);
        if (status == STATUS_NO_MORE_FILES && first) return STATUS_NO_SUCH_FILE;
        if (!NT_SUCCESS(status)) return status;
        n = name_show(name, info.name);
    } while (l->length && !name_matches(l->pattern, l->length, name, n));

    char *to = (char *)out + header;
    if (s->listing.class == FileDirectoryInformation) {
        FILE_DIRECTORY_INFORMATION *all = out;
        *all = (FILE_DIRECTORY_INFORMATION){ .FileNameLength = n, .FileAttributes = attributes_shown() };
        all->CreationTime = info.created;
        all->LastWriteTime = all->LastAccessTime = all->ChangeTime = info.written;
        if (!(info.attributes & FILE_ATTRIBUTE_DIRECTORY)) all->EndOfFile.QuadPart = all->AllocationSize.QuadPart = (LONGLONG)info.size;
    } else {
        *(FILE_NAMES_INFORMATION *)out = (FILE_NAMES_INFORMATION){ .FileNameLength = n };
    }
    u32 fits = s->listing.length - header < n ? s->listing.length - header : n;
    for (u32 i = 0; i < fits; i++) to[i] = name[i];
    *length = header + fits;
    return fits < n ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

// --- the volume -----------------------------------------------------------------

static NTSTATUS query_volume(Volume *v, const Stack *s, void *out, u32 *length)
{
    if (s->information.class == FileFsSizeInformation) {
        u64 left;
        NTSTATUS status = v->system->space(v->is.own, &left);
        if (!NT_SUCCESS(status)) return status;
        FILE_FS_SIZE_INFORMATION *size = out;
        size->TotalAllocationUnits.QuadPart = (LONGLONG)v->is.clusters;
        size->AvailableAllocationUnits.QuadPart = (LONGLONG)left;
        size->SectorsPerAllocationUnit = v->is.cluster_sectors;
        size->BytesPerSector = SECTOR;
        *length = sizeof *size;
    } else if (s->information.class == FileFsVolumeInformation) {
        FILE_FS_VOLUME_INFORMATION *volume = out;
        volume->VolumeCreationTime.QuadPart = 0;
        volume->VolumeSerialNumber = v->is.serial;
        volume->VolumeLabelLength = 0;
        volume->SupportsObjects = FALSE;
        *length = 0x11;
    } else if (s->information.class == FileFsDeviceInformation) {
        *(FILE_FS_DEVICE_INFORMATION *)out = (FILE_FS_DEVICE_INFORMATION){ .DeviceType = v->target->DeviceType };
        *length = sizeof(FILE_FS_DEVICE_INFORMATION);
    } else if (s->information.class == FileFsAttributeInformation) {
        const char *name = v->is.kind;
        u32 header = __builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName), n = length_of(name);
        FILE_FS_ATTRIBUTE_INFORMATION *all = out;
        if (s->information.length < header) return STATUS_INFO_LENGTH_MISMATCH;
        all->FileSystemAttributes = 0;
        all->MaximumComponentNameLength = 255;
        all->FileSystemNameLength = n;
        u32 fits = s->information.length - header < n ? s->information.length - header : n;
        for (u32 i = 0; i < fits; i++) all->FileSystemName[i] = name[i];
        *length = header + fits;
        if (fits < n) return STATUS_BUFFER_OVERFLOW;
    } else {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

void files_flush(Volume *v)
{
    for (Node *n = v->nodes; n; n = n->next)
        if (n->file) v->system->sync(n->file);
    disk_finish(v);
}

void files_let_go(Volume *v)
{
    for (Node *n = v->nodes; n; n = n->next) close_file(v, n);
    for (Listing *l = v->listings; l; l = l->next) {
        v->system->list_close(l->list);
        l->list = NULL;
    }
}

NTSTATUS serve(PIRP irp)
{
    const Stack *s = stack_of(irp);
    Volume *v = s->device->DeviceExtension;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    u32 information = 0;
    if (s->major == MAJOR_CLEANUP) status = cleanup(v, s);
    else if (s->major == MAJOR_CLOSE) status = close(v, s);
    else if (!v->target) status = STATUS_VOLUME_DISMOUNTED;
    else if (s->major == MAJOR_CREATE) status = create(v, s, &information);
    else if (s->major == MAJOR_DEVICE_CONTROL) status = control(v, irp, s, &information);
    else if (!s->file || s->file->Flags & FILE_IS_CLEANED_UP) status = STATUS_FILE_CLOSED;
    else if (s->major == MAJOR_READ || s->major == MAJOR_WRITE) status = transfer(v, irp, s, &information);
    else if (s->major == MAJOR_QUERY_INFORMATION) status = query(v, s, irp->UserBuffer, &information);
    else if (s->major == MAJOR_SET_INFORMATION) status = set(v, s, irp->UserBuffer);
    else if (s->major == MAJOR_FLUSH) status = flush(v, s);
    else if (s->major == MAJOR_QUERY_VOLUME) status = query_volume(v, s, irp->UserBuffer, &information);
    else if (s->major == MAJOR_DIRECTORY) status = list(v, s, irp->UserBuffer, &information);
    if (v->target && !disk_finish(v) && NT_SUCCESS(status)) status = v->disk.trouble;
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = information;
    IofCompleteRequest(irp, 1);  // last: it may close a file, which comes back here
    return status;
}
