// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/crc32.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/stddef.h>
#include <linux/string.h>

#include "simplefs.h"
#include "simplefs_internal.h"

/* ------------------------------------------------------------------ */
/* Module parameters                                                  */
/* ------------------------------------------------------------------ */

static char *device_path;
module_param_named(device, device_path, charp, 0444);
MODULE_PARM_DESC(device,
		 "Backing block device path used when mount source is empty");

static unsigned int param_sb_first;
module_param_named(sb_first, param_sb_first, uint, 0444);
MODULE_PARM_DESC(sb_first, "Primary superblock sector offset (default 0)");

static unsigned int param_sb_second = 8;
module_param_named(sb_second, param_sb_second, uint, 0444);
MODULE_PARM_DESC(sb_second,
		 "Secondary superblock sector offset (must differ from sb_first)");

static unsigned int param_name_max = 32;
module_param_named(name_max, param_name_max, uint, 0444);
MODULE_PARM_DESC(name_max, "Maximum file name length (default 32, max 255)");

static unsigned int param_file_size_sectors = 4;
module_param_named(file_size_sectors, param_file_size_sectors, uint, 0444);
MODULE_PARM_DESC(file_size_sectors,
		 "File size in sectors, the spec's M (default 4, max 1024)");

/* ------------------------------------------------------------------ */
/* Superblock helpers                                                 */
/* ------------------------------------------------------------------ */

u32 simplefs_compute_crc(const struct simplefs_sb_disk *sb)
{
	return crc32_le(0, (const u8 *)sb,
			offsetof(struct simplefs_sb_disk, checksum));
}

bool simplefs_validate_sb(const struct simplefs_sb_disk *sb, u32 sector_size)
{
	if (le32_to_cpu(sb->magic) != SIMPLEFS_MAGIC)
		return false;
	if (le32_to_cpu(sb->version) != SIMPLEFS_VERSION)
		return false;
	if (le32_to_cpu(sb->sector_size) != sector_size)
		return false;
	if (le32_to_cpu(sb->checksum) != simplefs_compute_crc(sb))
		return false;
	return true;
}

enum simplefs_sb_state {
	SIMPLEFS_SB_BLANK,
	SIMPLEFS_SB_VALID,
	SIMPLEFS_SB_CORRUPT,
};

static bool simplefs_block_is_zero(const void *data, size_t len)
{
	const u8 *p = data;
	size_t i;

	for (i = 0; i < len; i++) {
		if (p[i])
			return false;
	}
	return true;
}

static enum simplefs_sb_state simplefs_classify_sb(const void *data,
						   size_t len,
						   u32 sector_size)
{
	const struct simplefs_sb_disk *disk_sb = data;

	if (simplefs_block_is_zero(data, len))
		return SIMPLEFS_SB_BLANK;
	if (simplefs_validate_sb(disk_sb, sector_size))
		return SIMPLEFS_SB_VALID;
	return SIMPLEFS_SB_CORRUPT;
}

static void simplefs_fill_disk_sb(struct simplefs_sb_disk *disk_sb,
				  const struct simplefs_sb_info *sbi)
{
	memset(disk_sb, 0, sizeof(*disk_sb));
	disk_sb->magic             = cpu_to_le32(SIMPLEFS_MAGIC);
	disk_sb->version           = cpu_to_le32(SIMPLEFS_VERSION);
	disk_sb->sector_size       = cpu_to_le32(sbi->sector_size);
	disk_sb->sb_first          = cpu_to_le32(sbi->sb_first);
	disk_sb->sb_second         = cpu_to_le32(sbi->sb_second);
	disk_sb->file_size_sectors = cpu_to_le32(sbi->file_size_sectors);
	disk_sb->name_max          = cpu_to_le32(sbi->name_max);
	disk_sb->file_count        = cpu_to_le32(sbi->file_count);
	disk_sb->total_sectors     = cpu_to_le64(sbi->total_sectors);
	disk_sb->checksum          = cpu_to_le32(simplefs_compute_crc(disk_sb));
}

