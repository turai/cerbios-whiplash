/* lwext4's ext4_journal.c, unchanged, but for two things that only show when the power
 * fails:
 * - a change whose last block reaches its place together with those of the changes before
 *   it was never taken off the list. The journal's start then stayed where it was on the
 *   disk, and after one round the journal wrote over it: nothing left to carry out;
 * - a block that is changed and given up in one go may still have an older copy in the
 *   journal, although that has reached its place. Nothing said that it no longer counts,
 *   and carrying out the journal wrote it over what a file has there by now. */
#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_journal.h>
#include <ext4_blockdev.h>
#include <ext4_crc32.h>

/* With an argument list it is the library's, as a pointer it is the one below */
#define jbd_trans_end_write(...) written(__VA_ARGS__)
static void (jbd_trans_end_write)(struct ext4_bcache *bc, struct ext4_buf *buf, int res, void *arg);
#define jbd_journal_commit_trans commit_trans
#define jbd_trans_try_revoke_block try_revoke_block
#include "../lwext4/src/ext4_journal.c"
#undef jbd_journal_commit_trans
#undef jbd_trans_try_revoke_block

static void take_off(struct jbd_journal *journal)
{
	const struct jbd_trans *first = TAILQ_FIRST(&journal->cp_queue);

	if (journal->error != EOK || !first || first->data_cnt != first->written_cnt)
		return;
	jbd_journal_purge_cp_trans(journal, false, false);
	jbd_write_sb(journal->jbd_fs);
}

static void (jbd_trans_end_write)(struct ext4_bcache *bc, struct ext4_buf *buf, int res, void *arg)
{
	struct jbd_journal *journal = ((struct jbd_buf *)arg)->trans->journal;

	written(bc, buf, res, arg);
	take_off(journal);
}

int jbd_journal_commit_trans(struct jbd_journal *journal, struct jbd_trans *trans)
{
	int error = commit_trans(journal, trans);

	if (error == EOK)
		take_off(journal);
	return error;
}

int jbd_trans_try_revoke_block(struct jbd_trans *trans, ext4_fsblk_t lba)
{
	return jbd_trans_block_rec_lookup(trans->journal, lba) ? jbd_trans_revoke_block(trans, lba) : EOK;
}
