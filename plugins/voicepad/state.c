/* state.c: E:\Cerbios\voicepad.state, what lasts from one title to the next
 * (Cerbios loads the plugins again for each): each player's mute, one
 * character a player ('1' muted, '0' not), players 1-4 by front port. */
#include "voicepad.h"

#define STATE_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\voicepad.state"
#define FILE_OPEN_ 1
#define FILE_OVERWRITE_IF_ 5

static bool open_state(HANDLE *file, ACCESS_MASK access, ULONG disposition)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitAnsiString(&name, STATE_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(file, access | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                   disposition, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE));
}

void state_load(bool muted[4])
{
    HANDLE file;
    IO_STATUS_BLOCK io;
    char text[4] = { 0 };
    if (!open_state(&file, FILE_READ_DATA, FILE_OPEN_)) return;  // none yet: nobody muted
    LARGE_INTEGER at = { .QuadPart = 0 };
    NTSTATUS status = NtReadFile(file, NULL, NULL, NULL, &io, text, sizeof text, &at);
    NtClose(file);
    if (!NT_SUCCESS(status)) return;
    for (u32 i = 0; i < 4 && i < io.Information; i++) muted[i] = text[i] == '1';
}

void state_save(const bool muted[4])
{
    HANDLE file;
    IO_STATUS_BLOCK io;
    char text[4];
    for (u32 i = 0; i < 4; i++) text[i] = muted[i] ? '1' : '0';
    if (!open_state(&file, FILE_WRITE_DATA, FILE_OVERWRITE_IF_)) return;
    LARGE_INTEGER at = { .QuadPart = 0 };
    NtWriteFile(file, NULL, NULL, NULL, &io, text, sizeof text, &at);
    NtClose(file);
}
