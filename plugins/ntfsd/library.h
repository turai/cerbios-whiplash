#pragma once
/* ntfs-3g's headers beside the kernel's (ntfsd.h, included before): both name
 * the parts of a Windows permission. From here on those names are the library's. */
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#undef TRUE
#undef FALSE
#undef STATUS_NOT_FOUND
#undef DELETE
#undef READ_CONTROL
#undef SYNCHRONIZE
#undef WRITE_DAC
#undef WRITE_OWNER
#undef FILE_ADD_FILE
#undef FILE_ADD_SUBDIRECTORY
#undef FILE_APPEND_DATA
#undef FILE_DELETE_CHILD
#undef FILE_EXECUTE
#undef FILE_LIST_DIRECTORY
#undef FILE_READ_ATTRIBUTES
#undef FILE_READ_DATA
#undef FILE_READ_EA
#undef FILE_TRAVERSE
#undef FILE_WRITE_ATTRIBUTES
#undef FILE_WRITE_DATA
#undef FILE_WRITE_EA
#undef GENERIC_ALL
#undef GENERIC_EXECUTE
#undef GENERIC_READ
#undef GENERIC_WRITE
#undef STANDARD_RIGHTS_ALL
#undef STANDARD_RIGHTS_EXECUTE
#undef STANDARD_RIGHTS_READ
#undef STANDARD_RIGHTS_REQUIRED
#undef STANDARD_RIGHTS_WRITE
#define BOOL ntfs_BOOL
#define ACCESS_MASK ntfs_ACCESS_MASK
#define GENERIC_MAPPING ntfs_GENERIC_MAPPING
#define SID ntfs_SID
#define SID_IDENTIFIER_AUTHORITY ntfs_SID_IDENTIFIER_AUTHORITY
#include "types.h"
#include "layout.h"
#include "device.h"
#include "volume.h"
#include "attrib.h"
#include "inode.h"
#include "dir.h"
#include "unistr.h"
#include "ntfstime.h"
#include "security.h"
#include "reparse.h"
#include "ea.h"
#include "cache.h"
#include "index.h"

// Of what lies on the disk. With clang's usual Windows target every enum has 4 bytes, packed or not; hence MinGW's (ntfs.lib).
_Static_assert(sizeof(MFT_RECORD_FLAGS) == 2 && offsetof(MFT_RECORD, bytes_allocated) == 28 && offsetof(INDEX_ENTRY, key) == 16, "structures");
