// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Online defragmentation: NTFS_IOC_MOVE_RANGE.
 *
 * User space picks the new place of the data from the free space that
 * FS_IOC_GETFSMAP reports, as with FSCTL_MOVE_FILE on Windows.  A range is
 * moved in chunks.  Each chunk goes to the disk in this order:
 *
 *  1. VOLUME_IS_DIRTY, once per mount,
 *  2. the new clusters, marked in use in $Bitmap, and their data,
 *  3. the mft record that maps the chunk,
 *  4. the old clusters, marked free in $Bitmap.
 *
 * So after a crash a file has all of the old or all of the new clusters of a
 * chunk, and both hold its data, unless the crash tore the write of the mft
 * record, which can happen to any change of one.  Clusters that nothing uses can
 * be left marked in use, on a volume marked dirty, so a check of the volume
 * frees them.
 *
 * Copyright (c) 2026 Ernest Borowski
 */

#include <linux/blkdev.h>
#include <linux/mount.h>
#include <linux/pagemap.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <uapi/linux/ntfs.h>

#include "attrib.h"
#include "lcnalloc.h"
#include "mft.h"
#include "ntfs.h"
#include "stream.h"

/* The most that is moved while the file is locked. */
#define NTFS_MOVE_CHUNK		SZ_16M
/* How often to write an inode whose mapping keeps changing. */
#define NTFS_MOVE_SYNC_TRIES	3

/*
 * Check that [@vcn, @vcn + *@len) has clusters.  Shorten *@len to what one mft
 * record maps and to clusters that either all are at @lcn already or all are
 * not.  The caller holds the mrec_lock of the base inode.
 *
 * Return 1 if they are, 0 if not, or -errno.
 */
static int ntfs_move_check_range(struct ntfs_inode *ni, s64 vcn, s64 lcn,
				 s64 *len)
{
	struct ntfs_inode *base_ni = ntfs_base_inode(ni);
	struct ntfs_attr_search_ctx *ctx;
	struct runlist_element *rl;
	s64 pos = vcn, end;
	bool in_place = false;
	int err;

	lockdep_assert_held(&base_ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(base_ni, NULL);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len, CASE_SENSITIVE,
			       vcn, NULL, 0, ctx);
	if (err) {
		err = err == -ENOENT ? -EIO : err;
		goto put_ctx;
	}
	end = ntfs_attr_extent_end(ni, ctx->attr, vcn);
	if (end < 0) {
		err = end;
		goto put_ctx;
	}

	down_write(&ni->runlist.lock);
	err = ntfs_attr_map_whole_runlist(ni);
	if (err)
		goto unlock_rl;
	rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
	if (IS_ERR(rl)) {
		err = -EIO;
		goto unlock_rl;
	}
	/* The mapping pairs of an only cluster are not checked for being more. */
	if (end == 1 && (rl->length != 1 || rl[1].length)) {
		err = -EIO;
		goto unlock_rl;
	}
	end = min(end, vcn + *len);
	for (; rl->length && rl->lcn >= 0 && pos < end; rl++) {
		bool here = rl->lcn - rl->vcn == lcn - vcn;

		if (pos > vcn && here != in_place) {
			end = pos;
			break;
		}
		in_place = here;
		pos = rl->vcn + rl->length;
	}
	/* What is in place counts, even if the range cannot move behind it. */
	if (in_place)
		end = min(end, pos);
	/* A hole, a delalloc run that writeback failed to write, or no run. */
	if (pos < end)
		err = rl->length && (rl->lcn == LCN_HOLE ||
				     rl->lcn == LCN_DELALLOC) ? -EINVAL : -EIO;
	else
		err = in_place;
	*len = end - vcn;
unlock_rl:
	up_write(&ni->runlist.lock);
put_ctx:
	ntfs_attr_put_search_ctx(ctx);
	return err;
}

static void ntfs_move_put_folios(struct folio **folios, int nr)
{
	while (nr--) {
		folio_unlock(folios[nr]);
		folio_put(folios[nr]);
	}
}

/*
 * Get the folios of [@start, @end), uptodate and locked, so that no reader
 * still waits for data from the old clusters.  The caller holds the invalidate
 * lock.  Return their number or -errno.
 */
static int ntfs_move_get_folios(struct file *filp, loff_t start, loff_t end,
				struct folio **folios)
{
	struct address_space *mapping = filp->f_mapping;
	DEFINE_READAHEAD(ractl, filp, &filp->f_ra, mapping, start >> PAGE_SHIFT);
	int nr = 0;

