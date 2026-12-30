// ntfs-3g's settings, but for the size of its caches.
#include "../ntfs-3g/include/ntfs-3g/param.h"
#undef CACHE_INODE_SIZE
#define CACHE_INODE_SIZE 0    // by path: only ntfs_pathname_to_inode() asks, which ntfsd does not use
#undef CACHE_NIDATA_SIZE
#define CACHE_NIDATA_SIZE 16  // files and folders used last, 1.2 KB each (was 64); fsd's cache is below
struct CACHED_GENERIC;  // dir.h has this only when the cache by path is there
int ntfs_dir_lookup_hash(const struct CACHED_GENERIC *cached);
