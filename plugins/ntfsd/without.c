/* ntfsd: see ntfsd.h. What ntfs-3g's core needs of the parts that are left out
 * (ntfs.lib): new files anybody may use, and nothing for the rest. */
#include "ntfsd.h"
#include "library.h"

void *ntfs_malloc(size_t size) { return malloc(size); }
void *ntfs_calloc(size_t size) { return calloc(1, size); }
void *ntfs_realloc(void *old, size_t size) { return realloc(old, size); }
void ntfs_free(void *memory) { free(memory); }

// As the library's own ntfs_sd_add_everyone(): owned by the administrators, everyone may do all.
int ntfs_sd_add_everyone(ntfs_inode *ni)
{
    static const Byte descriptor[] = {
        1, 0, 0x04, 0x80, 20, 0, 0, 0, 36, 0, 0, 0, 0, 0, 0, 0, 52, 0, 0, 0,  // where the owner, group and list are
        1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0,                  // S-1-5-32-544
        1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0,
        2, 0, 28, 0, 1, 0, 0, 0,                                             // a list of one:
        0, 3, 20, 0, 0xFF, 0x01, 0x1F, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,  // S-1-1-0, FILE_ALL_ACCESS, inherited
    };
    return ntfs_attr_add(ni, AT_SECURITY_DESCRIPTOR, AT_UNNAMED, 0, descriptor, sizeof descriptor);
}

// $Secure has the shared permissions, which files made here do not use.
int ntfs_open_secure(ntfs_volume *vol) { return 0; }
int ntfs_close_secure(ntfs_volume *vol) { return 0; }

// Links. Files that are one are shown, not opened (ntfsd.c), nor removed.
BOOL ntfs_possible_symlink(ntfs_inode *ni) { return FALSE; }
int ntfs_delete_reparse_index(ntfs_inode *ni) { return 0; }

// Device files and the like are never made.
int ntfs_reparse_set_wsl_symlink(ntfs_inode *ni, const ntfschar *target, int length) { return errno = EOPNOTSUPP, -1; }
int ntfs_reparse_set_wsl_not_symlink(ntfs_inode *ni, mode_t mode) { return errno = EOPNOTSUPP, -1; }
int ntfs_ea_set_wsl_not_symlink(ntfs_inode *ni, mode_t type, dev_t device) { return errno = EOPNOTSUPP, -1; }
int ntfs_remove_ntfs_reparse_data(ntfs_inode *ni) { return errno = EOPNOTSUPP, -1; }
