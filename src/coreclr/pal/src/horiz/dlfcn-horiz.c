// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Default weak dlfcn fallbacks for statically linked Horizon applications
// that do not provide their own symbol table or dynamic loader.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <stddef.h>

static __thread const char* s_dlerror;

__attribute__((weak)) void* dlopen(const char* filename, int flags)
{
    (void)filename;
    (void)flags;
    s_dlerror = "dynamic loading is not supported on horiz";
    return NULL;
}

__attribute__((weak)) void* dlsym(void* handle, const char* symbol)
{
    (void)handle;
    (void)symbol;
    s_dlerror = "dynamic loading is not supported on horiz";
    return NULL;
}

__attribute__((weak)) int dlclose(void* handle)
{
    (void)handle;
    return 0;
}

__attribute__((weak)) char* dlerror(void)
{
    const char* err = s_dlerror;
    s_dlerror = NULL;
    return (char*)err;
}

__attribute__((weak)) int dladdr(const void* addr, Dl_info* info)
{
    (void)addr;
    if (info == NULL)
        return 0;

    info->dli_fname = "/application.nro";
#ifndef TARGET_HORIZ_MIRROR
    extern int __system_argc;
    extern char** __system_argv;

    if (__system_argc > 0 && __system_argv[0] != NULL && __system_argv[0][0] != '\0')
        info->dli_fname = __system_argv[0];
#endif
    info->dli_fbase = NULL;
    info->dli_sname = NULL;
    info->dli_saddr = NULL;
    return 1;
}
