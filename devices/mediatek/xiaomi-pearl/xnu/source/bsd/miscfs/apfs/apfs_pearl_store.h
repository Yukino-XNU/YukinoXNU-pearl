/* SPDX-License-Identifier: MIT
 * Pearl bounded persistence ABI. This is an archive store, not APFS metadata RW.
 */
#ifndef PEARL_APFS_STORE_H
#define PEARL_APFS_STORE_H
#ifdef KERNEL
#include <sys/types.h>
#else
#include <stdint.h>
#endif

#define PEARL_APFS_STORE_SYSCTL "kern.pearl_apfs_store"
#define PEARL_APFS_STORE_VERSION 1
#define PEARL_APFS_STORE_MAX_CHUNK 65536
#define PEARL_APFS_STORE_PRESENT 1U
#define PEARL_APFS_STORE_WRITABLE 2U
#define PEARL_APFS_STORE_ACTIVE 4U
#define PEARL_APFS_VAR_SAVER_SYSCTL "kern.pearl_apfs_var_saver"
#define PEARL_APFS_VAR_SAVE_SYSCTL "kern.pearl_apfs_var_save"
#define PEARL_APFS_VAR_SAVE_NONE 0
#define PEARL_APFS_VAR_SAVE_IDLE 1
#define PEARL_APFS_VAR_SAVE_WANTED 2
#define PEARL_APFS_VAR_SAVE_DONE 3
#define PEARL_APFS_VAR_SAVE_FAILED 4

enum pearl_apfs_store_command {
	PEARL_APFS_STORE_INFO = 1,
	PEARL_APFS_STORE_NEWEST = 2,
	PEARL_APFS_STORE_READ = 3,
	PEARL_APFS_STORE_BEGIN = 4,
	PEARL_APFS_STORE_PUT = 5,
	PEARL_APFS_STORE_COMMIT = 6,
	PEARL_APFS_STORE_ABORT = 7
};

/* sysctl new data: this header, then length bytes for PUT only. */
struct pearl_apfs_store_request {
	uint32_t version;
	uint32_t command;
	int32_t slot;
	uint32_t length;
	uint64_t offset;
	uint64_t token;
	uint64_t seconds;
	uint64_t note;
};

/* sysctl old data: this header, then length bytes for READ only.
 * NEWEST verifies both header and payload checksums; ENOENT means no valid save.
 * READ offset is relative to the archive payload, not the slot header; token
 * must equal the generation returned by NEWEST (EAGAIN if it changed).
 * BEGIN returns a token. PUT must present that token and the exact next offset.
 * COMMIT flushes payload, publishes the header, then flushes the header.
 * PUT and COMMIT errors invalidate the session; the previous slot stays valid.
 */
struct pearl_apfs_store_reply {
	uint32_t version;
	uint32_t flags;
	int32_t slot;
	uint32_t length;
	uint64_t slot_bytes;
	uint64_t payload_max;
	uint64_t generation;
	uint64_t bytes;
	uint64_t checksum;
	uint64_t token;
};

#ifdef KERNEL
struct apfs_mount;
void apfs_pearl_store_bind(struct apfs_mount *am);
void apfs_pearl_store_unbind(struct apfs_mount *am);
/* Called before shutdown terminates user processes; waits at most 30 seconds. */
int apfs_pearl_store_request_save(void);
#endif
#endif
