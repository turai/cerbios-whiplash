#pragma once
/* usbdrive: a USB drive's partitions as hard disk partitions.
 *
 * \Device\Harddisk0\PartitionN is a table of devices in the kernel
 * (CERBIOS_BUILD.disk_partitions). usbdrive puts devices of its own into the
 * free places, so to dashboards and games each partition of the drive is one
 * more of the hard disk's, with the drive letter they give that number (6 is
 * F:). The letters are there while the drive is, and all free ones at the
 * title's start until the bus has been looked at (LOOKING): a title that
 * starts from the drive is opened that early, and its request waits.
 *
 * The devices answer reads and writes of sectors (usbdrive.c), which the
 * thread there does with SCSI commands (scsi.c) over usbpad's bulk transfers.
 * FATX needs no more: the kernel mounts it as it does a partition. Other file
 * systems are the fsd plugin's. One drive at a time. */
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
    bool apart;       // it refuses a command whose data is asked for along with it
    u64 sectors;
    u8 sense, sense_code;  // of the last command that failed (key, additional code)
} Scsi;
bool scsi_start(Scsi *s);                                       // waits until it is ready; false: no use
bool scsi_transfer(Scsi *s, u64 sector, u32 count, bool write);  // s->buffer, count sectors
