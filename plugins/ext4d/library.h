#pragma once
// lwext4's headers, and config/ext4.c's additions to it.
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_errno.h>
#include <ext4_oflags.h>
#include <ext4.h>
#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_block_group.h>
#include <ext4_inode.h>
#include <ext4_dir.h>
#include <ext4_trans.h>
#include <ext4_journal.h>
#include <ext4_crc32.h>
#include "../ntfsd/runtime.h"

struct ext4_mountpoint *trans_mount(struct ext4_fs *fs);
int trans_begin(struct ext4_fs *fs);
int trans_end(struct ext4_fs *fs, int error);  // commits, or takes all of it back; returns the error of either
/* Until trans_keep(fs, NULL) the library goes on with the transaction in *where, or a
 * new one, and leaves it there instead of committing it. */
void trans_keep(struct ext4_fs *fs, struct jbd_trans **where);
