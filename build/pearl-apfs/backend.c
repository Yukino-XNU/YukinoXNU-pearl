#include "var.h"
#include "apfs_pearl_store.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(sizeof(struct pearl_apfs_store_request) == 48, "store request ABI");
_Static_assert(sizeof(struct pearl_apfs_store_reply) == 64, "store reply ABI");
_Static_assert(PV_CHUNK == PEARL_APFS_STORE_MAX_CHUNK, "store chunk ABI");

struct store_io {
    struct pearl_apfs_store_reply selected;
    uint64_t next, token;
    unsigned traced_puts;
    unsigned char request[sizeof(struct pearl_apfs_store_request) + PV_CHUNK];
    unsigned char response[sizeof(struct pearl_apfs_store_reply) + PV_CHUNK];
};

static int call(struct store_io *store, struct pearl_apfs_store_request request, const void *data)
{
    request.version = PEARL_APFS_STORE_VERSION;
    memcpy(store->request, &request, sizeof(request));
    size_t request_size = sizeof(request);
    size_t response_size = sizeof(struct pearl_apfs_store_reply);
    if (request.command == PEARL_APFS_STORE_PUT) {
        if (!data || !request.length || request.length > PV_CHUNK) { errno = EINVAL; return -1; }
        memcpy(store->request + sizeof(request), data, request.length);
        request_size += request.length;
    }
    if (request.command == PEARL_APFS_STORE_READ) {
        if (!request.length || request.length > PV_CHUNK) { errno = EINVAL; return -1; }
        response_size += request.length;
    }
    size_t expected_size = response_size;
    if (pv_sysctl(PEARL_APFS_STORE_SYSCTL, store->response, &response_size, store->request, request_size)) return -1;
    struct pearl_apfs_store_reply reply;
    memcpy(&reply, store->response, sizeof(reply));
    if (response_size != expected_size || reply.version != PEARL_APFS_STORE_VERSION ||
        reply.payload_max > PV_MAX_PAYLOAD || reply.bytes > PV_MAX_PAYLOAD ||
        (request.command == PEARL_APFS_STORE_READ && reply.length != request.length)) { errno = EPROTO; return -1; }
    return 0;
}
static struct pearl_apfs_store_reply reply_of(struct store_io *store)
{
    struct pearl_apfs_store_reply reply;
    memcpy(&reply, store->response, sizeof(reply));
    return reply;
}
static int store_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct store_io *store = context;
    size_t done = 0;
    while (done < size) {
        size_t bytes = size - done > PV_CHUNK ? PV_CHUNK : size - done;
        struct pearl_apfs_store_request request = {.command = PEARL_APFS_STORE_READ,
            .slot = store->selected.slot, .offset = offset + done, .length = (uint32_t)bytes,
            .token = store->selected.generation};
        if (call(store, request, NULL)) return -1;
        struct pearl_apfs_store_reply reply = reply_of(store);
        if (reply.slot != store->selected.slot || reply.generation != store->selected.generation ||
            reply.bytes != store->selected.bytes) { errno = EAGAIN; return -1; }
        memcpy((char *)buffer + done, store->response + sizeof(reply), bytes);
        done += bytes;
    }
    return 0;
}
static int store_append(void *context, const void *buffer, size_t size)
{
    struct store_io *store = context;
    if (store->next > store->selected.payload_max || size > store->selected.payload_max - store->next) { errno = EFBIG; return -1; }
    size_t done = 0;
    while (done < size) {
        size_t bytes = size - done > PV_CHUNK ? PV_CHUNK : size - done;
        struct pearl_apfs_store_request request = {.command = PEARL_APFS_STORE_PUT,
            .offset = store->next, .token = store->token, .length = (uint32_t)bytes};
        bool trace = store->traced_puts++ < 4;
        if (trace) fprintf(stderr, "PearlVar: PUT offset=%llu bytes=%zu start\n",
            (unsigned long long)store->next, bytes);
        if (call(store, request, (const char *)buffer + done)) {
            int error = errno;
            fprintf(stderr, "PearlVar: PUT offset=%llu bytes=%zu failed errno=%d\n",
                (unsigned long long)store->next, bytes, error);
            errno = error;
            return -1;
        }
        store->next += bytes;
        done += bytes;
        if (trace) fprintf(stderr, "PearlVar: PUT complete bytes=%llu\n", (unsigned long long)store->next);
    }
    return 0;
}
static int ready(struct store_io *store, bool writing)
{
    if (call(store, (struct pearl_apfs_store_request){.command = PEARL_APFS_STORE_INFO}, NULL)) return -1;
    struct pearl_apfs_store_reply reply = reply_of(store);
    if (!(reply.flags & PEARL_APFS_STORE_PRESENT) || !reply.payload_max) { errno = ENODEV; return -1; }
    if (writing && !(reply.flags & PEARL_APFS_STORE_WRITABLE)) { errno = EROFS; return -1; }
    return 0;
}
int pv_store_restore(const char *root, struct pv_stats *stats)
{
    struct store_io *store = calloc(1, sizeof(*store));
    if (!store) return -1;
    int result = -1, error = EIO;
    if (ready(store, false)) { error = errno; goto done; }
    if (call(store, (struct pearl_apfs_store_request){.command = PEARL_APFS_STORE_NEWEST}, NULL)) {
        error = errno;
        if (error == ENOENT) result = 1;
        goto done;
    }
    store->selected = reply_of(store);
    if (!store->selected.generation || store->selected.slot < 0 || store->selected.slot > 1 || !store->selected.bytes) {
        error = EPROTO; goto done;
    }
    double now = pv_now();
    if (now < 0) { error = errno; goto done; }
    struct pv_io io = {.context = store, .read_at = store_read, .bytes = store->selected.bytes,
        .limit = store->selected.payload_max, .deadline = now + 90};
    result = pv_restore(root, &io, true, stats);
    error = errno;
done:
    free(store);
    if (result < 0) errno = error;
    return result;
}
int pv_store_save(const char *root, struct pv_stats *stats)
{
    double now = pv_now();
    if (now < 0) return -1;
    double deadline = now + PV_DEADLINE_SECONDS;
    struct store_io *store = calloc(1, sizeof(*store));
    if (!store) return -1;
    int result = -1, error = EIO;
    if (ready(store, true)) { error = errno; goto done; }
    fprintf(stderr, "PearlVar: BEGIN start\n");
    if (call(store, (struct pearl_apfs_store_request){.command = PEARL_APFS_STORE_BEGIN}, NULL)) { error = errno; goto done; }
    store->selected = reply_of(store);
    store->token = store->selected.token;
    if (!store->token || !store->selected.payload_max) { error = EPROTO; goto abort; }
    fprintf(stderr, "PearlVar: BEGIN complete slot=%d generation=%llu\n", store->selected.slot,
        (unsigned long long)store->selected.generation);
    struct pv_io io = {.context = store, .append = store_append, .limit = store->selected.payload_max,
        .deadline = deadline};
    struct pv_stats actual;
    if (pv_pack(root, &io, &actual)) {
        error = errno;
        fprintf(stderr, "PearlVar: archive failed errno=%d written=%llu\n", error,
            (unsigned long long)store->next);
        goto abort;
    }
    struct pearl_apfs_store_request request = {.command = PEARL_APFS_STORE_COMMIT, .token = store->token,
        .seconds = (uint64_t)time(NULL), .note = actual.entries};
    fprintf(stderr, "PearlVar: COMMIT start bytes=%llu entries=%llu\n", (unsigned long long)io.bytes,
        (unsigned long long)actual.entries);
    if (pv_deadline(&io) || call(store, request, NULL)) { error = errno; goto abort; }
    struct pearl_apfs_store_reply committed = reply_of(store);
    if (committed.bytes != io.bytes || committed.generation != store->selected.generation) { error = EPROTO; goto done; }
    if (stats) *stats = actual;
    result = 0;
    goto done;
abort:
    (void)call(store, (struct pearl_apfs_store_request){.command = PEARL_APFS_STORE_ABORT, .token = store->token}, NULL);
done:
    free(store);
    if (result) {
        fprintf(stderr, "PearlVar: store save failed errno=%d\n", error);
        errno = error;
    }
    return result;
}
int pv_store_info(void)
{
    struct store_io *store = calloc(1, sizeof(*store));
    if (!store) return -1;
    int result = ready(store, false), error = errno;
    if (!result) {
        struct pearl_apfs_store_reply info = reply_of(store);
        printf("PearlStore ABI=%u payload_max=%llu writable=%u\n", info.version,
            (unsigned long long)info.payload_max, !!(info.flags & PEARL_APFS_STORE_WRITABLE));
        result = call(store, (struct pearl_apfs_store_request){.command = PEARL_APFS_STORE_NEWEST}, NULL);
        error = errno;
        if (!result) {
            info = reply_of(store);
            printf("slot=%d generation=%llu bytes=%llu checksum=%016llx\n", info.slot,
                (unsigned long long)info.generation, (unsigned long long)info.bytes, (unsigned long long)info.checksum);
        } else if (error == ENOENT) { puts("store is empty"); result = 0; }
    }
    free(store);
    if (result) errno = error;
    return result;
}
