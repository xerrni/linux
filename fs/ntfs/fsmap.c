// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * FS_IOC_GETFSMAP: the used and free space of a volume, from $Bitmap.
 *
 * Copyright (c) 2026 Ernest Borowski
 */

#include <linux/fsmap.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>

#include "ntfs.h"

struct ntfs_fsmap_info {
	struct ntfs_volume *vol;
	struct fsmap_head *head;
	struct fsmap_head __user *uhead;
	u64 low;		/* first byte to report */
	u32 dev;
};

/* Report a run of used or free clusters.  Returns 1 if the buffer is full. */
static int ntfs_fsmap_report(struct ntfs_fsmap_info *info, s64 lcn, s64 len,
			     bool used)
{
	struct fsmap_head *head = info->head;
	u64 pos = ntfs_cluster_to_bytes(info->vol, lcn);
	struct fsmap rec = {
		.fmr_device = info->dev,
		.fmr_flags = FMR_OF_SPECIAL_OWNER,
		.fmr_physical = max(pos, info->low),
		/* NTFS has no reverse mapping, so the owner is not known. */
		.fmr_owner = used ? FMR_OWN_UNKNOWN : FMR_OWN_FREE,
	};

	rec.fmr_length = pos + ntfs_cluster_to_bytes(info->vol, len) -
			 rec.fmr_physical;
	if (head->fmh_count) {
		if (head->fmh_entries == head->fmh_count)
			return 1;
		if (copy_to_user(&info->uhead->fmh_recs[head->fmh_entries],
				 &rec, sizeof(rec)))
			return -EFAULT;
	}
	head->fmh_entries++;
	return 0;
}

/*
 * Report every run in [@lcn, @end).  This works on a copy of one page of the
 * bitmap at a time, so no lock is held while a record is copied to user space.
 * The volume may change between two pages.
 */
static int ntfs_fsmap_walk(struct ntfs_fsmap_info *info, s64 lcn, s64 end)
{
	struct address_space *mapping = info->vol->lcnbmp_ino->i_mapping;
	const unsigned int shift = PAGE_SHIFT + 3;	/* clusters per page */
	pgoff_t end_index = ((end - 1) >> shift) + 1;
	struct file_ra_state ra = {};
	s64 run_start = lcn;
	bool used = false, first = true;
	unsigned long *bmp;
	int err = 0;

	bmp = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!bmp)
		return -ENOMEM;
	file_ra_state_init(&ra, mapping);

	while (lcn < end) {
		pgoff_t index = lcn >> shift;
		s64 page_lcn = (s64)index << shift;
		unsigned long bit = lcn - page_lcn;
		unsigned long last = min(end - page_lcn, 1LL << shift);
		struct folio *folio;

		folio = ntfs_get_locked_folio(mapping, index, end_index, &ra);
		if (IS_ERR(folio)) {
			err = PTR_ERR(folio);
			goto out;
		}
		if (folio_test_uptodate(folio))
			memcpy_from_folio((char *)bmp, folio, 0, PAGE_SIZE);
		else
			err = -EIO;
		folio_unlock(folio);
		folio_put(folio);
		if (err)
			goto out;

		if (first)
			used = test_bit_le(bit, bmp);
		first = false;
		for (;;) {
			bit = used ? find_next_zero_bit_le(bmp, last, bit) :
				     find_next_bit_le(bmp, last, bit);
			if (bit >= last)
				break;
			err = ntfs_fsmap_report(info, run_start,
						page_lcn + bit - run_start,
						used);
			if (err)
				goto out;
			/* Another run follows, so this was not the last. */
			if (info->head->fmh_count &&
			    info->head->fmh_entries == info->head->fmh_count) {
				err = 1;
				goto out;
			}
			run_start = page_lcn + bit;
			used = !used;
		}
		lcn = page_lcn + last;
		cond_resched();
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto out;
		}
	}
	err = ntfs_fsmap_report(info, run_start, end - run_start, used);
out:
	kfree(bmp);
	return err;
}

static bool ntfs_fsmap_key_valid(const struct fsmap *key)
{
	/* No record has a file offset: only the lowest and highest are valid. */
	return (!key->fmr_offset || key->fmr_offset == -1ULL) &&
	       !memchr_inv(key->fmr_reserved, 0, sizeof(key->fmr_reserved));
}

/* 0 and U32_MAX are the lowest and the highest key. */
static bool ntfs_fsmap_dev_valid(u32 dev, u32 volume)
{
	return !dev || dev == U32_MAX || dev == volume;
}

int ntfs_ioctl_getfsmap(struct super_block *sb, struct fsmap_head __user *uhead)
{
	struct ntfs_volume *vol = NTFS_SB(sb);
	struct fsmap_head head;
	struct ntfs_fsmap_info info = {
		.vol = vol,
		.head = &head,
		.uhead = uhead,
		.dev = new_encode_dev(sb->s_bdev->bd_dev),
	};
	const struct fsmap *lo = &head.fmh_keys[0], *hi = &head.fmh_keys[1];
	u64 size = ntfs_cluster_to_bytes(vol, vol->nr_clusters);
	u64 last;
	int err = 0;

	if (copy_from_user(&head, uhead, sizeof(head)))
		return -EFAULT;
	if (head.fmh_iflags & ~FMH_IF_VALID ||
	    memchr_inv(head.fmh_reserved, 0, sizeof(head.fmh_reserved)) ||
	    !ntfs_fsmap_key_valid(lo) || !ntfs_fsmap_key_valid(hi) ||
	    !ntfs_fsmap_dev_valid(lo->fmr_device, info.dev) ||
	    !ntfs_fsmap_dev_valid(hi->fmr_device, info.dev) ||
	    lo->fmr_offset)
		return -EINVAL;
	if (lo->fmr_device > hi->fmr_device ||
	    (lo->fmr_device == hi->fmr_device &&
	     lo->fmr_physical > hi->fmr_physical))
		return -EINVAL;

	/*
	 * The low key is the last record of the previous call: go on after it.
	 * The lowest and the highest device include or exclude the whole volume.
	 */
	if (lo->fmr_device > info.dev || hi->fmr_device < info.dev ||
	    (lo->fmr_device == info.dev &&
	     check_add_overflow(lo->fmr_physical, lo->fmr_length, &info.low)))
		info.low = U64_MAX;
	last = size - 1;
	if (hi->fmr_device == info.dev)
		last = min(last, hi->fmr_physical);

	head.fmh_entries = 0;
	head.fmh_oflags = FMH_OF_DEV_T;
	if (info.low <= last)
		err = ntfs_fsmap_walk(&info, ntfs_bytes_to_cluster(vol, info.low),
				      ntfs_bytes_to_cluster(vol, last) + 1);
	if (err < 0)
		return err;
	/* Not when the buffer filled up first. */
	if (!err && head.fmh_count && head.fmh_entries) {
		u32 flags = FMR_OF_SPECIAL_OWNER | FMR_OF_LAST;

		if (put_user(flags,
			     &uhead->fmh_recs[head.fmh_entries - 1].fmr_flags))
			return -EFAULT;
	}
	if (copy_to_user(uhead, &head, sizeof(head)))
		return -EFAULT;
	return 0;
}
