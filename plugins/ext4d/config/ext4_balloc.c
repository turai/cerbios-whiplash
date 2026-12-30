/* lwext4's ext4_balloc.c, unchanged, but for the place where a new block is wished for:
 * - far behind the last block of a file that place may lie outside the drive, and the
 *   library then gives up with an error;
 * - for a file's first block it is the number of its inode's group instead of a block in
 *   there (ext4_fs_inode_to_goal_block): the search would begin at the front of the drive
 *   for every file, past all that is full. Blocks with numbers that low are never a file's. */
#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_errno.h>
#include <ext4_super.h>
#include <ext4_fs.h>
#include <ext4_balloc.h>

#define ext4_balloc_alloc_block alloc_block_at
#include "../lwext4/src/ext4_balloc.c"
#undef ext4_balloc_alloc_block

int ext4_balloc_alloc_block(struct ext4_inode_ref *inode_ref, ext4_fsblk_t goal, ext4_fsblk_t *fblock)
{
	struct ext4_sblock *sb = &inode_ref->fs->sb;

	if (goal >= ext4_sb_get_blocks_cnt(sb))
		goal = ext4_fs_inode_to_goal_block(inode_ref);
	if (goal < ext4_block_group_cnt(sb))
		goal = ext4_balloc_get_block_of_bgid(sb, (uint32_t)goal);
	return alloc_block_at(inode_ref, goal, fblock);
}
