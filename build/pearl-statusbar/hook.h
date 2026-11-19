#ifndef PEARL_STATUSBAR_HOOK_H
#define PEARL_STATUSBAR_HOOK_H

#include <stdbool.h>
#include <string.h>

/* objc/runtime.h is supplied by the caller (or the host verification fixture). */
struct pearl_statusbar_hook {
    Class target;
    SEL selector;
    IMP original;
    bool installed;
};

static inline bool
pearl_statusbar_install_hook(struct pearl_statusbar_hook *hook,
    Class target, SEL selector, IMP replacement)
{
    if (hook->installed)
        return hook->target == target && hook->selector == selector;
    if (!target || !selector || !replacement)
        return false;
    Method method = class_getInstanceMethod(target, selector);
    if (!method || method_getNumberOfArguments(method) != 2)
        return false;
    char result[8] = {0};
    method_getReturnType(method, result, sizeof(result));
    const char *types = method_getTypeEncoding(method);
    IMP original = method_getImplementation(method);
    if (strcmp(result, "v") || !types || !original || original == replacement)
        return false;
    /* Never method_setImplementation(): an inherited Method belongs to UIView. */
    if (!class_addMethod(target, selector, replacement, types)) {
        IMP replaced = class_replaceMethod(target, selector, replacement, types);
        if (replaced)
            original = replaced;
    }
    *hook = (struct pearl_statusbar_hook){target, selector, original, true};
    return true;
}

#endif
