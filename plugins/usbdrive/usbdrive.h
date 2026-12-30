#pragma once
/* usbdrive: a USB stick as a hard disk partition.
 *
 * \Device\Harddisk0\PartitionN is a table of devices in the kernel
 * (CERBIOS_BUILD.disk_partitions). usbdrive puts a device of its own into a
 * free place, so to dashboards and games the stick is one more partition, with
 * the drive letter they give that number (6 is F:). The place is taken for as
 * long as the title runs, stick or not: programs look for drives once, at
 * their start. Without a stick, opening it fails as an empty drive does.
 *
 * The device answers reads and writes of sectors (usbdrive.c), which the
 * thread there does with SCSI commands (scsi.c) over usbpad's bulk transfers.
 * A stick with FATX on it needs no more: the kernel mounts it as it does a
 * partition. FAT32 and exFAT are the fatfsd plugin's. */
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>
#include "../usbpad/api.h"
#include "../note.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

// scsi.c: one drive, one caller at a time (the drive's thread); passive level.
#define SECTOR 512
#define SCSI_MOST 65536  // bytes in one read or write
typedef struct Scsi {
    const USBPAD *usb;
    USBPAD_USB device;
    u8 *buffer;       // SCSI_MOST bytes, contiguous: the data of every command
    u8 *wrappers;     // a page, contiguous: command and status
    u32 tag;
    bool gone;        // it was pulled
    u64 sectors;
    u8 sense, sense_code;  // of the last command that failed (key, additional code)
} Scsi;
bool scsi_start(Scsi *s);                                       // waits until it is ready; false: no use
bool scsi_transfer(Scsi *s, u64 sector, u32 count, bool write);  // s->buffer, count sectors
