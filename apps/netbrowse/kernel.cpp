#include <xboxkrnl/xboxkrnl.h>
#include <stdio.h>
#include <string.h>
#include "kernel.h"
#include "../../module/cerbios.h"

static constexpr ULONG IOCTL_NETISO_LIST = 0x4E490001;

static HANDLE open_device(const char* path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE handle;

    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);

    NTSTATUS status = NtOpenFile(&handle, GENERIC_READ | SYNCHRONIZE, &attributes, &io,
                                 FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT);
    return NT_SUCCESS(status) ? handle : nullptr;
}

static bool ioctl(HANDLE device, ULONG code, void* in, ULONG in_size, void* out, ULONG out_size, ULONG* returned = nullptr)
{
    IO_STATUS_BLOCK io{};
    NTSTATUS status = NtDeviceIoControlFile(device, nullptr, nullptr, nullptr, &io, code, in, in_size, out, out_size);
    if (returned) *returned = (ULONG)io.Information;
    return NT_SUCCESS(status);
}

int netiso_list(char* out, unsigned cap)
{
    HANDLE device = open_device("\\Device\\NetIso0");
    if (!device) return -1;

    ULONG size = 0;
    bool ok = ioctl(device, IOCTL_NETISO_LIST, nullptr, 0, out, cap, &size);
    NtClose(device);
    if (!ok) return -1;

    int count = 0;
    for (ULONG i = 0; i < size && out[i]; i += strlen(out + i) + 1) count++;
    return count;
}

bool netiso_mount(const char* name)
{
    static char part[300];
    static char cdrom[] = "\\Device\\CdRom0";
    snprintf(part, sizeof part, "\\Device\\NetIso0\\%s", name);

    CERBIOS_VDISK_MOUNT mount{};
    mount.parts = 1;
    mount.media = CERBIOS_MEDIA_DVD;
    mount.part[0] = { (unsigned short)strlen(part), (unsigned short)(strlen(part) + 1), part };
    mount.link = { (unsigned short)(sizeof cdrom - 1), (unsigned short)sizeof cdrom, cdrom };

    HANDLE vdisk = open_device(CERBIOS_VDISK_DEVICE);
    if (!vdisk) return false;
    ioctl(vdisk, CERBIOS_IOCTL_VDISK_UNMOUNT, nullptr, 0, nullptr, 0);
    bool ok = ioctl(vdisk, CERBIOS_IOCTL_VDISK_MOUNT, &mount, sizeof mount, nullptr, 0);
    NtClose(vdisk);
    return ok;
}

bool netiso_unmount()
{
    HANDLE vdisk = open_device(CERBIOS_VDISK_DEVICE);
    if (!vdisk) return false;
    bool ok = ioctl(vdisk, CERBIOS_IOCTL_VDISK_UNMOUNT, nullptr, 0, nullptr, 0);
    NtClose(vdisk);
    return ok;
}

void quick_reboot()
{
    HalReturnToFirmware(HalQuickRebootRoutine);
}
