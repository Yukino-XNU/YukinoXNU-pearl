/* Exercise the production policy and scoped ObjC hook helper on the host. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "policy.h"

typedef void (*IMP)(void);
typedef const void *SEL;
typedef struct mock_method {
    IMP implementation;
    unsigned arguments;
    const char *result;
    const char *types;
} *Method;
typedef struct mock_class {
    struct mock_class *parent;
    bool owns_method;
    struct mock_method method;
} *Class;

static unsigned add_calls, replace_calls, original_calls;

static Method class_getInstanceMethod(Class target, SEL selector)
{
    (void)selector;
    for (; target; target = target->parent)
        if (target->owns_method)
            return &target->method;
    return NULL;
}
static unsigned method_getNumberOfArguments(Method method) { return method->arguments; }
static void method_getReturnType(Method method, char *buffer, size_t size)
{
    snprintf(buffer, size, "%s", method->result);
}
static const char *method_getTypeEncoding(Method method) { return method->types; }
static IMP method_getImplementation(Method method) { return method->implementation; }
static bool class_addMethod(Class target, SEL selector, IMP replacement, const char *types)
{
    (void)selector;
    ++add_calls;
    if (target->owns_method)
        return false;
    target->method = (struct mock_method){replacement, 2, "v", types};
    target->owns_method = true;
    return true;
}
static IMP class_replaceMethod(Class target, SEL selector, IMP replacement, const char *types)
{
    (void)selector;
    ++replace_calls;
    IMP previous = target->owns_method ? target->method.implementation : NULL;
    target->method = (struct mock_method){replacement, 2, "v", types};
    target->owns_method = true;
    return previous;
}

#include "hook.h"

static void original(void) { ++original_calls; }
static void replacement(void) { }

int main(void)
{
    struct pearl_statusbar_plan p = pearl_statusbar_plan(3, NAN, false, 0);
    assert(p.action == PEARL_STATUSBAR_UPDATE && p.translation == -12.0 / 3.0);
    for (unsigned i = 0; i < 1000; ++i) {
        p = pearl_statusbar_plan(3, NAN, true, p.translation);
        assert(p.action == PEARL_STATUSBAR_KEEP && p.translation == -12.0 / 3.0);
    }
    p = pearl_statusbar_plan(2, NAN, true, p.translation);
    assert(p.action == PEARL_STATUSBAR_UPDATE && p.translation == -6.0);
    assert(pearl_statusbar_plan(2, NAN, false, -6).action == PEARL_STATUSBAR_UPDATE);
    assert(pearl_statusbar_plan(0, NAN, false, 0).action == PEARL_STATUSBAR_SKIP);
    assert(pearl_statusbar_plan(-1, NAN, false, 0).action == PEARL_STATUSBAR_SKIP);
    assert(pearl_statusbar_plan(NAN, NAN, false, 0).action == PEARL_STATUSBAR_SKIP);
    assert(pearl_statusbar_plan(INFINITY, NAN, false, 0).action == PEARL_STATUSBAR_SKIP);
    p = pearl_statusbar_plan(3, 20, false, 0);
    double physical_right = (20 - p.translation) * 3 * (1137.0 / 1125.0) - 29;
    assert(fabs(physical_right - 51.0) < 0.0001);
    assert(pearl_statusbar_plan(3, 20, true, p.translation).action == PEARL_STATUSBAR_KEEP);
    p = pearl_statusbar_plan(3, 30, false, 0);
    assert(p.translation == -4.0);

    static const char layout[] = "layoutSubviews";
    struct mock_class ui_view = {NULL, true, {original, 2, "v", "v16@0:8"}};
    struct mock_class modern = {&ui_view, false, {0}};
    struct pearl_statusbar_hook h = {0};
    assert(!pearl_statusbar_install_hook(&h, NULL, layout, replacement));
    assert(pearl_statusbar_install_hook(&h, &modern, layout, replacement));
    assert(modern.owns_method && modern.method.implementation == replacement);
    assert(ui_view.method.implementation == original && replace_calls == 0);
    assert(h.original == original);
    h.original();
    assert(original_calls == 1);
    unsigned calls = add_calls;
    assert(pearl_statusbar_install_hook(&h, &modern, layout, replacement));
    assert(add_calls == calls && replace_calls == 0 && h.original == original);

    struct mock_class invalid = {NULL, true, {original, 3, "v", "v24@0:8@16"}};
    struct mock_class legacy = {&ui_view, true, {original, 2, "v", "v16@0:8"}};
    h = (struct pearl_statusbar_hook){0};
    assert(!pearl_statusbar_install_hook(&h, &invalid, layout, replacement));
    invalid.method.arguments = 2;
    invalid.method.result = "@";
    assert(!pearl_statusbar_install_hook(&h, &invalid, layout, replacement));
    assert(pearl_statusbar_install_hook(&h, &legacy, layout, replacement));
    assert(legacy.method.implementation == replacement && h.original == original);
    assert(ui_view.method.implementation == original && replace_calls == 1);
    puts("production offset/hook helpers: idempotence, scale change, missing/invalid class, inherited/owned method passed");
    return 0;
}
