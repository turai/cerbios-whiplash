// files.c: file access.
#include "overlay.h"

HANDLE file_open(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, FILE_SHARE_READ,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return NULL;
    return file;
}

bool file_read(HANDLE file, u32 offset, void *buffer, u32 length)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at = { .QuadPart = offset };
    return NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, buffer, length, &at)) && io.Information == length;
}

// For writing: made anew (an old one is replaced), NULL on failure.
HANDLE file_create(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_WRITE | DELETE | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                                 0, 5 /* FILE_OVERWRITE_IF */, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return NULL;
    return file;
}

// One that is there, to read and change; NULL on failure.
HANDLE file_update(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&file, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attributes, &io, 0,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return NULL;
    return file;
}

bool file_write(HANDLE file, u32 offset, const void *buffer, u32 length)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at = { .QuadPart = offset };
    return NT_SUCCESS(NtWriteFile(file, NULL, NULL, NULL, &io, (PVOID)buffer, length, &at)) && io.Information == length;
}

// A file_create()d file goes away when closed (a half-written one).
void file_discard(HANDLE file)
{
    FILE_DISPOSITION_INFORMATION gone = { TRUE };
    IO_STATUS_BLOCK io;
    NtSetInformationFile(file, &io, &gone, sizeof gone, FileDispositionInformation);
}

void dir_make(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE dir;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(NtCreateFile(&dir, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                3 /* FILE_OPEN_IF */, FILE_SYNCHRONOUS_IO_NONALERT | 1 /* FILE_DIRECTORY_FILE */)))
        NtClose(dir);
}

HANDLE dir_open(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE dir;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&dir, 1 /* FILE_LIST_DIRECTORY */ | SYNCHRONIZE, &attributes, &io,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT | 1 /* FILE_DIRECTORY_FILE */)))
        return NULL;
    return dir;
}

bool file_exists(const char *path)
{
    HANDLE file = file_open(path);
    if (file) NtClose(file);
    return file != NULL;
}

void file_close(HANDLE file)
{
    if (file) NtClose(file);
}

static PDEVICE_OBJECT device_of(const char *name, u32 length)  // referenced; NULL: there is none
{
    ANSI_STRING text = { .Length = (USHORT)length, .MaximumLength = (USHORT)length, .Buffer = (char *)name };
    PDEVICE_OBJECT device;
    return NT_SUCCESS(ObReferenceObjectByName(&text, OBJ_CASE_INSENSITIVE, IoDeviceObjectType, NULL, (PVOID *)&device)) ? device : NULL;
}

static PDEVICE_OBJECT partition_of(const char *path)  // "\\Device\\Harddisk0\\Partition6\\...": its partition's
{
    u32 n = 0;
    for (u32 parts = 0; path[n]; n++)
        if (path[n] == '\\' && ++parts == 4) break;
    return device_of(path, n);
}

/* How far the partition of a path is ("\\Device\\Harddisk0\\Partition6\\..."). It is
 * mounted at its first use after the title started: the kernel reads its whole file
 * allocation table, long on a large disk. A thread that opens it meanwhile waits. */
Mount partition_state(const char *path)
{
    PDEVICE_OBJECT device = partition_of(path);
    if (!device) return NO_PARTITION;
    Mount state = device->MountedOrSelfDevice ? MOUNTED : device->DeviceLock.Header.SignalState ? NOT_MOUNTED : MOUNTING;
    ObfDereferenceObject(device);
    return state;
}

// Whether the partition of a path is usbdrive's: all its devices have one driver.
bool partition_on_usb(const char *path)
{
    static const char first[] = "\\Device\\UsbDrive";
    PDEVICE_OBJECT device = partition_of(path), usb = device_of(first, sizeof first - 1);
    bool same = device && usb && device->DriverObject == usb->DriverObject;
    if (device) ObfDereferenceObject(device);
    if (usb) ObfDereferenceObject(usb);
    return same;
}

// Whether some thread mounts a partition of the first disk: only one can at a time,
// so that opening the disk itself, if it was not yet, waits too.
bool disk_mounting(void)
{
    char path[] = "\\Device\\Harddisk0\\Partition00";
    for (u32 i = 0; i < 15; i++) {
        path[27] = (char)(i > 9 ? '1' : '0' + i), path[28] = (char)(i > 9 ? '0' + i - 10 : 0);
        if (partition_state(path) == MOUNTING) return true;
    }
    return false;
}
