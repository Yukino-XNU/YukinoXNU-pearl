/* Execute the production client against a bounded sysctl fixture, not a disk. */
#include "var.h"
#include "apfs_pearl_store.h"
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned char data[2][4U << 20];
static uint64_t lengths[2], generations[2], next, token;
static bool valid[2], active, absent, commit_failure, bad_version;
static int target, current = -1, put_failure, read_failure, newest_failure;
static uint64_t budget = PV_MAX_PAYLOAD;
static unsigned largest_chunk, aborts, commits, done_acks, failed_acks;
static int saver_pid, save_state, watched_pid;
static bool begin_after_wanted, committed_after_wanted;
static int committed_pid;

int pv_sysctl(const char *name, void *old, size_t *old_size, const void *new_value, size_t new_size)
{
    if (!strcmp(name, PV_SAVER_SYSCTL)) {
        assert(new_value && new_size == sizeof(int));
        int pid = *(const int *)new_value;
        assert(pid == 0 || pid == getpid());
        saver_pid = pid;
        if (pid) { watched_pid = pid; save_state = PV_SAVE_WANTED; begin_after_wanted = false; committed_after_wanted = false; }
        return 0;
    }
    if (!strcmp(name, PV_SAVE_SYSCTL)) {
        if (new_value) {
            assert(saver_pid == getpid() && new_size == sizeof(int));
            int state = *(const int *)new_value;
            assert(state == PV_SAVE_DONE || state == PV_SAVE_FAILED);
            if (state == PV_SAVE_DONE) {
                assert(committed_after_wanted && committed_pid == saver_pid);
                ++done_acks;
            } else { assert(begin_after_wanted); ++failed_acks; }
            save_state = PV_SAVE_IDLE;
            raise(SIGTERM);
        } else {
            assert(old && old_size && *old_size == sizeof(int));
            memcpy(old, &save_state, sizeof(save_state));
        }
        return 0;
    }
    assert(!strcmp(name, PEARL_APFS_STORE_SYSCTL));
    assert(new_size >= sizeof(struct pearl_apfs_store_request));
    const struct pearl_apfs_store_request *request = new_value;
    assert(request->version == 1);
    struct pearl_apfs_store_reply reply = {.version = bad_version ? 2 : 1,
        .flags = absent ? 0 : PEARL_APFS_STORE_PRESENT | PEARL_APFS_STORE_WRITABLE,
        .slot_bytes = 256ULL << 20, .payload_max = budget, .slot = -1};
    size_t response_size = sizeof(reply);
    if (request->command == PEARL_APFS_STORE_INFO) { }
    else if (request->command == PEARL_APFS_STORE_NEWEST) {
        if (newest_failure) { errno = newest_failure; return -1; }
        if (current < 0 || !valid[current]) { errno = ENOENT; return -1; }
        reply.slot = current; reply.generation = generations[current]; reply.bytes = lengths[current];
    } else if (request->command == PEARL_APFS_STORE_READ) {
        assert(request->length && request->length <= PV_CHUNK);
        if (read_failure) { errno = read_failure; return -1; }
        assert(request->slot >= 0 && request->slot < 2);
        int slot = request->slot;
        if (!valid[slot] || request->token != generations[slot]) { errno = EAGAIN; return -1; }
        assert(request->offset <= lengths[slot] && request->length <= lengths[slot] - request->offset);
        reply.slot = slot; reply.generation = generations[slot]; reply.bytes = lengths[slot]; reply.length = request->length;
        response_size += request->length;
        assert(*old_size >= response_size);
        memcpy((char *)old + sizeof(reply), data[slot] + request->offset, request->length);
    } else if (request->command == PEARL_APFS_STORE_BEGIN) {
        assert(!active);
        active = true; target = current < 0 ? 0 : 1 - current; valid[target] = false; next = 0;
        generations[target] = current < 0 ? 1 : generations[current] + 1; token = generations[target] + 900;
        reply.slot = target; reply.generation = generations[target]; reply.token = token;
        if (saver_pid) assert(saver_pid == getpid());
        begin_after_wanted = saver_pid && save_state == PV_SAVE_WANTED;
    } else if (request->command == PEARL_APFS_STORE_PUT) {
        assert(active && request->token == token && request->offset == next);
        assert(request->length && request->length <= PV_CHUNK && new_size == sizeof(*request) + request->length);
        if (request->length > largest_chunk) largest_chunk = request->length;
        if (put_failure && --put_failure == 0) { active = false; errno = EIO; return -1; }
        assert(next + request->length <= sizeof(data[0]) && next + request->length <= budget);
        memcpy(data[target] + next, (const char *)new_value + sizeof(*request), request->length);
        next += request->length; reply.bytes = next;
    } else if (request->command == PEARL_APFS_STORE_COMMIT) {
        assert(active && request->token == token);
        active = false;
        if (commit_failure) { errno = EIO; return -1; }
        lengths[target] = next; valid[target] = true; current = target; ++commits;
        committed_after_wanted = begin_after_wanted; committed_pid = getpid();
        reply.slot = target; reply.generation = generations[target]; reply.bytes = next;
    } else if (request->command == PEARL_APFS_STORE_ABORT) {
        ++aborts; active = false;
    } else abort();
    assert(old && old_size && *old_size >= response_size);
    memcpy(old, &reply, sizeof(reply)); *old_size = response_size;
    return 0;
}

