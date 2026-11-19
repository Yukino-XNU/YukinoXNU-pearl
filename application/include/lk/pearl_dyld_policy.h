/* SPDX-License-Identifier: MIT */
#pragma once

#define PEARL_DYLD_POLICY_CALL 90
/* dyld 1042 AMFI output ABI: only path environment and interposing. */
#define PEARL_DYLD_PATH_ENV (1U << 1)
#define PEARL_DYLD_INTERPOSE (1U << 6)
#define PEARL_DYLD_UI_FLAGS (PEARL_DYLD_PATH_ENV | PEARL_DYLD_INTERPOSE)

static inline int pearl_dyld_program(const char *path)
{
    static const char *const names[] = {
        "/usr/sbin/mediaserverd",
        "/Applications/PosterBoard.app/PosterBoard",
        "/Applications/PaperBoard.app/PaperBoard",
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard"
    };
    if(!path)return -1;
    for(unsigned i=0;i<4;++i){
        const char *a=path,*b=names[i];
        while(*a && *a==*b){++a;++b;}
        if(!*a && !*b)return (int)i;
    }
    return -1;
}
