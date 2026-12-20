// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// POSIX <sys/mman.h> protection and flag constants absent from newlib,
// included by shared PAL and System.Native headers on Horizon.

#ifndef HORIZ_SYS_MMAN_H
#define HORIZ_SYS_MMAN_H

#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS

#define MAP_FAILED ((void*)-1)

#define MADV_DONTNEED 4
#define MADV_FREE     8

#define POSIX_MADV_DONTNEED 4

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

#endif // HORIZ_SYS_MMAN_H
