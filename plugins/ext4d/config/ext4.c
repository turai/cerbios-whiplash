/* lwext4's ext4.c, unchanged, and what ext4d.c needs of its inside:
 * - names of 255 bytes, which ext4_path_check() otherwise takes for none;
 * - transactions around something the library has no function for;
 * - a transaction that is kept open over several of its functions (library.h);
 * - the superblock's counts of what is free, which a transaction that is taken back
 *   otherwise leaves changed;
 * - where the data of a file with a block map ends (mapped_end);
 * - attributes that several files share (free_inode). */
#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_errno.h>
#include <ext4_super.h>
#include <ext4_inode.h>
#include <ext4_fs.h>
#include <ext4_journal.h>
#include <ext4_trans.h>
#include <ext4_crc32.h>
#undef EXT4_DIRECTORY_FILENAME_LEN
#define EXT4_DIRECTORY_FILENAME_LEN 256

static struct jbd_trans **keep;

static int commit(struct jbd_journal *journal, struct jbd_trans *trans)
{
	if (!keep)
		return jbd_journal_commit_trans(journal, trans);
	*keep = trans;
	return EOK;
}
#define jbd_journal_commit_trans commit

static struct counts {
	const struct ext4_fs *fs;
	uint64_t blocks;
	uint32_t inodes;
} before[CONFIG_EXT4_MOUNTPOINTS_COUNT];

static struct counts *counts_of(const struct ext4_fs *fs)
{
	int i = 0;

	while (before[i].fs && before[i].fs != fs)
		i++;
	before[i].fs = fs;
	return &before[i];
}

static struct jbd_trans *new_trans(struct jbd_journal *journal)
{
	struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
	struct counts *was = counts_of(fs);

	was->blocks = ext4_sb_get_free_blocks_cnt(&fs->sb);
	was->inodes = ext4_get32(&fs->sb, free_inodes_count);
	return jbd_journal_new_trans(journal);
}
#define jbd_journal_new_trans new_trans

static void free_trans(struct jbd_journal *journal, struct jbd_trans *trans, bool abort)
{
	struct ext4_fs *fs = journal->jbd_fs->inode_ref.fs;
	const struct counts *was = counts_of(fs);

	jbd_journal_free_trans(journal, trans, abort);
	if (!abort)
		return;
	ext4_sb_set_free_blocks_cnt(&fs->sb, was->blocks);
	ext4_set32(&fs->sb, free_inodes_count, was->inodes);
}
#define jbd_journal_free_trans free_trans

/* ext4_fs_bmap_mapped_end() takes the last block that maps others, and if that one is
 * empty by now, as after a file with a hole was cut there, it goes on with the blocks before
 * all that are mapped that way: whoever cuts the file next would lose those.
 * This is an upper limit, which is all it is asked for. */
static int mapped_end(struct ext4_inode_ref *ref, uint64_t *end)
{
	struct ext4_fs *fs = ref->fs;
	uint32_t entries = ext4_sb_get_block_size(&fs->sb) / sizeof(uint32_t);
	int level = 3;

	*end = EXT4_INODE_DIRECT_BLOCK_COUNT;
	while (level && !ext4_inode_get_indirect_block(ref->inode, level - 1))
		level--;
	if (!level)
		return EOK;
	ext4_fsblk_t at = ext4_inode_get_indirect_block(ref->inode, level - 1);
	uint64_t base = fs->inode_block_limits[level - 1];
	*end = fs->inode_block_limits[level];
	for (; level && at; level--) {
		struct ext4_block block;
		uint32_t last = entries;
		int error = ext4_block_get(fs->bdev, &block, at);

		if (error != EOK)
			return error;
		while (last && !((uint32_t *)block.data)[last - 1])
			last--;
		at = last ? to_le32(((uint32_t *)block.data)[last - 1]) : 0;
		if (last) {
			*end = base + last * fs->inode_blocks_per_level[level - 1];
			base = *end - fs->inode_blocks_per_level[level - 1];
		}
		error = ext4_block_set(fs->bdev, &block);
		if (error != EOK)
			return error;
	}
	return EOK;
}
#define ext4_fs_bmap_mapped_end mapped_end

/* A file's attributes that do not fit in its inode (Linux's access lists and labels) lie in
 * a block, which files with the same ones share. The library frees it with the first of them. */
static int free_inode(struct ext4_inode_ref *ref)
{
	struct ext4_fs *fs = ref->fs;
	struct {
		uint32_t magic, users, blocks, hash, checksum;
	} *header;
	struct ext4_block block;
	uint64_t at = ext4_inode_get_file_acl(ref->inode, &fs->sb);
	bool shared;

	if (!at)
		return ext4_fs_free_inode(ref);
	int error = ext4_trans_block_get(fs->bdev, &block, at);
	if (error != EOK)
		return error;
	header = (void *)block.data;
	shared = to_le32(header->users) > 1;
	if (shared) {
		header->users = to_le32(to_le32(header->users) - 1);
		if (ext4_sb_feature_ro_com(&fs->sb, EXT4_FRO_COM_METADATA_CSUM)) {
			uint64_t of = to_le64(at);
			uint32_t sum = ext4_crc32c(ext4_sb_csum_seed(&fs->sb), &of, sizeof(of));

			header->checksum = 0;
			header->checksum = to_le32(ext4_crc32c(sum, header, ext4_sb_get_block_size(&fs->sb)));
		}
		error = ext4_trans_set_block_dirty(block.buf);
		ext4_inode_set_file_acl(ref->inode, &fs->sb, 0);
		ref->dirty = true;
	}
	int late = ext4_block_set(fs->bdev, &block);
	if (error == EOK)
		error = late;
	return error == EOK ? ext4_fs_free_inode(ref) : error;
}
#define ext4_fs_free_inode free_inode
#include "../lwext4/src/ext4.c"

struct ext4_mountpoint *trans_mount(struct ext4_fs *fs)
{
	return (struct ext4_mountpoint *)((char *)fs - offsetof(struct ext4_mountpoint, fs));
}

int trans_begin(struct ext4_fs *fs)
{
	return ext4_trans_start(trans_mount(fs));
}

int trans_end(struct ext4_fs *fs, int error)
{
	if (error == EOK)
		return ext4_trans_stop(trans_mount(fs));
	ext4_trans_abort(trans_mount(fs));
	return error;
}

void trans_keep(struct ext4_fs *fs, struct jbd_trans **where)
{
	if (where) {
		fs->curr_trans = *where;
		*where = NULL;
	} else if (fs->curr_trans) { /* it came back before it looked */
		*keep = fs->curr_trans;
		fs->curr_trans = NULL;
	}
	keep = where;
}

/* What lies on the disk */
_Static_assert(sizeof(struct ext4_sblock) == 1024 && offsetof(struct ext4_sblock, checksum) == 1020, "superblock");
_Static_assert(offsetof(struct ext4_inode, extra_isize) == 128 && offsetof(struct ext4_inode, version_hi) == 152, "inode");
_Static_assert(sizeof(struct ext4_bgroup) == 64 && offsetof(struct ext4_dir_en, name) == 8, "structures");
_Static_assert(sizeof(struct jbd_sb) == 1024, "journal");
