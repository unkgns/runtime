// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// POSIX dynamic loading declarations for Horizon OS. Chains to the platform
// header when present (libounce) and adds Dl_info / dladdr.

#ifndef HORIZ_DLFCN_H
#define HORIZ_DLFCN_H

#if __has_include_next(<dlfcn.h>)
#include_next <dlfcn.h>
#else

#ifdef __cplusplus
extern "C" {
#endif

#define RTLD_LAZY    0x001
#define RTLD_NOW     0x002
#define RTLD_LOCAL   0x000
#define RTLD_GLOBAL  0x100
#define RTLD_DEFAULT ((void*)0)
#define RTLD_NEXT    ((void*)-1)

void* dlopen(const char* filename, int flags);
void* dlsym(void* handle, const char* symbol);
int   dlclose(void* handle);
char* dlerror(void);

#ifdef __cplusplus
}
#endif

#endif // __has_include_next(<dlfcn.h>)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    const char* dli_fname;
    void*       dli_fbase;
    const char* dli_sname;
    void*       dli_saddr;
} Dl_info;

int dladdr(const void* addr, Dl_info* info);

#ifdef __cplusplus
}
#endif

#endif // HORIZ_DLFCN_H