static int simplefs_write_block(struct super_block *sb, sector_t block,
				const void *data)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;
	struct buffer_head *bh;

	bh = sb_bread(sb, block);
	if (!bh) {
		pr_err("failed to read block %llu for write\n",
		       (unsigned long long)block);
		return -EIO;
	}
	lock_buffer(bh);
	memcpy(bh->b_data, data, sbi->sector_size);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	unlock_buffer(bh);
	sync_dirty_buffer(bh);
	brelse(bh);
	return 0;
}

int simplefs_write_superblocks(struct super_block *sb)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;
	struct simplefs_sb_disk *disk_sb;
	int ret;

	disk_sb = kzalloc(sbi->sector_size, GFP_KERNEL);
	if (!disk_sb)
		return -ENOMEM;

	simplefs_fill_disk_sb(disk_sb, sbi);

	ret = simplefs_write_block(sb, sbi->sb_first, disk_sb);
	if (ret)
		goto out;
	ret = simplefs_write_block(sb, sbi->sb_second, disk_sb);
out:
	kfree(disk_sb);
	return ret;
}

int simplefs_zero_all_files(struct super_block *sb)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;
	unsigned int i;
	int ret = 0;

	i = 0;
	while (i < sbi->file_count) {
		sector_t start = sbi->files[i].start;
		sector_t len = sbi->files[i].nsect;

		i++;
		while (i < sbi->file_count &&
		       sbi->files[i].start == start + len) {
			len += sbi->files[i].nsect;
			i++;
		}

		ret = sb_issue_zeroout(sb, start, len, GFP_KERNEL);
		if (ret)
			return ret;
	}
	return 0;
}

int simplefs_erase_device(struct super_block *sb)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;
	void *zero;
	int ret;

	zero = kzalloc(sbi->sector_size, GFP_KERNEL);
	if (!zero)
		return -ENOMEM;

	ret = simplefs_zero_all_files(sb);
	if (ret)
		goto out;
	ret = simplefs_write_block(sb, sbi->sb_first, zero);
	if (ret)
		goto out;
	ret = simplefs_write_block(sb, sbi->sb_second, zero);
out:
	kfree(zero);
	return ret;
}

int simplefs_compute_file_crc(struct super_block *sb, unsigned int idx,
			      u32 *out)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;
	struct inode *inode;
	loff_t pos = 0, total;
	u32 crc = 0;
	int ret = 0;
	bool put_inode = true;

	if (idx >= sbi->file_count)
		return -EINVAL;

	inode = ilookup(sb, (unsigned long)idx + 2);
	if (!inode) {
		inode = simplefs_make_file_inode(sb, idx);
		if (IS_ERR(inode))
			return PTR_ERR(inode);
	}

	total = i_size_read(inode);

	while (pos < total) {
		pgoff_t pg_idx = pos >> PAGE_SHIFT;
		size_t off = pos & (PAGE_SIZE - 1);
		size_t avail = min_t(size_t, PAGE_SIZE - off, total - pos);
		struct page *page;
		void *kbuf;

		page = read_mapping_page(inode->i_mapping, pg_idx, NULL);
		if (IS_ERR(page)) {
			ret = PTR_ERR(page);
			goto out;
		}
		kbuf = kmap_local_page(page);
		crc = crc32_le(crc, (const u8 *)kbuf + off, avail);
		kunmap_local(kbuf);
		put_page(page);
		pos += avail;
	}
	*out = crc;
out:
	if (put_inode)
		iput(inode);
	return ret;
}

/* ------------------------------------------------------------------ */
/* File layout builder                                                */
/* ------------------------------------------------------------------ */

static unsigned int simplefs_decimal_digits(unsigned int value)
{
	unsigned int digits = 1;

	while (value >= 10) {
		value /= 10;
		digits++;
	}
	return digits;
}

