/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <string.h>

/* Keep this list consistent with the accelerator's default sandbox grant. */
static int pearl_metal_client_allowed(const char *name)
{
    static const char *const clients[] = {
        "backboardd", "SpringBoard", "Preferences", "iconservicesagent",
        "WidgetRenderer_Default", "PaperBoard", "PosterBoard",
        "LegacyPoster", "CollectionsPoster", "AegirPoster", "KaleidoscopePoster",
        "PhotosPosterProvider", "MercuryPosterExtension", "GradientPosterExtension",
        "EmojiPosterExtension", "ExtragalacticPoster", "HelloPosterExtension",
        "PridePosterExtension", "UnityPosterExtension",
        "com.apple.WebKit.GPU", "com.apple.WebKit.WebContent",
        "com.apple.WebKit.WebContent.CaptivePortal",
        "MobileSafari", "WebSheet", "SafariViewService", "MobileSlideShow",
    };
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(clients) / sizeof(clients[0]); ++i)
        if (!strcmp(name, clients[i])) return 1;
    return 0;
}

/* Automatically enable Metal GPU for all installed user/system apps by bundle
 * location so newly installed IPAs require zero manual allowlisting. */
static int pearl_metal_path_allowed(const char *path)
{
    static const char *const prefixes[] = {
        "/Applications/",
        "/var/containers/Bundle/Application/",
        "/private/var/containers/Bundle/Application/",
        "/var/jb/Applications/",
        "/private/var/jb/Applications/",
    };
    if (!path) return 0;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        size_t len = strlen(prefixes[i]);
        if (!strncmp(path, prefixes[i], len)) return 1;
    }
    return 0;
}

static int pearl_metal_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* An incomplete/oversized value is never accepted as a different setting. */
static int pearl_metal_boot_option(const char *args, const char *key,
    char *value, size_t capacity)
{
    if (!value || !capacity) return 0;
    value[0] = 0;
    if (!args || !key || !*key) return 0;
    size_t keylen = strlen(key);
    for (const char *at = args; *at;) {
        while (pearl_metal_space(*at)) ++at;
        const char *end = at;
        while (*end && !pearl_metal_space(*end)) ++end;
        size_t length = (size_t)(end - at);
        if (length > keylen && !memcmp(at, key, keylen) && at[keylen] == '=') {
            size_t n = length - keylen - 1;
            if (!n || n >= capacity) return 0;
            memcpy(value, at + keylen + 1, n);
            value[n] = 0;
            return 1;
        }
        at = end;
    }
    return 0;
}

struct pearl_metal_options {
    unsigned device_filter, async_flush, encode_priority;
    unsigned filter_override, flush_override, priority_override;
};

static struct pearl_metal_options pearl_metal_options_resolve(
    const char *args, int compositor)
{
    struct pearl_metal_options result = {1, compositor ? 1U : 0U,
        compositor ? 50U : 0U, 0, 0, 0};
    char value[16];
    if (pearl_metal_boot_option(args, "mali-ycbcr-filter", value, sizeof(value)) &&
        (!strcmp(value, "device") || !strcmp(value, "exact"))) {
        result.device_filter = !strcmp(value, "device");
        result.filter_override = 1;
    }
    if (!compositor) return result;
    if (pearl_metal_boot_option(args, "mali-aflush", value, sizeof(value)) &&
        (!strcmp(value, "0") || !strcmp(value, "1"))) {
        result.async_flush = value[0] == '1';
        result.flush_override = 1;
    }
    if (pearl_metal_boot_option(args, "mali-epri", value, sizeof(value))) {
        unsigned priority = 0;
        size_t i = 0;
        for (; value[i]; ++i) {
            if (value[i] < '0' || value[i] > '9') break;
            priority = priority * 10U + (unsigned)(value[i] - '0');
            if (priority > 63) break;
        }
        if (!value[i]) {
            result.encode_priority = priority;
            result.priority_override = 1;
        }
    }
    return result;
}