static void marker_path(char *out, size_t size, const char *root)
{ assert(snprintf(out, size, "%s/keep-until-validated", root) > 0); }
static void make_marker(const char *root)
{
    char path[PV_MAX_PATH]; marker_path(path, sizeof(path), root);
    FILE *file = fopen(path, "w"); assert(file); assert(fputs("retain", file) >= 0); assert(!fclose(file));
}
static bool marker_exists(const char *root)
{ char path[PV_MAX_PATH]; marker_path(path, sizeof(path), root); return !access(path, F_OK); }

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *source = argv[1], *destination = argv[2];
    struct pv_stats stats;
    make_marker(destination);
    assert(pv_store_restore(destination, &stats) == 1 && marker_exists(destination));
    absent = true;
    assert(pv_store_restore(destination, &stats) < 0 && errno == ENODEV && marker_exists(destination));
    absent = false;
    newest_failure = EIO;
    assert(pv_store_restore(destination, &stats) < 0 && errno == EIO && marker_exists(destination));
    newest_failure = 0;
    assert(!pv_store_save(source, &stats) && commits == 1 && largest_chunk == PV_CHUNK);
    int saved_slot = current;
    uint64_t saved_generation = generations[current], saved_length = lengths[current];
    put_failure = 2;
    assert(pv_store_save(source, &stats) < 0 && current == saved_slot && generations[current] == saved_generation);
    commit_failure = true;
    assert(pv_store_save(source, &stats) < 0 && current == saved_slot && lengths[current] == saved_length);
    commit_failure = false;
    budget = 4096;
    assert(pv_store_save(source, &stats) < 0 && current == saved_slot && !active);
    budget = PV_MAX_PAYLOAD;
    assert(aborts >= 3);
    read_failure = EAGAIN;
    assert(pv_store_restore(destination, &stats) < 0 && marker_exists(destination));
    read_failure = EIO;
    assert(pv_store_restore(destination, &stats) < 0 && marker_exists(destination));
    read_failure = 0;
    data[current][48] ^= 1;
    assert(pv_store_restore(destination, &stats) < 0 && marker_exists(destination));
    data[current][48] ^= 1;
    bad_version = true;
    assert(pv_store_restore(destination, &stats) < 0 && errno == EPROTO && marker_exists(destination));
    bad_version = false;
    assert(!pv_store_restore(destination, &stats) && !marker_exists(destination));
    assert(!pv_watch_root(source, 60) && saver_pid == 0 && watched_pid == getpid() && done_acks == 1);
    put_failure = 2;
    assert(!pv_watch_root(source, 60) && saver_pid == 0 && failed_acks == 1);
    puts("production store/watch client: chunks/tokens, empty vs I/O, stale generation, abort/commit failure, SHA preflight, same-PID DONE/FAILED/SIGTERM passed");
    return 0;
}
