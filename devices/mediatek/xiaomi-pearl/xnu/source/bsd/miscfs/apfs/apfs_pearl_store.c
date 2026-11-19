/* SPDX-License-Identifier: MIT
 * Pearl APFS archive persistence. The namespace remains read-only; only the
 * unshared extents of preallocated HakiosStore slot files can be written.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#if defined(YUKINO_EXPERIMENTAL_CLANG)
#include <kern/clock.h>
#endif
#include <libkern/libkern.h>
#include <miscfs/apfs/apfs.h>
#include <miscfs/apfs/apfs_store.h>
#include <miscfs/apfs/apfs_pearl_store.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/vnode_internal.h>

static LCK_GRP_DECLARE(pearl_store_lck_grp, "pearl.apfs.store");
static LCK_MTX_DECLARE(pearl_store_lock, &pearl_store_lck_grp);
static struct apfs_mount *pearl_store_mount;
/* Separate metadata cache: an archive scan must not hold the root volume lock. */
static struct apfs_nx pearl_store_nx;
static struct apfs_vol pearl_store_vol;
static struct apfs_store pearl_store;
static struct apfs_store_write pearl_store_write;
static bool pearl_store_ready, pearl_store_writable, pearl_store_device_open;
static uint64_t pearl_store_serial, pearl_store_token;
static pid_t pearl_store_owner, pearl_var_saver;
static int pearl_var_save_state;
static uint64_t pearl_var_save_epoch, pearl_var_commit_epoch, pearl_write_save_epoch;

static int
pearl_store_flush(void)
{
	if (pearl_store_mount == NULL) {
		return ENXIO;
	}
	return VNOP_IOCTL(pearl_store_mount->am_devvp, DKIOCSYNCHRONIZECACHE,
	    NULL, FWRITE, vfs_context_kernel());
}

void
apfs_pearl_store_bind(struct apfs_mount *am)
{
	const char *why = NULL;
	uint32_t actual_writable = 0;
	int error = ENOENT;

	if ((vfs_flags(am->am_mp) & MNT_ROOTFS) == 0) {
		return;
	}
	lck_mtx_lock(&pearl_store_lock);
	if (pearl_store_mount != NULL) {
		lck_mtx_unlock(&pearl_store_lock);
		return;
	}
	pearl_store_mount = am;
	error = apfs_nx_open(&pearl_store_nx, &am->am_nx.dev);
	if (error == 0) {
		error = ENOENT;
		for (uint32_t i = 0; i < APFS_NX_MAX_FILE_SYSTEMS; i++) {
			if (pearl_store_nx.fs_oid[i] == 0) {
				continue;
			}
			int e = apfs_vol_open(&pearl_store_nx, i, &pearl_store_vol);
			if (e != 0) {
				error = e;
				break;
			}
			if (strcmp(pearl_store_vol.name, APFS_STORE_VOLNAME) != 0) {
				continue;
			}
			error = apfs_store_open(&pearl_store_vol, &pearl_store, &why);
			break;
		}
	}
	if (error == 0) {
		pearl_store_ready = true;
		int e = VNOP_IOCTL(am->am_devvp, DKIOCISWRITABLE,
		    (caddr_t)&actual_writable, FREAD, vfs_context_kernel());
		if (e == 0 && actual_writable && am->am_nx.dev.write != NULL &&
		    apfs_store_writable(&pearl_store, &why) == 0) {
			e = VNOP_OPEN(am->am_devvp, FREAD | FWRITE, vfs_context_kernel());
			if (e == 0) {
				pearl_store_device_open = true;
				pearl_store_writable = (pearl_store_flush() == 0);
			}
		}
		printf("apfs: store %s volume %u, two %llu MiB slots, %s\n",
		    APFS_STORE_VOLNAME, pearl_store_vol.index,
		    (unsigned long long)(pearl_store.slot_bytes >> 20),
		    pearl_store_writable ? "persistent writes enabled" : "read-only device/store");
	} else {
		printf("apfs: persistent store unavailable: error %d%s%s\n", error,
		    why != NULL ? ": " : "", why != NULL ? why : "");
		apfs_nx_close(&pearl_store_nx);
		bzero(&pearl_store_nx, sizeof(pearl_store_nx));
	}
	lck_mtx_unlock(&pearl_store_lock);
}