static int simplefs_build_file_layout(struct simplefs_sb_info *sbi)
{
	sector_t total = sbi->total_sectors;
	u32 M = sbi->file_size_sectors;
	u32 max_files;
	sector_t s = 0;
	unsigned int idx = 0;
	unsigned int i;
	unsigned int required_len;

	if (M == 0)
		return -EINVAL;
	max_files = (u32)div_u64(total, M) + 2;

	sbi->files = kvmalloc_array(max_files, sizeof(*sbi->files),
				    GFP_KERNEL | __GFP_ZERO);
	if (!sbi->files)
		return -ENOMEM;

	while (s + M <= total) {
		sector_t end = s + M;

		if ((sector_t)sbi->sb_first >= s &&
		    (sector_t)sbi->sb_first < end) {
			s = (sector_t)sbi->sb_first + 1;
			continue;
		}
		if ((sector_t)sbi->sb_second >= s &&
		    (sector_t)sbi->sb_second < end) {
			s = (sector_t)sbi->sb_second + 1;
			continue;
		}

		sbi->files[idx].start = s;
		sbi->files[idx].nsect = M;
		idx++;
		s += M;
	}

	sbi->file_count = idx;
	if (idx == 0) {
		kvfree(sbi->files);
		sbi->files = NULL;
		pr_err("device too small to host any file slot\n");
		return -ENOSPC;
	}

	required_len = strlen("file_") +
		       max_t(unsigned int, 4,
			     simplefs_decimal_digits(idx - 1));
	if (required_len > sbi->name_max) {
		kvfree(sbi->files);
		sbi->files = NULL;
		sbi->file_count = 0;
		pr_err("name_max=%u cannot represent file_%04u without truncation\n",
		       sbi->name_max, idx - 1);
		return -ENAMETOOLONG;
	}

	for (i = 0; i < idx; i++)
		snprintf(sbi->files[i].name, sizeof(sbi->files[i].name),
			 "file_%04u", i);
	return 0;
}

/* ------------------------------------------------------------------ */
/* fill_super                                                         */
/* ------------------------------------------------------------------ */

static int simplefs_check_params(void)
{
	if (param_sb_first == param_sb_second) {
		pr_err("sb_first (%u) and sb_second (%u) must differ\n",
		       param_sb_first, param_sb_second);
		return -EINVAL;
	}
	if (param_name_max < SIMPLEFS_NAME_MIN_CAP ||
	    param_name_max >= SIMPLEFS_NAME_MAX_CAP) {
		pr_err("name_max=%u out of range [%u,%u)\n", param_name_max,
		       SIMPLEFS_NAME_MIN_CAP, SIMPLEFS_NAME_MAX_CAP);
		return -EINVAL;
	}
	if (param_file_size_sectors < 1 ||
	    param_file_size_sectors > SIMPLEFS_M_MAX) {
		pr_err("file_size_sectors=%u out of range [1,%u]\n",
		       param_file_size_sectors, SIMPLEFS_M_MAX);
		return -EINVAL;
	}
	return 0;
}

