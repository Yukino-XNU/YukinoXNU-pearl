#ifndef PEARL_VAR_H
#define PEARL_VAR_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define PV_ROOT "/private/var"
#define PV_SEED "/usr/share/pearl/var_seed.tar"
#define PV_MAX_PAYLOAD ((256ULL << 20) - 4096)
#define PV_MAX_FILE_BYTES (192ULL << 20)
#define PV_MAX_ENTRIES 65536U
#define PV_MAX_PATH 1024U
#define PV_MAX_DEPTH 32U
#define PV_MAX_XATTR (256U << 10)
#define PV_MAX_XPACK (512U << 10)
#define PV_MAX_METADATA (16ULL << 20)
#define PV_MAX_LINKS 8192U
#define PV_CHUNK 65536U
#define PV_FLAGS_KEPT 0x800fUL
#define PV_DEADLINE_SECONDS 25

#define PV_SAVER_SYSCTL "kern.pearl_apfs_var_saver"
#define PV_SAVE_SYSCTL "kern.pearl_apfs_var_save"
enum { PV_SAVE_NONE, PV_SAVE_IDLE, PV_SAVE_WANTED, PV_SAVE_DONE, PV_SAVE_FAILED };

struct pv_io {
    void *context;
    int (*read_at)(void *, uint64_t, void *, size_t);
    int (*append)(void *, const void *, size_t);
    uint64_t bytes;
    uint64_t limit;
    double deadline;
};
struct pv_stats { uint64_t entries, file_bytes, tar_bytes; };
double pv_now(void);
int pv_deadline(struct pv_io *);
int pv_pack(const char *, struct pv_io *, struct pv_stats *);
int pv_restore(const char *, struct pv_io *, bool, struct pv_stats *);
int pv_seed(const char *, const char *, struct pv_stats *);
int pv_seed_io(const char *, struct pv_io *, struct pv_stats *);
int pv_sysctl(const char *, void *, size_t *, const void *, size_t);
int pv_store_restore(const char *, struct pv_stats *);
int pv_store_save(const char *, struct pv_stats *);
int pv_store_info(void);
int pv_watch(unsigned);
int pv_watch_root(const char *, unsigned);
int pv_file_save(const char *, const char *, struct pv_stats *);
int pv_file_restore(const char *, const char *, bool, struct pv_stats *);
#endif