void
apfs_pearl_store_unbind(struct apfs_mount *am)
{
	lck_mtx_lock(&pearl_store_lock);
	if (pearl_store_mount == am) {
		pearl_store_write.open = false;
		pearl_store_token = 0;
		pearl_store_owner = pearl_var_saver = 0;
		pearl_var_save_state = PEARL_APFS_VAR_SAVE_NONE;
		wakeup(&pearl_var_save_state);
		if (pearl_store_device_open) {
			(void)VNOP_CLOSE(am->am_devvp, FREAD | FWRITE, vfs_context_kernel());
		}
		if (pearl_store_ready) {
			apfs_nx_close(&pearl_store_nx);
		}
		bzero(&pearl_store_nx, sizeof(pearl_store_nx));
		bzero(&pearl_store_vol, sizeof(pearl_store_vol));
		bzero(&pearl_store, sizeof(pearl_store));
		bzero(&pearl_store_write, sizeof(pearl_store_write));
		pearl_store_ready = pearl_store_writable = pearl_store_device_open = false;
		pearl_store_mount = NULL;
	}
	lck_mtx_unlock(&pearl_store_lock);
}

static int
sysctl_pearl_apfs_store SYSCTL_HANDLER_ARGS
{
	struct pearl_apfs_store_request input;
	struct pearl_apfs_store_reply output;
	struct apfs_store_head head;
	uint8_t *scratch = NULL;
	int error = 0;

	bzero(&input, sizeof(input));
	bzero(&output, sizeof(output));
	bzero(&head, sizeof(head));
	input.version = PEARL_APFS_STORE_VERSION;
	input.command = PEARL_APFS_STORE_INFO;
	output.version = PEARL_APFS_STORE_VERSION;
	output.slot = -1;
	if (req->newptr != USER_ADDR_NULL) {
		if (kauth_cred_getuid(kauth_cred_get()) != 0) {
			return EPERM;
		}
		if (req->newlen < sizeof(input)) {
			return EINVAL;
		}
		error = SYSCTL_IN(req, &input, sizeof(input));
		if (error != 0) {
			return error;
		}
		if (input.version != PEARL_APFS_STORE_VERSION ||
		    input.command < PEARL_APFS_STORE_INFO || input.command > PEARL_APFS_STORE_ABORT ||
		    input.length > PEARL_APFS_STORE_MAX_CHUNK ||
		    req->newlen != sizeof(input) +
		    (input.command == PEARL_APFS_STORE_PUT ? input.length : 0)) {
			return EINVAL;
		}
	}
	if (input.command >= PEARL_APFS_STORE_BEGIN &&
	    (req->oldptr == USER_ADDR_NULL || req->oldlen < sizeof(output))) {
		/* A mutation must not happen if its token/result cannot be returned. */
		return ENOMEM;
	}
	if (input.command == PEARL_APFS_STORE_READ &&
	    (req->oldptr == USER_ADDR_NULL || req->oldlen < sizeof(output) + input.length)) {
		return ENOMEM;
	}
	if (input.command != PEARL_APFS_STORE_INFO && input.command != PEARL_APFS_STORE_ABORT) {
		scratch = kalloc_data(PEARL_APFS_STORE_MAX_CHUNK, Z_WAITOK);
		if (scratch == NULL) {
			return ENOMEM;
		}
	}
	if (input.command == PEARL_APFS_STORE_PUT && input.length != 0) {
		error = SYSCTL_IN(req, scratch, input.length);
		if (error != 0) {
			goto done;
		}
	}
	lck_mtx_lock(&pearl_store_lock);
	if (pearl_store_ready) {
		output.flags |= PEARL_APFS_STORE_PRESENT;
		output.slot_bytes = pearl_store.slot_bytes;
		output.payload_max = pearl_store.payload_max;
	}
	if (pearl_store_writable) {
		output.flags |= PEARL_APFS_STORE_WRITABLE;
	}
	if (input.command != PEARL_APFS_STORE_INFO && !pearl_store_ready) {
		error = ENXIO;
		goto unlock;
	}
	if (input.command >= PEARL_APFS_STORE_BEGIN && !pearl_store_writable) {
		error = EROFS;
		goto unlock;
	}
	switch (input.command) {
	case PEARL_APFS_STORE_INFO:
		break;
	case PEARL_APFS_STORE_NEWEST:
		error = apfs_store_latest(&pearl_store, scratch, PEARL_APFS_STORE_MAX_CHUNK,
		    &head, &output.slot);
		if (error == 0) {
			output.generation = head.generation;
			output.bytes = head.bytes;
			output.checksum = head.sum;
		}
		break;
	case PEARL_APFS_STORE_READ:
		error = apfs_store_head(&pearl_store, input.slot, &head);
		if (error != 0) {
			break;
		}
		if (input.token != head.generation ||
		    (pearl_store_write.open && input.slot == pearl_store_write.slot)) {
			error = EAGAIN;
			break;
		}
		if (input.offset > head.bytes || input.length > head.bytes - input.offset) {
			error = EINVAL;
			break;
		}
		if (input.length != 0) {
			error = apfs_store_read(&pearl_store, input.slot, input.offset, scratch, input.length);
		}
		output.slot = input.slot;
		output.length = error == 0 ? input.length : 0;
		output.generation = head.generation;
		output.bytes = head.bytes;
		output.checksum = head.sum;
		break;
	case PEARL_APFS_STORE_BEGIN:
		if (pearl_store_write.open) {
			error = EBUSY;
			break;
		}
		error = apfs_store_begin(&pearl_store, scratch, PEARL_APFS_STORE_MAX_CHUNK,
		    &pearl_store_write);
		if (error == 0) {
			/* Persist the invalid header before any new payload is written. */
			error = pearl_store_flush();
		}
		if (error == 0) {
			if (++pearl_store_serial == 0) {
				++pearl_store_serial;
			}
			pearl_store_token = pearl_store_serial;
			pearl_store_owner = proc_selfpid();
			pearl_write_save_epoch = pearl_var_save_state == PEARL_APFS_VAR_SAVE_WANTED &&
			    pearl_store_owner == pearl_var_saver ? pearl_var_save_epoch : 0;
		} else {
			pearl_store_write.open = false;
		}
		break;
	case PEARL_APFS_STORE_PUT:
	case PEARL_APFS_STORE_COMMIT:
	case PEARL_APFS_STORE_ABORT:
		if (!pearl_store_write.open || input.token != pearl_store_token) {
			error = ESTALE;
			break;
		}
		if (input.command == PEARL_APFS_STORE_ABORT) {
			pearl_store_write.open = false;
			pearl_store_token = 0;
			pearl_store_owner = 0;
			break;
		}
		if (proc_selfpid() != pearl_store_owner) {
			error = EPERM;
			break;
		}
		if (input.command == PEARL_APFS_STORE_PUT) {
			if (input.offset != pearl_store_write.at) {
				error = EINVAL;
			} else {
				error = apfs_store_put(&pearl_store_write, scratch, input.length);
			}
		} else {
			error = pearl_store_flush();
			if (error == 0) {
				error = apfs_store_commit(&pearl_store_write, input.seconds, input.note);
			}
			if (error == 0) {
				error = pearl_store_flush();
			}
			if (error == 0 && pearl_write_save_epoch != 0) {
				pearl_var_commit_epoch = pearl_write_save_epoch;
			}
		}
		if (error != 0 || input.command == PEARL_APFS_STORE_COMMIT) {
			pearl_store_write.open = false;
			pearl_store_token = 0;
			pearl_store_owner = 0;
		}
		/* The committed generation/length remain visible in this reply. */
		output.slot = pearl_store_write.slot;
		output.generation = pearl_store_write.generation;
		output.bytes = pearl_store_write.at;
		output.checksum = pearl_store_write.sum;
		break;
	}
	if (pearl_store_write.open) {
		output.flags |= PEARL_APFS_STORE_ACTIVE;
		if (input.command == PEARL_APFS_STORE_INFO || input.command == PEARL_APFS_STORE_BEGIN ||
		    input.command == PEARL_APFS_STORE_PUT) {
			output.slot = pearl_store_write.slot;
			output.generation = pearl_store_write.generation;
			output.bytes = pearl_store_write.at;
			output.checksum = pearl_store_write.sum;
			output.token = pearl_store_token;
		}
	}
unlock:
	lck_mtx_unlock(&pearl_store_lock);
	if (error == 0) {
		error = SYSCTL_OUT(req, &output, sizeof(output));
		if (error == 0 && output.length != 0) {
			error = SYSCTL_OUT(req, scratch, output.length);
		}
	}
done:
	if (scratch != NULL) {
		kfree_data(scratch, PEARL_APFS_STORE_MAX_CHUNK);
	}
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, pearl_apfs_store, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_pearl_apfs_store, "S,pearl_apfs_store_reply", "Preallocated APFS archive slots");

