/* fatfsd's options for FatFs, in place of the submodule's own ffconf.h, which
 * explains each. After an update of FatFs to another revision, FFCONF_DEF stops
 * the build: compare the two files then. */
#define FFCONF_DEF 80386

#ifdef _WIN32  // as the compiler's target says; ff.h would take its integer types from windows.h: here they are the kernel header's
#include <xboxkrnl/xboxkrnl.h>
#define _INC_WINDOWS  // which makes the SDK's windows.h an empty one
#endif

// what fatfsd uses
#define FF_FS_READONLY 0
#define FF_FS_MINIMIZE 0
#define FF_USE_FASTSEEK 1
#define FF_USE_CHMOD 1
#define FF_FS_EXFAT 1
#define FF_LBA64 1         // drives over 2 TB, and GPT
#define FF_FS_CRTIME 1
#define FF_FS_NORTC 0
#define FF_FS_NOFSINFO 0
#define FF_FS_TINY 1       // one sector buffer for the volume, none for each file
#define FF_VOLUMES 10
#define FF_MIN_SS 512
#define FF_MAX_SS 512

// names: UTF-8, long ones on the stack
#define FF_CODE_PAGE 850   // of short names
#define FF_USE_LFN 2
#define FF_MAX_LFN 255
#define FF_LFN_UNICODE 2
#define FF_LFN_BUF 765     // bytes: 255 characters of up to 3
#define FF_SFN_BUF 36

// what it does not
#define FF_USE_FIND 0
#define FF_USE_MKFS 0
#define FF_USE_EXPAND 0
#define FF_USE_LABEL 0
#define FF_USE_FORWARD 0
#define FF_USE_STRFUNC 0
#define FF_USE_TRIM 0
#define FF_FS_RPATH 0
#define FF_STR_VOLUME_ID 0
#define FF_MULTI_PARTITION 0
#define FF_FS_LOCK 0       // files.c has one FIL for a file, however many have it open
#define FF_FS_REENTRANT 0  // one thread
