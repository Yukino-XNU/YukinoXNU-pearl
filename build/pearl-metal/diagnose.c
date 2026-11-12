/* SPDX-License-Identifier: MIT */
/* Finite diagnostics of the exact Metal bundle already installed on device. */
#include "pearl-test-common.h"
#include "pearl-metal-expected.h"
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/stat.h>

static int route_console(int fd)
{
    if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
        return -1;
    return 0;
}

static int verify_bundle(const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    int okay = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 &&
        (st.st_mode & 07777) == 0755 && st.st_size == PEARL_METAL_EXPECTED_BYTES;
    CC_SHA256_CTX hash;
    unsigned char buffer[4096], digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Init(&hash);
    size_t bytes = 0;
    while (okay && bytes < (size_t)st.st_size) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count <= 0) { okay = 0; break; }
        CC_SHA256_Update(&hash, buffer, (CC_LONG)count);
        bytes += (size_t)count;
    }
    CC_SHA256_Final(digest, &hash);
    if (close(fd)) okay = 0;
    return okay && !memcmp(digest, pearl_metal_expected_sha256, sizeof(digest)) ? 0 : -1;
}

int main(void)
{
    int fd = open("/dev/console", O_WRONLY);
    if (route_console(fd)) return 120;
    console = STDERR_FILENO;
    alarm(240);
    /* Rust's default panic hook writes fd2, independently of say()'s fd. */
    if (setenv("RUST_BACKTRACE", "1", 1)) return 121;
    say("Pearl Metal diagnostic stderr ready pid=%d", getpid());
    if (prepare_memory_limit()) return 125;
    const char *path = "/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal";
    if (verify_bundle(path)) { say("Pearl Metal diagnostic bundle mismatch"); return 126; }
    for (unsigned seconds = 0; seconds < 180; ++seconds) {
        io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL,
            IOServiceMatching("MaliService"));
        if (service) { IOObjectRelease(service); break; }
        if (seconds == 179) return 124;
        sleep(1);
    }
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) { say("Pearl Metal diagnostic dlopen failed: %s", dlerror()); return 127; }
    int (*test)(void) = (int (*)(void))dlsym(library, "pearl_metal_selftest");
    if (!test) { say("Pearl Metal diagnostic symbol unavailable"); return 127; }
    say("Pearl Metal diagnostic existing bundle verified;starting selftest");
    int result = test();
    say("Pearl Metal diagnostic selftest result=%d;publication unchanged", result);
    return result ? 127 : 0;
}