static int
sysctl_pearl_var_saver SYSCTL_HANDLER_ARGS
{
	int value, error;
	lck_mtx_lock(&pearl_store_lock);
	value = pearl_var_saver;
	lck_mtx_unlock(&pearl_store_lock);
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0 ||
	    (value != 0 && value != proc_selfpid())) {
		return EPERM;
	}
	lck_mtx_lock(&pearl_store_lock);
	if (!pearl_store_ready || !pearl_store_writable) {
		error = EROFS;
	} else if (pearl_var_save_state == PEARL_APFS_VAR_SAVE_WANTED) {
		error = EBUSY;
	} else {
		pearl_var_saver = value;
		pearl_var_save_state = value == 0 ? PEARL_APFS_VAR_SAVE_NONE : PEARL_APFS_VAR_SAVE_IDLE;
		pearl_var_commit_epoch = 0;
		wakeup(&pearl_var_save_state);
	}
	lck_mtx_unlock(&pearl_store_lock);
	return error;
}

static int
sysctl_pearl_var_save SYSCTL_HANDLER_ARGS
{
	int value, error;
#if defined(YUKINO_EXPERIMENTAL_CLANG)
	/* Observe all startup polls, including those after the helper's two
	 * traced sleeps. Logging stays outside the archive metadata lock. */
	static unsigned poll_reports;
	bool trace = req->newptr == USER_ADDR_NULL &&
	    __atomic_fetch_add(&poll_reports, 1, __ATOMIC_RELAXED) < 16;
	if (trace) {
		printf("PearlVarKernel: state query start pid=%d ticks=%llu\n",
		    proc_selfpid(), (unsigned long long)mach_absolute_time());
	}
#endif
	lck_mtx_lock(&pearl_store_lock);
	value = pearl_var_save_state;
	lck_mtx_unlock(&pearl_store_lock);
	error = sysctl_handle_int(oidp, &value, 0, req);
#if defined(YUKINO_EXPERIMENTAL_CLANG)
	if (trace) {
		printf("PearlVarKernel: state query complete pid=%d state=%d error=%d ticks=%llu\n",
		    proc_selfpid(), value, error, (unsigned long long)mach_absolute_time());
	}
#endif
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	lck_mtx_lock(&pearl_store_lock);
	if (kauth_cred_getuid(kauth_cred_get()) != 0 || proc_selfpid() != pearl_var_saver) {
		error = EPERM;
	} else if (pearl_var_save_state != PEARL_APFS_VAR_SAVE_WANTED ||
	    (value != PEARL_APFS_VAR_SAVE_DONE && value != PEARL_APFS_VAR_SAVE_FAILED)) {
		error = EINVAL;
	} else if (value == PEARL_APFS_VAR_SAVE_DONE &&
	    pearl_var_commit_epoch != pearl_var_save_epoch) {
		error = EINVAL; /* An acknowledgment requires this saver's completed new save. */
	} else {
		pearl_var_save_state = value;
		wakeup(&pearl_var_save_state);
	}
	lck_mtx_unlock(&pearl_store_lock);
	return error;
}