static int simplefs_fill_super(struct super_block *sb, void *data, int silent)
{
	struct simplefs_sb_info *sbi;
	struct buffer_head *bh;
	struct simplefs_sb_disk *disk_sb;
	struct simplefs_sb_disk *valid_disk;
	enum simplefs_sb_state sb1_state = SIMPLEFS_SB_CORRUPT;
	enum simplefs_sb_state sb2_state = SIMPLEFS_SB_CORRUPT;
	sector_t total_sectors;
	u64 device_bytes;
	u32 sector_size;
	struct inode *root;
	int ret;

	ret = simplefs_check_params();
	if (ret)
		return ret;

	sector_size = bdev_logical_block_size(sb->s_bdev);
	if (sector_size < SIMPLEFS_SECTOR)
		sector_size = SIMPLEFS_SECTOR;
	if (!sb_set_blocksize(sb, sector_size)) {
		pr_err("failed to set block size to %u\n", sector_size);
		return -EINVAL;
	}

	sb->s_magic     = SIMPLEFS_MAGIC;
	sb->s_op        = &simplefs_super_ops;
	sb->s_maxbytes  = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;

	device_bytes = (u64)bdev_nr_sectors(sb->s_bdev) << SECTOR_SHIFT;
	if (!device_bytes || do_div(device_bytes, sector_size)) {
		pr_err("device size is not aligned to sector_size=%u\n",
		       sector_size);
		return -EINVAL;
	}
	total_sectors = device_bytes;
	if (total_sectors < 4) {
		pr_err("device too small (%llu sectors)\n",
		       (unsigned long long)total_sectors);
		return -EINVAL;
	}
	if (param_sb_first >= total_sectors ||
	    param_sb_second >= total_sectors) {
		pr_err("superblock offset beyond device size (%llu sectors)\n",
		       (unsigned long long)total_sectors);
		return -EINVAL;
	}

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;

	sbi->sb_first          = param_sb_first;
	sbi->sb_second         = param_sb_second;
	sbi->name_max          = param_name_max;
	sbi->file_size_sectors = param_file_size_sectors;
	sbi->sector_size       = sector_size;
	sbi->total_sectors     = total_sectors;
	init_rwsem(&sbi->op_sem);
	sb->s_fs_info          = sbi;

	valid_disk = kzalloc(sizeof(*valid_disk), GFP_KERNEL);
	if (!valid_disk) {
		ret = -ENOMEM;
		goto out_free_sbi;
	}

	bh = sb_bread(sb, sbi->sb_first);
	if (bh) {
		sb1_state = simplefs_classify_sb(bh->b_data, sbi->sector_size,
						 sbi->sector_size);
		if (sb1_state == SIMPLEFS_SB_VALID)
			memcpy(valid_disk, bh->b_data, sizeof(*valid_disk));
		brelse(bh);
	}
	bh = sb_bread(sb, sbi->sb_second);
	if (bh) {
		sb2_state = simplefs_classify_sb(bh->b_data, sbi->sector_size,
						 sbi->sector_size);
		if (sb1_state != SIMPLEFS_SB_VALID &&
		    sb2_state == SIMPLEFS_SB_VALID)
			memcpy(valid_disk, bh->b_data, sizeof(*valid_disk));
		brelse(bh);
	}

	if (sb1_state == SIMPLEFS_SB_BLANK &&
	    sb2_state == SIMPLEFS_SB_BLANK) {
		pr_info("blank superblocks at sectors %u/%u; formatting\n",
			sbi->sb_first, sbi->sb_second);
		ret = simplefs_build_file_layout(sbi);
		if (ret)
			goto out_free_disk;
		ret = simplefs_write_superblocks(sb);
		if (ret)
			goto out_free_files;
	} else if (sb1_state != SIMPLEFS_SB_VALID &&
		   sb2_state != SIMPLEFS_SB_VALID) {
		pr_err("both superblock copies are corrupted; refusing to format\n");
		ret = -EUCLEAN;
		goto out_free_disk;
	} else {
		disk_sb = valid_disk;

		if (le32_to_cpu(disk_sb->sb_first) != sbi->sb_first ||
		    le32_to_cpu(disk_sb->sb_second) != sbi->sb_second ||
		    le32_to_cpu(disk_sb->file_size_sectors) !=
				sbi->file_size_sectors ||
		    le32_to_cpu(disk_sb->name_max) != sbi->name_max ||
		    le32_to_cpu(disk_sb->sector_size) != sbi->sector_size) {
			pr_err("on-disk superblock does not match module params (sb_first=%u/%u sb_second=%u/%u M=%u/%u name_max=%u/%u sector_size=%u/%u)\n",
			       le32_to_cpu(disk_sb->sb_first), sbi->sb_first,
			       le32_to_cpu(disk_sb->sb_second), sbi->sb_second,
			       le32_to_cpu(disk_sb->file_size_sectors),
			       sbi->file_size_sectors,
			       le32_to_cpu(disk_sb->name_max), sbi->name_max,
			       le32_to_cpu(disk_sb->sector_size),
			       sbi->sector_size);
			ret = -EINVAL;
			goto out_free_disk;
		}

		ret = simplefs_build_file_layout(sbi);
		if (ret)
			goto out_free_disk;

		if (le32_to_cpu(disk_sb->file_count) != sbi->file_count ||
		    le64_to_cpu(disk_sb->total_sectors) != sbi->total_sectors) {
			pr_err("on-disk superblock layout mismatch (file_count=%u/%u total=%llu/%llu)\n",
			       le32_to_cpu(disk_sb->file_count),
			       sbi->file_count,
			       (unsigned long long)le64_to_cpu(disk_sb->total_sectors),
			       (unsigned long long)sbi->total_sectors);
			ret = -EINVAL;
			goto out_free_files;
		}

		if (sb1_state != SIMPLEFS_SB_VALID ||
		    sb2_state != SIMPLEFS_SB_VALID) {
			pr_warn("superblock copy %s is corrupted; repairing\n",
				sb1_state == SIMPLEFS_SB_VALID ?
				"secondary" : "primary");
			ret = simplefs_write_superblocks(sb);
			if (ret)
				goto out_free_files;
		}
	}

	kfree(valid_disk);
	valid_disk = NULL;

	root = simplefs_make_root_inode(sb);
	if (IS_ERR(root)) {
		ret = PTR_ERR(root);
		goto out_free_files;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		ret = -ENOMEM;
		goto out_free_files;
	}

	pr_info("mounted: %u files of %u sectors each (sector_size=%u sb_first=%u sb_second=%u name_max=%u total=%llu)\n",
		sbi->file_count, sbi->file_size_sectors, sbi->sector_size,
		sbi->sb_first, sbi->sb_second, sbi->name_max,
		(unsigned long long)sbi->total_sectors);
	return 0;

out_free_files:
	kvfree(sbi->files);
out_free_disk:
	kfree(valid_disk);
out_free_sbi:
	kfree(sbi);
	sb->s_fs_info = NULL;
	return ret;
}

