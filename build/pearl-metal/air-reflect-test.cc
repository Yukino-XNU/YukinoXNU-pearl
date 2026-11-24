// Host test: extract air.ci entries from a metallib and dump as JSON-lines
// for comparison against the llvm-dis ground truth.
#include "AirMetadata.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s metallib\n", argv[0]); return 2; }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) { perror("open"); return 2; }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    unsigned char *buf = (unsigned char *)malloc((size_t)n);
    if (!buf) return 2;
    if (fread(buf, 1, (size_t)n, fp) != (size_t)n) { perror("read"); return 2; }
    fclose(fp);
    /* buf kept alive until after extraction */

    pearl_air::AirFunc out[512];
    unsigned count = pearl_air::air_reflect(buf, (size_t)n, out, 512);
    fprintf(stderr, "extracted %u functions\n", count);
    for (unsigned i = 0; i < count; ++i) {
        printf("%s\t%s\n", out[i].name, out[i].has_ret ? out[i].ret : "-");
        for (unsigned k = 0; k < out[i].nargs; ++k)
            printf("  [%u] %s %s %s\n", out[i].args[k].index,
                   out[i].args[k].kind, out[i].args[k].type, out[i].args[k].name);
    }
    return 0;
}
