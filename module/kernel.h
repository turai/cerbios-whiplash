#pragma once

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef long s32;
typedef long long s64;
typedef long NTSTATUS;
typedef void *HANDLE;

#define NTAPI __attribute__((stdcall))
#define KERNEL_BASE 0x80010000u

static inline void *kexport(u32 ordinal)
{
    u8 *kernel = (u8 *)KERNEL_BASE;
    u32 *exports = (u32 *)(kernel + *(u32 *)(kernel + *(u32 *)(kernel + 0x3C) + 0x78));
    u32 index = ordinal - exports[4];
    if (index >= exports[5]) return 0;
    u32 rva = ((u32 *)(kernel + exports[7]))[index];
    return rva ? kernel + rva : 0;
}

#define KERNEL_FUNCTION(ordinal, result, name, parameters)  \
    typedef result(NTAPI *name##_t) parameters;              \
    static inline name##_t name##_fn(void) { return (name##_t)kexport(ordinal); }

typedef struct { u16 Length, MaximumLength; char *Buffer; } ANSI_STRING;
typedef struct { HANDLE RootDirectory; ANSI_STRING *ObjectName; u32 Attributes; } OBJECT_ATTRIBUTES;
typedef struct { NTSTATUS Status; u32 Information; } IO_STATUS_BLOCK;

#define OBJ_CASE_INSENSITIVE 0x40
#define SYNCHRONIZE 0x00100000
#define GENERIC_READ 0x80000000
#define GENERIC_WRITE 0x40000000
#define DELETE 0x00010000
#define FILE_LIST_DIRECTORY 1
#define FILE_APPEND_DATA 4
#define FILE_READ_ATTRIBUTES 0x80
#define FILE_SHARE_READ 1
#define FILE_SHARE_ALL 3  // read and write
#define FILE_DIRECTORY_FILE 0x01
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define FILE_NON_DIRECTORY_FILE 0x40
#define FILE_DELETE_ON_CLOSE 0x1000
#define FILE_OPEN 1
#define FILE_OPEN_IF 3
#define FILE_OVERWRITE_IF 5
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define PAGE_READWRITE 0x04

typedef u32 (*DbgPrint_t)(const char *format, ...);
static inline DbgPrint_t DbgPrint_fn(void) { return (DbgPrint_t)kexport(8); }

KERNEL_FUNCTION(14,  void *,   ExAllocatePool, (u32 size))
KERNEL_FUNCTION(17,  void,     ExFreePool, (void *memory))
KERNEL_FUNCTION(45,  NTSTATUS, HalReadSMBusValue, (u8 address, u8 command, u8 word, u32 *value))
KERNEL_FUNCTION(50,  NTSTATUS, HalWriteSMBusValue, (u8 address, u8 command, u8 word, u32 value))
KERNEL_FUNCTION(99,  NTSTATUS, KeDelayExecutionThread, (u8 mode, u8 alertable, s64 *interval))
KERNEL_FUNCTION(103, u8,       KeGetCurrentIrql, (void))
KERNEL_FUNCTION(104, void *,   KeGetCurrentThread, (void))
KERNEL_FUNCTION(148, s32,      KeSetPriorityThread, (void *thread, s32 priority))
KERNEL_FUNCTION(151, void,     KeStallExecutionProcessor, (u32 microseconds))
KERNEL_FUNCTION(174, u8,       MmIsAddressValid, (const void *address))
KERNEL_FUNCTION(165, void *,   MmAllocateContiguousMemory, (u32 size))
KERNEL_FUNCTION(166, void *,   MmAllocateContiguousMemoryEx, (u32 size, u32 lowest, u32 highest, u32 alignment, u32 protect))
KERNEL_FUNCTION(171, void,     MmFreeContiguousMemory, (void *memory))
KERNEL_FUNCTION(167, void *,   MmAllocateSystemMemory, (u32 size, u32 protect))
KERNEL_FUNCTION(172, u32,      MmFreeSystemMemory, (void *memory, u32 size))
KERNEL_FUNCTION(181, NTSTATUS, MmQueryStatistics, (u32 *statistics))
KERNEL_FUNCTION(187, NTSTATUS, NtClose, (HANDLE handle))
KERNEL_FUNCTION(198, NTSTATUS, NtFlushBuffersFile, (HANDLE handle, IO_STATUS_BLOCK *io))
KERNEL_FUNCTION(190, NTSTATUS, NtCreateFile, (HANDLE *handle, u32 access, OBJECT_ATTRIBUTES *attributes, IO_STATUS_BLOCK *io,
                                              s64 *allocation, u32 file_attributes, u32 share, u32 disposition, u32 options))
KERNEL_FUNCTION(202, NTSTATUS, NtOpenFile, (HANDLE *handle, u32 access, OBJECT_ATTRIBUTES *attributes, IO_STATUS_BLOCK *io,
                                            u32 share, u32 options))
KERNEL_FUNCTION(207, NTSTATUS, NtQueryDirectoryFile, (HANDLE handle, HANDLE event, void *apc, void *apc_context, IO_STATUS_BLOCK *io,
                                                      void *info, u32 length, u32 info_class, ANSI_STRING *mask, u8 restart))
KERNEL_FUNCTION(211, NTSTATUS, NtQueryInformationFile, (HANDLE handle, IO_STATUS_BLOCK *io, void *info, u32 length, u32 info_class))
KERNEL_FUNCTION(226, NTSTATUS, NtSetInformationFile, (HANDLE handle, IO_STATUS_BLOCK *io, const void *info, u32 length, u32 info_class))
KERNEL_FUNCTION(236, NTSTATUS, NtWriteFile, (HANDLE handle, HANDLE event, void *apc, void *apc_context, IO_STATUS_BLOCK *io,
                                             const void *buffer, u32 length, s64 *offset))
KERNEL_FUNCTION(219, NTSTATUS, NtReadFile, (HANDLE handle, HANDLE event, void *apc, void *apc_context, IO_STATUS_BLOCK *io,
                                            void *buffer, u32 length, s64 *offset))
KERNEL_FUNCTION(255, NTSTATUS, PsCreateSystemThreadEx, (HANDLE *handle, u32 extension, u32 stack, u32 tls, HANDLE *thread_id,
                                                        void(NTAPI *start)(void *), void *context, u8 suspended, u8 debugger,
                                                        void *system_routine))
KERNEL_FUNCTION(258, void,     PsTerminateSystemThread, (NTSTATUS status))

typedef u8 __attribute__((fastcall)) (*KfRaiseIrql_t)(u8 irql);
static inline KfRaiseIrql_t KfRaiseIrql_fn(void) { return (KfRaiseIrql_t)kexport(160); }
