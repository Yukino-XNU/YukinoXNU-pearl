/* SPDX-License-Identifier: MIT */
#pragma once

#define PEARL_DYLD_POLICY_CALL 90
/* dyld 1042 AMFI output ABI: only path environment and interposing. */
#define PEARL_DYLD_PATH_ENV (1U << 1)
#define PEARL_DYLD_INTERPOSE (1U << 6)
#define PEARL_DYLD_UI_FLAGS (PEARL_DYLD_PATH_ENV | PEARL_DYLD_INTERPOSE)
#define PEARL_POSTER_DIAGNOSTIC_LIBRARY "/usr/lib/pearl/libpearl-wallpaper-live61.dylib"
#define PEARL_WALLPAPER_DIAGNOSTIC_LIBRARY "/usr/lib/pearl/libpearl-wallpaper-diag.dylib"

enum pearl_dyld_reason {
    PEARL_DYLD_ALLOWED, PEARL_DYLD_NOT_IOS, PEARL_DYLD_DISABLED,
    PEARL_DYLD_PATH, PEARL_DYLD_ENCRYPTED, PEARL_DYLD_SIGNATURE,
    PEARL_DYLD_MOUNT, PEARL_DYLD_TYPE, PEARL_DYLD_ATTRIBUTES,
    PEARL_DYLD_UNSUPPORTED_ATTRIBUTES, PEARL_DYLD_OWNER, PEARL_DYLD_WRITABLE
};
static inline const char *pearl_dyld_reason_name(unsigned reason)
{
    static const char *const names[] = {
        "allowed", "not-ios", "not-opted-in", "not-whitelisted", "encrypted",
        "invalid-code", "not-root-mount", "not-regular", "attributes",
        "unsupported-attributes", "not-root-owner", "writable-executable"
    };
    return reason < sizeof(names)/sizeof(names[0]) ? names[reason] : "unknown";
}

/* Presence only: exact colon-delimited library, never dump the exec env. */
static inline int pearl_dyld_insert_contains(const char *entry, const char *library)
{
    static const char key[] = "DYLD_INSERT_LIBRARIES=";
    if(!entry || !library || !*library)return 0;
    unsigned i=0;
    while(key[i] && entry[i]==key[i])++i;
    if(key[i])return 0;
    const char *at=entry+i;
    while(*at){
        const char *a=at,*b=library;
        while(*a && *a!=':' && *a==*b){++a;++b;}
        if(!*b && (!*a || *a==':'))return 1;
        while(*at && *at!=':')++at;
        if(*at)++at;
    }
    return 0;
}

static inline int pearl_dyld_program(const char *path)
{
    static const char *const names[] = {
        "/usr/sbin/mediaserverd",
        "/Applications/PosterBoard.app/PosterBoard",
        "/Applications/PaperBoard.app/PaperBoard",
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
        "/usr/libexec/sharingd",
        "/usr/libexec/atc",
        "/Applications/Preferences.app/Preferences"
    };
    if(!path)return -1;
    for(unsigned i=0;i<7;++i){
        const char *a=path,*b=names[i];
        while(*a && *a==*b){++a;++b;}
        if(!*a && !*b)return (int)i;
    }
    return -1;
}