/* ------------------------------------------------------------------ */
/* super ops                                                          */
/* ------------------------------------------------------------------ */

static int simplefs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct simplefs_sb_info *sbi = sb->s_fs_info;

	buf->f_type    = SIMPLEFS_MAGIC;
	buf->f_bsize   = sbi->sector_size;
	buf->f_blocks  = sbi->total_sectors;
	buf->f_bfree   = 0;
	buf->f_bavail  = 0;
	buf->f_files   = sbi->file_count;
	buf->f_ffree   = 0;
	buf->f_namelen = sbi->name_max;
	return 0;
}

static void simplefs_put_super(struct super_block *sb)
{
	struct simplefs_sb_info *sbi = sb->s_fs_info;

	if (sbi) {
		kvfree(sbi->files);
		kfree(sbi);
		sb->s_fs_info = NULL;
	}
}

const struct super_operations simplefs_super_ops = {
	.statfs      = simplefs_statfs,
	.put_super   = simplefs_put_super,
	.drop_inode  = generic_delete_inode,
};

/* ------------------------------------------------------------------ */
/* Mount / unmount                                                    */
/* ------------------------------------------------------------------ */

static struct dentry *simplefs_mount(struct file_system_type *fs_type,
				     int flags, const char *dev_name,
				     void *data)
{
	const char *dev = dev_name;

	if ((!dev || !dev[0] || !strcmp(dev, "none")) && device_path)
		dev = device_path;
	if (!dev || !dev[0]) {
		pr_err("no device: pass it via mount source or device= module param\n");
		return ERR_PTR(-EINVAL);
	}
	return mount_bdev(fs_type, flags, dev, data, simplefs_fill_super);
}

static struct file_system_type simplefs_type = {
	.owner    = THIS_MODULE,
	.name     = "simplefs",
	.mount    = simplefs_mount,
	.kill_sb  = kill_block_super,
	.fs_flags = FS_REQUIRES_DEV,
};

static int __init simplefs_init(void)
{
	int ret;

	ret = register_filesystem(&simplefs_type);
	if (ret) {
		pr_err("register_filesystem failed: %d\n", ret);
		return ret;
	}
	pr_info("registered\n");
	return 0;
}

static void __exit simplefs_exit(void)
{
	unregister_filesystem(&simplefs_type);
	pr_info("unregistered\n");
}

module_init(simplefs_init);
module_exit(simplefs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("SimpleFS");
MODULE_DESCRIPTION("SimpleFS: flat filesystem with two checksummed superblocks");
