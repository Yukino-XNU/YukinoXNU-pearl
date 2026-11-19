#include "var.h"
#include <errno.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

int pv_sysctl(const char *name, void *old, size_t *old_size, const void *new_value, size_t new_size)
{
#ifdef __APPLE__
    return sysctlbyname(name, old, old_size, (void *)new_value, new_size);
#else
    (void)name; (void)old; (void)old_size; (void)new_value; (void)new_size;
    errno = ENOSYS;
    return -1;
#endif
}
