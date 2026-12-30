#pragma once
/* ntfsd: NTFS for fsd (fsd/api.h), with ntfs-3g's library (ntfs.lib), for reading
 * and writing. A volume Windows has not closed properly (hibernated, "fast
 * startup", pulled out while it was written) is only read: writing would
 * destroy what is in Windows' journal. */
#include "../fsd/api.h"
#include "../note.h"

typedef unsigned char Byte;  // the library has u8 to u64

struct ntfs_device *disk_device(FSD_DISK *disk);  // disk.c: the disk as the library wants it; NULL: no memory
