/* What ntfs-3g's configure would find on the Xbox. Included ahead of everything
 * (ntfs.lib), so that logging.h and param.h beside this replace the library's. */
#pragma once
#define HAVE_STDLIB_H 1
#define HAVE_STDIO_H 1
#define HAVE_STRING_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_UNISTD_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDBOOL_H 1
#define HAVE_LIMITS_H 1
#define HAVE_TIME_H 1
#define HAVE_CTYPE_H 1
#define HAVE_WCHAR_H 1
#define HAVE_FFS 1
#define HAVE_ENDIAN_H 1
#define NO_NTFS_DEVICE_DEFAULT_IO_OPS 1
#define DISABLE_PLUGINS 1
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <time.h>
#include <locale.h>
#undef major
#undef minor
#define major(device) 0  // of device files, which are never made here
#define minor(device) 0
#include "logging.h"
#include "param.h"
