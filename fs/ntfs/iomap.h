/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#ifndef _LINUX_NTFS_IOMAP_H
#define _LINUX_NTFS_IOMAP_H

#include <linux/pagemap.h>
#include <linux/iomap.h>

#include "volume.h"
#include "inode.h"

DECLARE_IOMAP_ITER_NEXT(ntfs_write_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_read_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_seek_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_page_mkwrite_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_dio_iomap_next);
extern const struct iomap_writeback_ops ntfs_writeback_ops;

/*
 * Writeback context of ntfs_writepages(), the only user of
 * ntfs_writeback_ops.
 */
struct ntfs_writeback_ctx {
	struct iomap_writepage_ctx wpc;
	/*
	 * The folios from dirty_index up to dirty_end were dirty when
	 * ntfs_dirty_range_end() looked at them.
	 */
	pgoff_t dirty_index;
	pgoff_t dirty_end;
};
extern const struct iomap_write_ops ntfs_iomap_folio_ops;
extern const struct iomap_write_ops ntfs_iomap_copy_ops;
extern int ntfs_dio_zero_range(struct inode *inode, loff_t offset, loff_t length);
int ntfs_zero_range_unkillable(struct inode *inode, loff_t pos, loff_t len);
bool ntfs_range_has_hole(struct ntfs_inode *ni, s64 vcn, s64 end);
#endif /* _LINUX_NTFS_IOMAP_H */
