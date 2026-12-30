#pragma once
/* fatfsd: FAT32 and exFAT (also FAT12 and FAT16) for fsd (fsd/api.h), with
 * FatFs (fatfs.lib). Off in plugins.ini: FATFSD_FAT = False, FATFSD_EXFAT = False. */
#include "../fsd/api.h"
#include "ff.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

#define SECTOR FSD_SECTOR

typedef struct Volume {
    FATFS fs;  // first: a FATFS * is a Volume *
    FSD_DISK *disk;
    char root[3];  // "3:"
} Volume;
extern Volume *volumes[FF_VOLUMES];  // by FatFs's drive number

// disk.c
void disk_gather(Volume *v);  // before a file's data: transfers side by side become one,
bool disk_settle(void);       // which is done at the latest here; false: it failed
