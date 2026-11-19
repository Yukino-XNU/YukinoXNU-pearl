// SPDX-License-Identifier: MIT
// Deploys complete verified original packages, then uses native LaunchServices.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>
#include <notify.h>
#include "validation.h"
#include "deployment.h"
#include "policy.h"
#include "pearl-system-apps-assets.h"

#ifdef PEARL_SYSTEM_APPS_STANDALONE
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...)
{
    va_list args; va_start(args, format); vfprintf(stdout, format, args); va_end(args);
    fputc('\n', stdout); fflush(stdout);
}
#else
extern void say(const char *, ...);
#endif

static int absolute_directory(const char *path, char *why, size_t length)
{
    if (!path || *path != '/' || strlen(path) >= 1024) return -1;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat root;
    if (fstat(fd, &root) || !S_ISDIR(root.st_mode) || root.st_uid != 0 ||
        (root.st_mode & 0022)) {
        snprintf(why, length, "root directory ownership or permissions differ");
        close(fd); return -1;
    }
    char copy[1024]; strlcpy(copy, path + 1, sizeof copy);
    char *cursor = copy, *component;
    unsigned depth = 0;
    int staged = pearl_sa_original_stage_path(path);
    while ((component = strsep(&cursor, "/"))) {
        if (!*component) continue;
        /* /private and /private/var stay root-owned. Only the verified
         * original staging directory and its descendants may be mobile's. */
        uid_t owner = staged && depth >= 2 ? PEARL_SA_ORIGINAL_STAGE_OWNER : 0;
        int next = pearl_sa_directory(fd, component, owner, why, length);
        ++depth;
        close(fd); fd = next;
        if (fd < 0) return -1;
    }
    return fd;
}