int
apfs_pearl_store_request_save(void)
{
	int error = 0;
	struct timespec timeout = { .tv_sec = 1, .tv_nsec = 0 };
	lck_mtx_lock(&pearl_store_lock);
	if (!pearl_store_ready || !pearl_store_writable || pearl_var_saver == 0) {
		error = ENXIO;
		goto done;
	}
	if (++pearl_var_save_epoch == 0) {
		++pearl_var_save_epoch;
	}
	pearl_var_save_state = PEARL_APFS_VAR_SAVE_WANTED;
	for (unsigned int i = 0; i < 30 && pearl_var_save_state == PEARL_APFS_VAR_SAVE_WANTED; i++) {
		(void)msleep(&pearl_var_save_state, &pearl_store_lock, PWAIT, "apfs_var_save", &timeout);
	}
	if (pearl_var_save_state != PEARL_APFS_VAR_SAVE_DONE) {
		error = pearl_var_save_state == PEARL_APFS_VAR_SAVE_FAILED ? EIO : ETIMEDOUT;
	}
	pearl_var_save_state = pearl_var_saver == 0 ? PEARL_APFS_VAR_SAVE_NONE : PEARL_APFS_VAR_SAVE_IDLE;
done:
	lck_mtx_unlock(&pearl_store_lock);
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, pearl_apfs_var_saver, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_pearl_var_saver, "I", "Archive saver PID (register self, zero to unregister)");
SYSCTL_PROC(_kern, OID_AUTO, pearl_apfs_var_save, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_pearl_var_save, "I", "Bounded shutdown archive save request and acknowledgment");
