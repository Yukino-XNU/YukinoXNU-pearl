#include "var.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct pv_stats stats;
    int result = -1;
#ifndef __APPLE__
    /* Host verification only; the iOS command does not expose arbitrary roots. */
    if (argc == 4 && !strcmp(argv[1], "save-file")) result = pv_file_save(argv[2], argv[3], &stats);
    else if (argc == 4 && !strcmp(argv[1], "load-file")) result = pv_file_restore(argv[2], argv[3], true, &stats);
    else if (argc == 4 && !strcmp(argv[1], "seed")) result = pv_seed(argv[2], argv[3], &stats);
    else
#endif
    if (geteuid() != 0) { errno = EPERM; }
    else if (argc == 2 && !strcmp(argv[1], "save")) result = pv_store_save(PV_ROOT, &stats);
    else if (argc == 2 && !strcmp(argv[1], "show")) result = pv_store_info();
    else if ((argc == 2 || argc == 3) && !strcmp(argv[1], "watch")) {
        char *end = NULL;
        unsigned long interval = argc == 3 ? strtoul(argv[2], &end, 10) : 60;
        if (argc == 3 && (!argv[2][0] || !end || *end || interval < 15 || interval > 3600)) errno = EINVAL;
        else result = pv_watch((unsigned)interval);
    } else {
        fprintf(stderr, "usage: pearl-varstore save | show | watch [15..3600 seconds]\n");
        errno = EINVAL;
    }
    if (result) { fprintf(stderr, "PearlVar: %s\n", strerror(errno)); return 1; }
    return 0;
}