static NSDictionary *plist_from_fd(int fd, size_t bytes)
{
    if (!bytes || bytes > (4U << 20)) return nil;
    NSMutableData *data = [NSMutableData dataWithLength:bytes];
    size_t position = 0;
    while (position < bytes) {
        ssize_t n = read(fd, (char *)data.mutableBytes + position, bytes - position);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nil;
        position += (size_t)n;
    }
    id value = [NSPropertyListSerialization propertyListWithData:data
        options:NSPropertyListImmutable format:NULL error:NULL];
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

static BOOL version_matches(void)
{
    char why[160] = {0};
    int dir = absolute_directory("/System/Library/CoreServices", why, sizeof why);
    int fd = dir < 0 ? -1 : openat(dir, "SystemVersion.plist", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (dir >= 0) close(dir);
    struct stat st;
    NSDictionary *info = nil;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 &&
        !(st.st_mode & 0022) && st.st_size > 0 && st.st_size <= 65536)
        info = plist_from_fd(fd, (size_t)st.st_size);
    if (fd >= 0) close(fd);
    BOOL okay = [info[@"ProductVersion"] isEqual:@PEARL_SYSTEM_APPS_VERSION] &&
                [info[@"ProductBuildVersion"] isEqual:@PEARL_SYSTEM_APPS_BUILD];
    if (!okay) say("Pearl SystemApps: expected iOS %s/%s; device SystemVersion is different or unreadable",
                   PEARL_SYSTEM_APPS_VERSION, PEARL_SYSTEM_APPS_BUILD);
    return okay;
}

static id object_value(id object, const char *name)
{
    SEL selector = sel_registerName(name);
    return object && [object respondsToSelector:selector]
        ? ((id (*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static int bool_value(id object, const char *name, int *value)
{
    SEL selector = sel_registerName(name);
    if (!object || ![object respondsToSelector:selector]) return 0;
    *value = ((BOOL (*)(id, SEL))objc_msgSend)(object, selector) ? 1 : 0;
    return 1;
}

struct proxy_state { int present, installed_known, installed, placeholder_known, placeholder; };
static struct proxy_state proxy_state(id proxy)
{
    struct proxy_state state = {0}; state.present = proxy != nil;
    state.installed_known = bool_value(proxy, "isInstalled", &state.installed);
    state.placeholder_known = bool_value(proxy, "isPlaceholder", &state.placeholder);
    id appState = object_value(proxy, "appState");
    if (!appState) appState = object_value(proxy, "applicationState");
    if (!state.installed_known) state.installed_known = bool_value(appState, "isInstalled", &state.installed);
    if (!state.placeholder_known) state.placeholder_known = bool_value(appState, "isPlaceholder", &state.placeholder);
    return state;
}

static NSString *canonical_path(id url)
{
    if (![url isKindOfClass:NSURL.class] || ![url isFileURL]) return nil;
    return [[url URLByResolvingSymlinksInPath] path];
}

static BOOL existing_bundle(NSString *path, NSString *identifier)
{
    if (!path || [path hasPrefix:@"/System/Library/AppPlaceholders/"]) return NO;
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
    NSString *executable = info[@"CFBundleExecutable"];
    if (![info[@"CFBundleIdentifier"] isEqual:identifier] ||
        ![executable isKindOfClass:NSString.class] || !pearl_sa_name(executable.UTF8String)) return NO;
    struct stat st;
    NSString *file = [path stringByAppendingPathComponent:executable];
    return !lstat(file.fileSystemRepresentation, &st) && S_ISREG(st.st_mode) &&
           (st.st_mode & 0111) && st.st_size > 32;
}

static BOOL verify_asset(int directory, const struct pearl_sa_asset *asset,
                         uid_t owner, char *why, size_t length)
{
    int info = pearl_sa_file(directory, "Info.plist", owner, asset->info_bytes,
                             asset->info_sha256, 0, why, length);
    if (info < 0) return NO;
    NSDictionary *metadata = plist_from_fd(info, asset->info_bytes); close(info);
    if (![metadata[@"CFBundleIdentifier"] isEqual:@(asset->identifier)] ||
        ![metadata[@"CFBundleExecutable"] isEqual:@(asset->executable)]) {
        snprintf(why, length, "original Info identity differs"); return NO;
    }
    int executable = pearl_sa_file(directory, asset->executable, owner,
        asset->executable_bytes, asset->executable_sha256, 1, why, length);
    if (executable < 0) return NO;
    close(executable); return YES;
}

static BOOL verify_bundle_directory(int directory, const struct pearl_sa_spec *spec,
                                    uid_t owner, char *why, size_t length)
{
    BOOL okay = verify_asset(directory, &spec->asset, owner, why, length);
    for (unsigned i = 0; okay && i < spec->plugin_count; ++i) {
        const struct pearl_sa_plugin *plugin = &spec->plugins[i];
        char relative[512]; strlcpy(relative, plugin->path, sizeof relative);
        char *cursor = relative, *component; int fd = dup(directory);
        while ((component = strsep(&cursor, "/"))) {
            int next = pearl_sa_directory(fd, component, owner, why, length);
            close(fd); fd = next;
            if (fd < 0) break;
        }
        okay = fd >= 0 && verify_asset(fd, &plugin->asset, owner, why, length);
        if (fd >= 0) close(fd);
    }
    return okay;
}

static BOOL verify_bundle(NSString *path, const struct pearl_sa_spec *spec, char *why, size_t length)
{
    int directory = absolute_directory(path.fileSystemRepresentation, why, length);
    if (directory < 0) return NO;
    uid_t owner = pearl_sa_original_stage_path(path.fileSystemRepresentation)
        ? PEARL_SA_ORIGINAL_STAGE_OWNER : 0;
    BOOL okay = verify_bundle_directory(directory, spec, owner, why, length);
    close(directory); return okay;
}

/* Unknown destination packages are never overwritten. A complete root-owned
 * copy of this original source may be reused after an earlier native failure.
 * The fresh stage stays inaccessible to mobile and outside lsd's .app scan
 * until all files, pinned assets and embedded plugins have been checked. */
static BOOL prepare_bundle_candidate(NSString *sourcePath, const struct pearl_sa_spec *spec,
                                     int apply, char *why, size_t length)
{
    int source = -1, applications = -1, existing = -1;
    BOOL okay = NO;
    struct pearl_sa_deployment deployment;
    struct pearl_sa_tree tree;
    pearl_sa_deployment_init(&deployment);
    @try { do {
        source = absolute_directory(sourcePath.fileSystemRepresentation, why, length);
        if (source < 0 || !verify_bundle_directory(source, spec, PEARL_SA_ORIGINAL_STAGE_OWNER, why, length) ||
            pearl_sa_tree_check(source, -1, PEARL_SA_ORIGINAL_STAGE_OWNER,
                spec->files, spec->bytes, &tree, why, length)) break;
        applications = absolute_directory("/Applications", why, length);
        if (applications < 0) break;
        struct stat destination;
        int found = fstatat(applications, spec->name, &destination, AT_SYMLINK_NOFOLLOW);
        if (!found) {
            existing = pearl_sa_directory(applications, spec->name, 0, why, length);
            if (existing < 0 || !verify_bundle_directory(existing, spec, 0, why, length) ||
                pearl_sa_tree_check(source, existing, PEARL_SA_ORIGINAL_STAGE_OWNER,
                    spec->files, spec->bytes, &tree, why, length)) {
                say("Pearl SystemApps: destination conflict id=%s path=/Applications/%s; existing package preserved: %s",
                    spec->asset.identifier, spec->name, why);
                break;
            }
            say("Pearl SystemApps: original destination verified id=%s files=%u bytes=%llu links=%u mode=%s",
                spec->asset.identifier, tree.files, (unsigned long long)tree.bytes, tree.links,
                apply ? "reuse" : "audit");
            okay = YES; break;
        }
        if (errno != ENOENT) {
            pearl_sa_error(why, length, "cannot inspect /Applications/%s errno=%d", spec->name, errno); break;
        }
        if (!apply) {
            okay = !pearl_sa_space(applications, &tree, why, length); break;
        }
        if (pearl_sa_deployment_prepare(source, applications, spec->name, PEARL_SA_ORIGINAL_STAGE_OWNER,
                spec->files, spec->bytes, &deployment, &tree, why, length) ||
            !verify_bundle_directory(deployment.bundle, spec, 0, why, length) ||
            pearl_sa_tree_check(source, deployment.bundle, PEARL_SA_ORIGINAL_STAGE_OWNER,
                spec->files, spec->bytes, &tree, why, length) ||
            !verify_bundle_directory(source, spec, PEARL_SA_ORIGINAL_STAGE_OWNER, why, length) ||
            pearl_sa_deployment_publish(&deployment, why, length)) break;
        say("Pearl SystemApps: deployed original id=%s path=/Applications/%s files=%u bytes=%llu directories=%u links=%u source-preserved=1",
            spec->asset.identifier, spec->name, tree.files, (unsigned long long)tree.bytes, tree.directories, tree.links);
        okay = YES;
    } while (0); } @finally {
        char cleanup[192] = {0};
        if (pearl_sa_deployment_dispose(&deployment, cleanup, sizeof cleanup)) {
            say("Pearl SystemApps: %s", cleanup);
            if (okay) snprintf(why, length, "%s", cleanup);
            okay = NO;
        }
        if (existing >= 0) close(existing);
        if (applications >= 0) close(applications);
        if (source >= 0) close(source);
    }
    return okay;
}

static NSArray *proxy_plugins(id proxy)
{
    id values = object_value(proxy, "plugInKitPlugins");
    if (!values) values = object_value(proxy, "plugins");
    if ([values isKindOfClass:NSSet.class]) values = [values allObjects];
    return [values isKindOfClass:NSArray.class] ? values : nil;
}

static BOOL plugins_match(id proxy, NSString *path, const struct pearl_sa_spec *spec)
{
    if (!spec->plugin_count) return YES;
    NSArray *plugins = proxy_plugins(proxy);
    if (!plugins) {
        say("Pearl SystemApps: %s plugin state unavailable (expected %u)", spec->asset.identifier, spec->plugin_count);
        return NO;
    }
    for (unsigned i = 0; i < spec->plugin_count; ++i) {
        const struct pearl_sa_plugin *expected = &spec->plugins[i]; BOOL found = NO;
        NSString *wantedPath = [path stringByAppendingPathComponent:@(expected->path)];
        for (id plugin in plugins) {
            id identifier = object_value(plugin, "bundleIdentifier");
            if (!identifier) identifier = object_value(plugin, "pluginIdentifier");
            NSString *pluginPath = canonical_path(object_value(plugin, "bundleURL"));
            if ([identifier isEqual:@(expected->asset.identifier)] && [pluginPath isEqual:wantedPath]) { found = YES; break; }
        }
        if (!found) {
            say("Pearl SystemApps: %s plugin not parsed id=%s path=%s", spec->asset.identifier,
                expected->asset.identifier, wantedPath.fileSystemRepresentation); return NO;
        }
    }
    return YES;
}

/* A previously installed package can have been updated since 20H392. Inspect
 * its current embedded plugins without changing its package or native record. */
static BOOL current_plugins_match(id proxy, NSString *path)
{
    NSMutableArray *expected = [NSMutableArray array];
    for (NSString *location in @[@"PlugIns", @"Extensions"]) {
        NSString *folder = [path stringByAppendingPathComponent:location]; struct stat st;
        if (lstat(folder.fileSystemRepresentation, &st)) {
            if (errno == ENOENT) continue;
            return NO;
        }
        if (!S_ISDIR(st.st_mode)) return NO;
        NSArray *children = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:folder error:NULL];
        if (!children) return NO;
        for (NSString *child in children) {
            if (![child hasSuffix:@".appex"] || !pearl_sa_name(child.UTF8String)) continue;
            NSString *bundle = [folder stringByAppendingPathComponent:child];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
            NSString *identifier = info[@"CFBundleIdentifier"];
            if (![identifier isKindOfClass:NSString.class] || !existing_bundle(bundle, identifier)) return NO;
            [expected addObject:@{@"identifier":identifier, @"path":bundle}];
        }
    }
    if (!expected.count) return YES;
    NSArray *plugins = proxy_plugins(proxy);
    if (!plugins) return NO;
    for (NSDictionary *wanted in expected) {
        BOOL found = NO;
        for (id plugin in plugins) {
            id identifier = object_value(plugin, "bundleIdentifier");
            if (!identifier) identifier = object_value(plugin, "pluginIdentifier");
            NSString *pluginPath = canonical_path(object_value(plugin, "bundleURL"));
            if ([identifier isEqual:wanted[@"identifier"]] && [pluginPath isEqual:wanted[@"path"]]) { found = YES; break; }
        }
        if (!found) return NO;
    }
    return YES;
}

static BOOL lookup_healthy(Class proxyClass, SEL lookup)
{
    /* A nil lookup also occurs when lsd is unavailable. Confirm a known
     * built-in app before treating a nil staged-app proxy as absent. */
    id proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyClass, lookup, @"com.apple.Preferences");
    struct proxy_state state = proxy_state(proxy);
    NSString *path = canonical_path(object_value(proxy, "bundleURL"));
    return state.present && state.installed_known && state.installed &&
        state.placeholder_known && !state.placeholder && existing_bundle(path, @"com.apple.Preferences");
}

#include "gpu-existing.h"

static int run_registration(int apply, int existing_only)
{
    if (!version_matches()) return -1;
    if (apply && geteuid() != 0) {
        say("Pearl SystemApps: full original-package deployment requires the existing root job uid=0"); return -1;
    }
    Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
    Class proxyClass = NSClassFromString(@"LSApplicationProxy");
    SEL workspaceSelector = sel_registerName("defaultWorkspace");
    SEL lookup = sel_registerName("applicationProxyForIdentifier:");
    SEL registration = sel_registerName("registerApplication:");
    id workspace = workspaceClass && [workspaceClass respondsToSelector:workspaceSelector]
        ? ((id (*)(id, SEL))objc_msgSend)(workspaceClass, workspaceSelector) : nil;
    if (!workspace || !proxyClass || ![proxyClass respondsToSelector:lookup] ||
        (apply && ![workspace respondsToSelector:registration])) {
        say("Pearl SystemApps: native LaunchServices API unavailable; no registrations changed"); return -1;
    }
    int gpu_result = existing_only && apply ? pearl_register_preinstalled_gpu(workspace, proxyClass, lookup) : 0;
    unsigned preserved = 0, registered = 0, ready = 0, failed = 0;
    for (unsigned i = 0; i < PEARL_SYSTEM_APPS_COUNT; ++i) { @autoreleasepool { @try {
        const struct pearl_sa_spec *spec = &pearl_system_apps[i];
        NSString *identifier = @(spec->asset.identifier);
        NSString *sourcePath = [@"/private/var/staged_system_apps" stringByAppendingPathComponent:@(spec->name)];
        NSString *requestedPath = [@"/Applications" stringByAppendingPathComponent:@(spec->name)];
        id proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyClass, lookup, identifier);
        if (!proxy) {
            if (!lookup_healthy(proxyClass, lookup)) {
                ++failed; say("Pearl SystemApps: lookup unavailable id=%s; no registration attempted", spec->asset.identifier); continue;
            }
            proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyClass, lookup, identifier);
        }
        struct proxy_state before = proxy_state(proxy);
        NSString *beforePath = canonical_path(object_value(proxy, "bundleURL"));
        enum pearl_sa_action action = pearl_sa_action(before.present, before.installed_known,
            before.installed, before.placeholder_known, before.placeholder, existing_bundle(beforePath, identifier));
        say("Pearl SystemApps: audit id=%s present=%d installed=%d/%d placeholder=%d/%d path=%s type=%s",
            spec->asset.identifier, before.present, before.installed_known, before.installed,
            before.placeholder_known, before.placeholder, beforePath.fileSystemRepresentation ?: "(none)",
            [object_value(proxy, "applicationType") UTF8String] ?: "(unknown)");
        if (action == PEARL_SA_PRESERVE) {
            /* An existing installed package may be a later App Store version.
             * Its native record and data containers stay exactly as they are. */
            ++preserved;
            BOOL parsed = current_plugins_match(proxy, beforePath);
            say("Pearl SystemApps: preserved id=%s plugins-parsed=%d", spec->asset.identifier, parsed);
            if (!parsed) ++failed;
            continue;
        }
        if (action == PEARL_SA_UNKNOWN) {
            ++failed; say("Pearl SystemApps: unresolved state or invalid existing bundle id=%s; record preserved", spec->asset.identifier); continue;
        }
        char why[192] = {0};
        BOOL packageReady = NO;
        if (existing_only) {
            /* APFS images already contain complete immutable original
             * bundles. Registration only changes LaunchServices in /var. */
            int directory = absolute_directory(requestedPath.fileSystemRepresentation, why, sizeof why);
            struct pearl_sa_tree tree;
            if (directory >= 0) {
                packageReady = verify_bundle_directory(directory, spec, 0, why, sizeof why) &&
                    !pearl_sa_tree_check(directory, -1, 0, spec->files, spec->bytes, &tree, why, sizeof why);
                close(directory);
            }
        } else {
            packageReady = prepare_bundle_candidate(sourcePath, spec, apply, why, sizeof why);
        }
        if (!packageReady) {
            ++failed; say("Pearl SystemApps: original deployment verification failed id=%s: %s", spec->asset.identifier, why); continue;
        }
        if (!apply) {
            ++ready; say("Pearl SystemApps: ready id=%s source=%s path=%s files=%u bytes=%llu plugins=%u", spec->asset.identifier,
                sourcePath.fileSystemRepresentation, requestedPath.fileSystemRepresentation,
                spec->files, (unsigned long long)spec->bytes, spec->plugin_count); continue;
        }
        BOOL accepted = ((BOOL (*)(id, SEL, id))objc_msgSend)(workspace, registration,
            [NSURL fileURLWithPath:requestedPath isDirectory:YES]);
        BOOL verified = NO;
        for (unsigned poll = 0; poll < 8; ++poll) {
            proxy = ((id (*)(id, SEL, id))objc_msgSend)(proxyClass, lookup, identifier);
            struct proxy_state after = proxy_state(proxy);
            NSString *actualPath = canonical_path(object_value(proxy, "bundleURL"));
            BOOL complete = after.installed_known && after.installed &&
                after.placeholder_known && !after.placeholder;
            BOOL original = complete && [actualPath isEqual:requestedPath] && existing_bundle(actualPath, identifier) &&
                verify_bundle(actualPath, spec, why, sizeof why);
            /* lsd can scan the complete /Applications package independently
             * of the URL API's return value. Only real proxy state proves it. */
            verified = original && plugins_match(proxy, actualPath, spec);
            say("Pearl SystemApps: result id=%s accepted=%d poll=%u installed=%d/%d placeholder=%d/%d original=%d verified=%d path=%s type=%s",
                spec->asset.identifier, accepted, poll, after.installed_known, after.installed,
                after.placeholder_known, after.placeholder, original, verified,
                actualPath.fileSystemRepresentation ?: "(none)", [object_value(proxy, "applicationType") UTF8String] ?: "(unknown)");
            if (verified) break;
            usleep(250000);
        }
        if (verified) ++registered;
        else { ++failed; say("Pearl SystemApps: registration not verified id=%s; complete /Applications/%s and original source retained for native retry; user data preserved", spec->asset.identifier, spec->name); }
    } @catch (NSException *exception) {
        ++failed; say("Pearl SystemApps: exception item=%u name=%s reason=%s", i,
            exception.name.UTF8String ?: "?", exception.reason.UTF8String ?: "?");
    } } }
    if (registered) {
        uint32_t notice = notify_post("com.apple.mobile.application_installed");
        say("Pearl SystemApps: verified application-install notice result=%u", notice);
    }
    say("Pearl SystemApps: summary mode=%s planned=%u preserved=%u registered=%u ready=%u failed=%u",
        existing_only ? (apply ? "register-existing" : "audit-existing") : (apply ? "register" : "audit"),
        PEARL_SYSTEM_APPS_COUNT, preserved, registered, ready, failed);
    return failed || gpu_result ? -1 : 0;
}

int pearl_restore_system_apps(void) { @autoreleasepool { return run_registration(1, 0); } }
int pearl_audit_system_apps(void) { @autoreleasepool { return run_registration(0, 0); } }
int pearl_register_existing_system_apps(void) { @autoreleasepool { return run_registration(1, 1); } }
int pearl_audit_existing_system_apps(void) { @autoreleasepool { return run_registration(0, 1); } }

#ifdef PEARL_SYSTEM_APPS_STANDALONE
int main(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--audit"))) return pearl_audit_system_apps() ? 1 : 0;
    if (argc == 2 && !strcmp(argv[1], "--register")) return pearl_restore_system_apps() ? 1 : 0;
    if (argc == 2 && !strcmp(argv[1], "--register-existing")) return pearl_register_existing_system_apps() ? 1 : 0;
    if (argc == 2 && !strcmp(argv[1], "--audit-existing")) return pearl_audit_existing_system_apps() ? 1 : 0;
    fprintf(stderr, "usage: %s [--audit|--register|--audit-existing|--register-existing]\n", argv[0]); return 2;
}
#endif
