#pragma once
#include <lk/block.h>
/* Bounded read-only file extraction. No journal replay, allocation, symlinks,
 * mount, or write callback. The caller serializes this context. */
struct lk_ext4_io {
    void *context;
    lk_u64 bytes;
    int (*read)(void *,lk_u64,unsigned,void *);
};
struct lk_ext4 {
    struct lk_ext4_io io;
    lk_u64 blocks;
    unsigned block_size,inodes,inodes_per_group,groups,inode_size,desc_size;
    unsigned first_data,incompat,metadata_csum,checksum_seed,needs_recovery;
    unsigned char scratch[4096];
};
int lk_ext4_open(struct lk_ext4 *,const struct lk_ext4_io *);
/* Path must be absolute, <=8 components, each <=255 bytes. Directories are
 * bounded to 1MiB and output to 64KiB. On failure used remains zero. */
int lk_ext4_file(struct lk_ext4 *,const char *,void *,unsigned,unsigned *used);
/* Extended read-only file/dir helpers for modem NVRAM (up to 4 MiB, zero-byte
 * and sparse files permitted). */
#define LK_EXT4_FILE_SIZED_MAX (4U * 1024U * 1024U)
int lk_ext4_file_sized(struct lk_ext4 *,const char *,void *,unsigned,unsigned *used);
int lk_ext4_stat(struct lk_ext4 *,const char *,unsigned *is_dir,unsigned *size);
int lk_ext4_list_dir(struct lk_ext4 *,const char *,char names[][64],unsigned max_entries,unsigned *count);