	page_cache_ra_unbounded(&ractl, DIV_ROUND_UP(end, PAGE_SIZE) -
				(start >> PAGE_SHIFT), 0);
	while (start < end) {
		struct folio *folio;

		folio = read_mapping_folio(mapping, start >> PAGE_SHIFT, NULL);
		if (IS_ERR(folio)) {
			ntfs_move_put_folios(folios, nr);
			return PTR_ERR(folio);
		}
		folio_lock(folio);
		/* Truncation is locked out, but memory_failure() is not. */
		if (folio->mapping != mapping) {
			folio_unlock(folio);
			folio_put(folio);
			continue;
		}
		folio_wait_writeback(folio);
		folios[nr++] = folio;
		start = folio_next_pos(folio);
	}
	return nr;
}

/* Write the bytes [@start, @end) of the file, in @folios, to @dst on disk. */
static int ntfs_move_write_folios(struct block_device *bdev,
				  struct folio **folios, int nr, loff_t start,
				  loff_t end, u64 dst)
{
	struct bio *bio = NULL;
	int i, err;

	for (i = 0; i < nr; i++) {
		loff_t pos = max(folio_pos(folios[i]), start);
		size_t len = min(folio_next_pos(folios[i]), end) - pos;
		size_t offset = offset_in_folio(folios[i], pos);

		if (bio && bio_add_folio(bio, folios[i], len, offset))
			continue;
		bio = blk_next_bio(bio, bdev, bio_max_segs(nr - i),
				   REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
		bio->bi_iter.bi_sector = (dst + pos - start) >> SECTOR_SHIFT;
		bio_add_folio_nofail(bio, folios[i], len, offset);
	}
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

/* The byte range of the mft record of @ni in the page cache of $MFT. */
static loff_t ntfs_move_record_pos(struct ntfs_inode *ni)
{
	return (loff_t)ni->mft_no << ni->vol->mft_record_size_bits;
}

/* Return true if a change of the mft record of @ni may not be on the disk. */
static bool ntfs_move_record_busy(struct ntfs_inode *ni)
{
	struct folio *folio;
	bool busy;

	if (NInoDirty(ni))
		return true;
	folio = filemap_get_folio(ni->vol->mft_ino->i_mapping,
				  ntfs_move_record_pos(ni) >> PAGE_SHIFT);
	if (IS_ERR(folio))
		return false;
	busy = folio_test_writeback(folio);
	folio_put(folio);
	return busy;
}

static int ntfs_move_wait_record(struct ntfs_inode *ni)
{
	loff_t pos = ntfs_move_record_pos(ni);

	return filemap_fdatawait_range_keep_errors(ni->vol->mft_ino->i_mapping,
			pos, pos + ni->vol->mft_record_size - 1);
}

/* The page cache of the attribute list, if it has one.  Put it with iput(). */
static struct inode *ntfs_move_attr_list(struct ntfs_inode *base_ni)
{
	if (!NInoAttrListNonResident(base_ni))
		return NULL;
	return ntfs_attr_ilookup(VFS_I(base_ni), AT_ATTRIBUTE_LIST, AT_UNNAMED,
				 0);
}

/*
 * Return 1 if a change in @mapping may not be on the disk, 0 if all are, or the
 * error if any write of it ever failed: what was not written looks clean.
 */
static int ntfs_move_mapping_busy(struct address_space *mapping)
{
	int err = filemap_check_wb_err(mapping, 0);

	if (err)
		return err;
	return mapping_tagged(mapping, PAGECACHE_TAG_DIRTY) ||
	       mapping_tagged(mapping, PAGECACHE_TAG_WRITEBACK);
}

static int ntfs_move_attr_list_busy(struct ntfs_inode *base_ni)
{
	struct inode *vi = ntfs_move_attr_list(base_ni);
	int busy;

	if (!vi)
		return 0;
	busy = ntfs_move_mapping_busy(vi->i_mapping);
	iput(vi);
	return busy;
}

/*
 * Write all mft records of an inode and the list of them, and wait until they
 * are on the disk.  This can add records, so the bitmap that marks them in use
 * and the size of $MFT come after it.
 */
static int ntfs_move_sync_inode(struct ntfs_inode *base_ni)
{
	struct inode *list_vi = ntfs_move_attr_list(base_ni);
	int i, err = 0;

	if (list_vi) {
		err = filemap_write_and_wait(list_vi->i_mapping);
		iput(list_vi);
	}
	if (!err)
		err = __ntfs_write_inode(VFS_I(base_ni), 1);
	if (!err)
		err = ntfs_move_wait_record(base_ni);
	mutex_lock(&base_ni->extent_lock);
	for (i = 0; !err && i < base_ni->nr_extents; i++)
		err = ntfs_move_wait_record(base_ni->ext.extent_ntfs_inos[i]);
	mutex_unlock(&base_ni->extent_lock);
	if (!err)
		err = filemap_write_and_wait(
				base_ni->vol->mftbmp_ino->i_mapping);
	if (!err)
		err = write_inode_now(base_ni->vol->mft_ino, 1);
	if (!err)
		err = blkdev_issue_flush(base_ni->vol->sb->s_bdev);
	return err;
}

/*
 * Take the mrec_lock with the current mapping of @ni on the disk.  A change of
 * the mapping can span several mft records: if writing a chunk put only one of
 * them on the disk, a crash would leave the others behind.  A record that could
 * not be written looks clean, but the volume has errors then.  Other files keep
 * changing the bitmap and the size of $MFT, so these are written once if they
 * are dirty.
 */
static int ntfs_move_lock_synced(struct ntfs_inode *ni)
{
	struct ntfs_inode *base_ni = ntfs_base_inode(ni);
	int i, err, bmp_busy, tries = 0;
	bool busy;

	for (;;) {
		bmp_busy = ntfs_move_mapping_busy(
				ni->vol->mftbmp_ino->i_mapping);
		if (bmp_busy < 0)
			return bmp_busy;
		mutex_lock(&base_ni->mrec_lock);
		err = ntfs_move_attr_list_busy(base_ni);
		if (err < 0) {
			mutex_unlock(&base_ni->mrec_lock);
			return err;
		}
		busy = err || NInoRunlistDirty(ni) ||
		       ntfs_move_record_busy(base_ni);
		mutex_lock(&base_ni->extent_lock);
		if (base_ni->nr_extents > 0 && !tries &&
		    (bmp_busy ||
		     ntfs_move_record_busy(NTFS_I(ni->vol->mft_ino))))
			busy = true;
		for (i = 0; !busy && i < base_ni->nr_extents; i++)
			busy = ntfs_move_record_busy(
					base_ni->ext.extent_ntfs_inos[i]);
		mutex_unlock(&base_ni->extent_lock);
		if (!busy && !NVolErrors(ni->vol))
			return 0;
		mutex_unlock(&base_ni->mrec_lock);

		if (!busy)
			return -EIO;
		if (tries++ == NTFS_MOVE_SYNC_TRIES)
			return -EBUSY;
		err = ntfs_move_sync_inode(base_ni);
		if (err)
			return err;
	}
}

/*
 * Move [@vcn, @vcn + @len) to @lcn, or the first part of it.  Return the number
 * of clusters that are at their new place, or -errno.  The inode lock and the
 * invalidate lock keep out everything that uses the clusters of the file.
 */
static s64 ntfs_move_chunk(struct file *filp, s64 vcn, s64 lcn, s64 len)
{
	struct ntfs_inode *ni = NTFS_I(file_inode(filp));
	struct ntfs_volume *vol = ni->vol;
	struct address_space *mapping = VFS_I(ni)->i_mapping;
	struct address_space *bmp_mapping = vol->lcnbmp_ino->i_mapping;
	struct runlist_element new_rl[2] = {};
	struct folio **folios = NULL;
	loff_t start, end;
	errseq_t since;
	int err, nr = 0;

	/* This also allocates the delalloc runs, and dirties the mft records. */
	err = filemap_write_and_wait(mapping);
	if (err)
		return err;
	/* Writing the records can also change which of them maps the range. */
	err = ntfs_move_lock_synced(ni);
	if (err)
		return err;
	err = ntfs_move_check_range(ni, vcn, lcn, &len);
	mutex_unlock(&ntfs_base_inode(ni)->mrec_lock);
	if (err)
		return err < 0 ? err : len;

	err = ntfs_flush_volume_dirty(vol);
	if (err)
		return err;
	since = filemap_sample_wb_err(bmp_mapping);
	err = ntfs_cluster_alloc_at(vol, lcn, len);
	if (err)
		return err;
	new_rl[0].lcn = lcn;
	new_rl[0].length = len;

	/* What is past initialized_size on the disk is never read. */
	start = ntfs_cluster_to_bytes(vol, vcn);
	end = min_t(loff_t, ntfs_cluster_to_bytes(vol, vcn + len),
		    round_up(ni->initialized_size, PAGE_SIZE));
	if (start < end) {
		folios = kvmalloc_objs(*folios,
				       DIV_ROUND_UP(end - start, PAGE_SIZE) + 1,
				       GFP_NOFS);
		if (!folios) {
			err = -ENOMEM;
			goto free_new;
		}
		nr = ntfs_move_get_folios(filp, start, end, folios);
		if (nr < 0) {
			err = nr;
			nr = 0;
			goto free_new;
		}
	}

	err = filemap_fdatawrite_range(bmp_mapping, lcn >> 3,
				       (lcn + len - 1) >> 3);
	if (!err && nr)
		err = ntfs_move_write_folios(vol->sb->s_bdev, folios, nr, start,
					     end, ntfs_cluster_to_bytes(vol, lcn));
	filemap_fdatawait_range_keep_errors(bmp_mapping, lcn >> 3,
					    (lcn + len - 1) >> 3);
	/* Another waiter may have been told of an error and cleared it. */
	if (!err)
		err = filemap_check_wb_err(bmp_mapping, since);
	if (!err)
		err = blkdev_issue_flush(vol->sb->s_bdev);
	if (err)
		goto free_new;

	err = ntfs_move_lock_synced(ni);
	if (err)
		goto free_new;
	/* From here on the new clusters are not ours to free. */
	err = ntfs_attr_move_clusters(ni, vcn, lcn, len);
	mutex_unlock(&ntfs_base_inode(ni)->mrec_lock);
	goto out;

free_new:
	if (ntfs_cluster_free_from_rl(vol, new_rl)) {
		ntfs_error(vol->sb, "Failed to free the new clusters of a range");
		NVolSetErrors(vol);
	}
out:
	ntfs_move_put_folios(folios, nr);
	kvfree(folios);
	return err ? err : len;
}

static int ntfs_move_check_inode(struct ntfs_inode *ni)
{
	struct inode *vi = VFS_I(ni);
	int err;

	if (NVolShutdown(ni->vol) || NVolErrors(ni->vol))
		return -EIO;
	/* This also brings the flags of the base inode up to date. */
	if (ntfs_inode_is_named_stream(ni)) {
		err = ntfs_stream_validate_for_mutation(vi, false);
		if (err)
			return err == -ENOENT ? -ESTALE : err;
	}
	if (!S_ISREG(vi->i_mode))
		return -EINVAL;
	/* System files can be visible, see the show_sys_files option. */
	if (ntfs_base_inode(ni)->mft_no < FILE_first_user ||
	    IS_IMMUTABLE(vi) || IS_APPEND(vi))
		return -EPERM;
	if (IS_SWAPFILE(vi))
		return -ETXTBSY;
	if (ni->type != AT_DATA || !NInoNonResident(ni) ||
	    NInoCompressed(ni) || NInoEncrypted(ni) || NInoWofCompressed(ni))
		return -EOPNOTSUPP;
	return 0;
}

int ntfs_ioctl_move_range(struct file *filp, struct ntfs_move_range __user *arg)
{
	struct inode *vi = file_inode(filp);
	struct ntfs_inode *ni = NTFS_I(vi);
	struct ntfs_volume *vol = ni->vol;
	u64 size = ntfs_cluster_to_bytes(vol, vol->nr_clusters);
	struct ntfs_move_range mr;
	unsigned int nofs_flags;
	u64 done = 0;
	int err = 0;

	/* That is enough: a running program cannot be opened for writing. */
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&mr, arg, sizeof(mr)))
		return -EFAULT;
	if (mr.flags || memchr_inv(mr.reserved, 0, sizeof(mr.reserved)) ||
	    (mr.start | mr.len | mr.physical) & vol->cluster_size_mask ||
	    !mr.len || mr.len > size || mr.physical > size - mr.len ||
	    mr.start > S64_MAX - mr.len)
		err = -EINVAL;

	while (!err && done < mr.len) {
		u64 start = mr.start + done;
		s64 len = min(mr.len - done,
			      max(NTFS_MOVE_CHUNK, vol->cluster_size));

		/* Not for the whole range, or freezing would wait for that. */
		err = mnt_want_write_file(filp);
		if (err)
			break;
		inode_lock(vi);
		err = ntfs_move_check_inode(ni);
		if (!err && mr.start + mr.len > ni->allocated_size)
			err = -EINVAL;
		if (!err) {
			inode_dio_wait(vi);
			filemap_invalidate_lock(vi->i_mapping);
			nofs_flags = memalloc_nofs_save();
			len = ntfs_move_chunk(filp, ntfs_bytes_to_cluster(vol, start),
					      ntfs_bytes_to_cluster(vol, mr.physical + done),
					      ntfs_bytes_to_cluster(vol, len));
			memalloc_nofs_restore(nofs_flags);
			filemap_invalidate_unlock(vi->i_mapping);
			if (len < 0)
				err = len;
		}
		inode_unlock(vi);
		mnt_drop_write_file(filp);
		if (err)
			break;
		done += ntfs_cluster_to_bytes(vol, len);
		/* The chunk moved, but its old clusters could not be freed. */
		if (NVolErrors(vol)) {
			err = -EIO;
			break;
		}
		if (done < mr.len && fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		cond_resched();
	}

	if (put_user(done, &arg->moved))
		return -EFAULT;
	return err;
}
