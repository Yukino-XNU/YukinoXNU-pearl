/* SPDX-License-Identifier: MIT
 * Exercise the actual kernel APFS parser/store on a regular-file block device.
 * The caller supplies a disposable COPY of an APFS container with both volumes.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "apfs_lib.h"
#include "apfs_write.h"
#include "apfs_store.h"
#include "apfs_pearl_store.h"

_Static_assert(sizeof(struct pearl_apfs_store_request) == 48, "store request ABI");
_Static_assert(sizeof(struct pearl_apfs_store_reply) == 64, "store reply ABI");

struct device {
	int fd, fail_reads, fail_writes, lie;
	uint64_t bytes, writes;
};
static struct device disk;
static struct apfs_nx nx;
static struct apfs_vol root, vol;
static struct apfs_store st;
static unsigned checks;

static void
check(int condition, const char *what)
{
	checks++;
	if (!condition) {
		fprintf(stderr, "FAIL %s (errno=%d)\n", what, errno);
		exit(1);
	}
}

static int
read_disk(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct device *d = ctx;
	if (d->fail_reads || off > d->bytes || len > d->bytes - off) return EIO;
	if (d->lie) { memset(buf, 0, len); return 0; }
	return pread(d->fd, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static int
write_disk(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct device *d = ctx;
	d->writes++;
	if (d->fail_writes || off > d->bytes || len > d->bytes - off || off % 4096 || len % 4096) return EIO;
	return pwrite(d->fd, buf, len, (off_t)off) == (ssize_t)len ? 0 : EIO;
}

static void
open_container(int writable)
{
	struct apfs_dev dev = { .ctx = &disk, .size = disk.bytes,
	    .read = read_disk, .read_data = read_disk, .write = writable ? write_disk : NULL };
	const char *why = NULL;
	struct apfs_inode ino;
	check(apfs_nx_open(&nx, &dev) == 0, "container mount");
	check(apfs_vol_open(&nx, 0, &root) == 0, "system volume 0");
	check(apfs_inode_get(&root, APFS_ROOT_DIR_INO_NUM, &ino) == 0 && S_ISDIR(ino.mode), "system root inode");
	check(apfs_vol_open(&nx, 1, &vol) == 0, "store volume 1");
	check(apfs_store_open(&vol, &st, &why) == 0, "APFS-owned slot lookup");
	check(apfs_store_writable(&st, &why) == (writable ? 0 : EROFS), "device write capability gate");
}

static void
reopen(void)
{
	check(fdatasync(disk.fd) == 0, "regular-file persistence boundary");
	apfs_nx_close(&nx);
	open_container(1);
}

static int
latest(uint64_t generation, const uint8_t *data, size_t len)
{
	uint8_t scratch[4096], out[32768];
	struct apfs_store_head h;
	int slot = -1;
	check(apfs_store_latest(&st, scratch, sizeof(scratch), &h, &slot) == 0, "validated latest archive");
	check(h.generation == generation && h.bytes == len, "generation and payload size");
	check(apfs_store_read(&st, slot, 0, out, len) == 0 && memcmp(out, data, len) == 0, "payload after reopen");
	return slot;
}

int
main(int argc, char **argv)
{
	struct stat info;
	struct apfs_store_head h;
	struct apfs_store_write w;
	struct apfs_write_report report;
	struct apfs_store wrong;
	uint8_t first[16397], second[24589], scratch[4096];
	const char *why = NULL;
	uint64_t initial_generation = 0, writes;
	int slot = -1, error;
	check(argc == 2, "disposable image argument");
	disk.fd = open(argv[1], O_RDWR);
	check(disk.fd >= 0 && fstat(disk.fd, &info) == 0 && S_ISREG(info.st_mode), "regular file only");
	disk.bytes = (uint64_t)info.st_size;
	open_container(1);
	check(apfs_store_open(&root, &wrong, &why) == ENOENT, "system volume is not a store");
	error = apfs_store_latest(&st, scratch, sizeof(scratch), &h, &slot);
	check(error == 0 || error == ENOENT, "initial save or empty store");
	if (error == 0) initial_generation = h.generation;
	for (size_t i = 0; i < sizeof(first); i++) first[i] = (uint8_t)(i * 31 + 7);
	for (size_t i = 0; i < sizeof(second); i++) second[i] = (uint8_t)(i * 47 + 3);
	check(apfs_store_save(&st, first, sizeof(first), 100, 1, scratch, sizeof(scratch), &w) == 0, "first unaligned save");
	reopen();
	latest(initial_generation + 1, first, sizeof(first));
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == 0, "begin interrupted save");
	check(apfs_store_put(&w, second, 4097) == 0, "partial new slot");
	reopen();
	latest(initial_generation + 1, first, sizeof(first));
	check(apfs_store_save(&st, second, sizeof(second), 101, 2, scratch, sizeof(scratch), &w) == 0, "second complete save");
	reopen();
	slot = latest(initial_generation + 2, second, sizeof(second));
	uint8_t bad = second[0] ^ 0x80;
	check(apfs_write_in_place(&vol, st.slot_id[slot], APFS_STORE_PAYLOAD, &bad, 1, &report) == 0, "corrupt newest payload only");
	reopen();
	latest(initial_generation + 1, first, sizeof(first));
	check(apfs_write_in_place(&vol, st.slot_id[slot], APFS_STORE_PAYLOAD, second, 1, &report) == 0, "restore corruption fixture");
	reopen();
	latest(initial_generation + 2, second, sizeof(second));
	writes = disk.writes;
	disk.fail_reads = 1;
	check(apfs_store_latest(&st, scratch, sizeof(scratch), &h, &slot) == EIO, "read error is not empty store");
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == EIO && disk.writes == writes, "read failure cannot start overwrite");
	disk.fail_reads = 0;
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == 0, "begin write failure fixture");
	disk.fail_writes = 1;
	check(apfs_store_put(&w, first, sizeof(first)) == EIO, "physical write failure propagates");
	disk.fail_writes = 0;
	reopen();
	latest(initial_generation + 2, second, sizeof(second));
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == 0, "begin lying device fixture");
	disk.lie = 1;
	check(apfs_store_put(&w, first, sizeof(first)) == EIO, "write readback verifies real bytes");
	disk.lie = 0;
	reopen();
	latest(initial_generation + 2, second, sizeof(second));
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == 0, "begin capacity fixture");
	writes = disk.writes;
	check(apfs_store_put(&w, first, (size_t)st.payload_max + 1) == ENOSPC && disk.writes == writes, "overflow refuses before device write");
	apfs_nx_close(&nx);
	open_container(0);
	writes = disk.writes;
	check(apfs_store_begin(&st, scratch, sizeof(scratch), &w) == EROFS && disk.writes == writes, "read-only adapter cannot mutate slots");
	apfs_nx_close(&nx);
	check(close(disk.fd) == 0, "device close");
	printf("PASS %u APFS kernel-library checks: two volumes, persistence, interrupted/corrupt saves, I/O failures, bounds and read-only gate\n", checks);
	return 0;
}
