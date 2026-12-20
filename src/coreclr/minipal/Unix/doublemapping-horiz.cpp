// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Double mapped executable memory for horiz, backed by an eager 128 MiB
// <switch/kernel/jit.h> primary chunk plus lazy 8 MiB overflow chunks on
// Horizon OS (Switch 1 nx and Switch 2 ounce via libkaihen) or memfd/mmap
// chunks on the Linux TARGET_HORIZ_MIRROR build.

#include <atomic>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef TARGET_HORIZ_MIRROR
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#else
#include <switch.h>
#ifdef __SWITCH2__
#include <kaihen.h>
#endif
#endif

#include "minipal.h"
#include "horiz_host.h"

namespace
{
    constexpr size_t DefaultInitialChunkSize = 128 * 1024 * 1024;
    constexpr size_t OverflowChunkSize = 8 * 1024 * 1024;
    constexpr size_t PageSize = 4096;
    constexpr size_t MaxPossibleChunks = 64;
    constexpr size_t VirtualOffsetCap = 2048ULL * 1024 * 1024 * 1024;

#if !defined(__SWITCH2__) && !defined(TARGET_HORIZ_MIRROR)
    // Switch 1 (nx): 128 MiB eager primary chunk + up to 4 x 8 MiB overflow = 160 MiB
    // (at most 5 KCodeMemory objects, leaving headroom within Horizon's per-process limit).
    constexpr size_t DefaultReserveSize = 160 * 1024 * 1024;
#else
    // Switch 2 (ounce) and Linux horiz mirror: 128 MiB primary + up to 16 x 8 MiB overflow = 256 MiB.
    constexpr size_t DefaultReserveSize = 256 * 1024 * 1024;
#endif

    struct FreeSpan
    {
        FreeSpan* next;
        size_t offset;
        size_t size;
    };

    struct Chunk
    {
        uint8_t* rx;
        uint8_t* rw;
        size_t size;
#ifdef TARGET_HORIZ_MIRROR
        uint8_t* rxWriteBacking;
#else
        Jit jit;
#endif
        FreeSpan* freeList;
        size_t usedBytes;
#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
        uint64_t* zeroPublished;
#endif
    };

    struct DoubleMapper
    {
        pthread_mutex_t lock;
        size_t maxReserveBytes;
        size_t initialChunkSize;
        std::atomic<size_t> numChunks;
        std::atomic<size_t> backedBytes;
        std::atomic<size_t> usedBytes;
#ifdef TARGET_HORIZ_MIRROR
        bool stagedAlias;
#endif
#ifdef __SWITCH2__
        Service roService;
#endif
        Chunk chunks[MaxPossibleChunks];
    };

    DoubleMapper* g_mapper;

    size_t AlignUp(size_t value, size_t alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    bool ParseHexSizeEnv(const char* name, size_t* outValue)
    {
        const char* value = getenv(name);
        if (value == nullptr || value[0] == '\0')
            return false;

        char* end = nullptr;
        unsigned long long parsed = strtoull(value, &end, 16);
        if (*end != '\0' || parsed == 0 || parsed > VirtualOffsetCap)
            return false;

        size_t aligned = AlignUp(static_cast<size_t>(parsed), PageSize);
        if (aligned < static_cast<size_t>(parsed))
            return false;

        *outValue = aligned;
        return true;
    }

    void GetConfiguredSizes(size_t* outReserveBytes, size_t* outInitialChunkSize)
    {
        size_t reserveBytes = DefaultReserveSize;
        size_t parsedReserve = 0;
        if (ParseHexSizeEnv("DOTNET_HorizCodeArenaReserve", &parsedReserve))
            reserveBytes = parsedReserve;
        if (reserveBytes < PageSize)
            reserveBytes = PageSize;

        size_t initialChunkSize = DefaultInitialChunkSize;
        size_t parsedInitial = 0;
        if (ParseHexSizeEnv("DOTNET_HorizCodeArenaInitial", &parsedInitial))
            initialChunkSize = parsedInitial;
        if (initialChunkSize < PageSize)
            initialChunkSize = PageSize;
        if (initialChunkSize > reserveBytes)
            initialChunkSize = reserveBytes;

        *outReserveBytes = reserveBytes;
        *outInitialChunkSize = initialChunkSize;
    }

    bool IsStagedAlias(const DoubleMapper* mapper)
    {
#ifdef __SWITCH2__
        (void)mapper;
        return true;
#elif defined(TARGET_HORIZ_MIRROR)
        return mapper->stagedAlias;
#else
        (void)mapper;
        return false;
#endif
    }

#ifdef TARGET_HORIZ_MIRROR
    void* MirrorMmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset)
    {
        long ret = syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
        if (ret < 0 && ret >= -4095)
            return MAP_FAILED;
        return reinterpret_cast<void*>(ret);
    }

    void MirrorMunmap(void* addr, size_t length)
    {
        if (addr != nullptr)
            syscall(SYS_munmap, addr, length);
    }
#endif

    bool PublishSlice(const DoubleMapper* mapper, Chunk* chunk, size_t offset, size_t size)
    {
        if (size == 0)
            return true;
        if (offset > chunk->size || size > chunk->size - offset)
            return false;

#ifdef __SWITCH2__
        Service ro = mapper->roService;
        const struct {
            u64 pid_placeholder;
            u64 destination;
            u64 offset;
            u64 size;
        } in = {0, reinterpret_cast<u64>(jitGetRxAddr(&chunk->jit)), offset, size};
        return R_SUCCEEDED(serviceDispatchIn(&ro, KaihenRoCommand_PublishJitAlias, in,
                                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                                             .buffers = {{chunk->rw + offset, size}},
                                             .in_send_pid = true));
#elif defined(TARGET_HORIZ_MIRROR)
        if (mapper->stagedAlias)
        {
            memcpy(chunk->rxWriteBacking + offset, chunk->rw + offset, size);
            // Clean D-cache to PoU at the writable backing VA, then invalidate I-cache at RX.
            __builtin___clear_cache(reinterpret_cast<char*>(chunk->rxWriteBacking + offset),
                                    reinterpret_cast<char*>(chunk->rxWriteBacking + offset + size));
            __builtin___clear_cache(reinterpret_cast<char*>(chunk->rx + offset),
                                    reinterpret_cast<char*>(chunk->rx + offset + size));
        }
        else
        {
            __builtin___clear_cache(reinterpret_cast<char*>(chunk->rw + offset),
                                    reinterpret_cast<char*>(chunk->rw + offset + size));
        }
        return true;
#else
        (void)mapper;
        (void)chunk;
        return true;
#endif
    }

#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
    void SetZeroPublishedRange(Chunk* chunk, size_t firstPage, size_t endPage)
    {
        for (size_t p = firstPage; p < endPage; p++)
        {
            chunk->zeroPublished[p >> 6] |= (uint64_t(1) << (p & 63));
        }
    }

    bool EnsurePagesZeroPublished(DoubleMapper* mapper, Chunk* chunk, size_t offset, size_t size)
    {
        if (!IsStagedAlias(mapper) || size == 0)
            return true;

        size_t firstPage = offset / PageSize;
        size_t endPage = (offset + size + PageSize - 1) / PageSize;
        size_t p = firstPage;
        while (p < endPage)
        {
            if ((chunk->zeroPublished[p >> 6] & (uint64_t(1) << (p & 63))) != 0)
            {
                p++;
                continue;
            }

            size_t runStart = p;
            p++;
            while (p < endPage && (chunk->zeroPublished[p >> 6] & (uint64_t(1) << (p & 63))) == 0)
            {
                p++;
            }

            size_t runOffset = runStart * PageSize;
            size_t runSize = (p - runStart) * PageSize;
            if (!PublishSlice(mapper, chunk, runOffset, runSize))
                return false;

            SetZeroPublishedRange(chunk, runStart, p);
        }

        return true;
    }
#endif

    void DestroyChunk(Chunk* chunk)
    {
        FreeSpan* span = chunk->freeList;
        while (span != nullptr)
        {
            FreeSpan* next = span->next;
            free(span);
            span = next;
        }
        chunk->freeList = nullptr;

#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
        free(chunk->zeroPublished);
        chunk->zeroPublished = nullptr;
#endif

#ifdef TARGET_HORIZ_MIRROR
        MirrorMunmap(chunk->rx, chunk->size);
        MirrorMunmap(chunk->rw, chunk->size);
        MirrorMunmap(chunk->rxWriteBacking, chunk->size);
        chunk->rx = nullptr;
        chunk->rw = nullptr;
        chunk->rxWriteBacking = nullptr;
#else
        if (chunk->rx != nullptr || chunk->rw != nullptr)
        {
            jitClose(&chunk->jit);
            chunk->rx = nullptr;
            chunk->rw = nullptr;
        }
#endif
        chunk->size = 0;
    }

    bool InitChunk(DoubleMapper* mapper, Chunk* chunk, size_t chunkSize)
    {
        memset(chunk, 0, sizeof(*chunk));

        FreeSpan* initialSpan = static_cast<FreeSpan*>(malloc(sizeof(FreeSpan)));
        if (initialSpan == nullptr)
            return false;

        initialSpan->next = nullptr;
        initialSpan->offset = 0;
        initialSpan->size = chunkSize;

#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
        size_t numPages = chunkSize / PageSize;
        size_t bitmapWords = (numPages + 63) / 64;
        uint64_t* zeroPublished = static_cast<uint64_t*>(calloc(bitmapWords, sizeof(uint64_t)));
        if (zeroPublished == nullptr)
        {
            free(initialSpan);
            return false;
        }
#endif

#ifdef TARGET_HORIZ_MIRROR
        int fd = static_cast<int>(syscall(SYS_memfd_create, "horiz-code-chunk", MFD_CLOEXEC));
        if (fd < 0)
        {
            free(zeroPublished);
            free(initialSpan);
            return false;
        }
        if (ftruncate(fd, static_cast<off_t>(chunkSize)) != 0)
        {
            close(fd);
            free(zeroPublished);
            free(initialSpan);
            return false;
        }

        void* rx = MirrorMmap(nullptr, chunkSize, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        void* rw = nullptr;
        void* rxWriteBacking = nullptr;
        if (rx != MAP_FAILED)
        {
            if (mapper->stagedAlias)
            {
                rxWriteBacking = MirrorMmap(nullptr, chunkSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                rw = MirrorMmap(nullptr, chunkSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (rxWriteBacking != MAP_FAILED)
                {
                    // Poison uncommitted RX pages so any read/exec before Commit or Publish fails immediately.
                    memset(rxWriteBacking, 0xDE, chunkSize);
                }
            }
            else
            {
                rw = MirrorMmap(nullptr, chunkSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            }
        }
        close(fd);

        if (rx == MAP_FAILED || rw == MAP_FAILED || (mapper->stagedAlias && rxWriteBacking == MAP_FAILED))
        {
            if (rx != MAP_FAILED)
                MirrorMunmap(rx, chunkSize);
            if (rw != MAP_FAILED)
                MirrorMunmap(rw, chunkSize);
            if (rxWriteBacking != nullptr && rxWriteBacking != MAP_FAILED)
                MirrorMunmap(rxWriteBacking, chunkSize);
            free(zeroPublished);
            free(initialSpan);
            return false;
        }

        chunk->rx = static_cast<uint8_t*>(rx);
        chunk->rw = static_cast<uint8_t*>(rw);
        chunk->rxWriteBacking = static_cast<uint8_t*>(rxWriteBacking);
        chunk->zeroPublished = zeroPublished;
#else
        (void)mapper;
        Result rc = jitCreate(&chunk->jit, chunkSize);
        if (R_FAILED(rc))
        {
#ifdef __SWITCH2__
            free(zeroPublished);
#endif
            free(initialSpan);
            return false;
        }

        chunk->rx = static_cast<uint8_t*>(jitGetRxAddr(&chunk->jit));
        chunk->rw = static_cast<uint8_t*>(jitGetRwAddr(&chunk->jit));
#ifdef __SWITCH2__
        // Switch 2 (ounce) requires -lkaihen's persistent alias mode (distinct staging rw_addr).
        if (chunk->rx == nullptr || chunk->rw == nullptr || chunk->rw == chunk->jit.src_addr)
        {
            jitClose(&chunk->jit);
            free(zeroPublished);
            free(initialSpan);
            return false;
        }
        memset(chunk->rw, 0, chunkSize);
        chunk->zeroPublished = zeroPublished;
#else
        if (chunk->rx == nullptr || chunk->rw == nullptr)
        {
            jitClose(&chunk->jit);
            free(initialSpan);
            return false;
        }
        memset(chunk->rw, 0, chunkSize);
        rc = jitTransitionToExecutable(&chunk->jit);
        if (R_FAILED(rc))
        {
            jitClose(&chunk->jit);
            free(initialSpan);
            return false;
        }
#endif
#endif

        chunk->size = chunkSize;
        chunk->freeList = initialSpan;
        return true;
    }

    Chunk* EnsureNextChunk(DoubleMapper* mapper, size_t minRequiredSize)
    {
        size_t count = mapper->numChunks.load(std::memory_order_relaxed);
        size_t currentBacked = mapper->backedBytes.load(std::memory_order_relaxed);
        if (count >= MaxPossibleChunks || currentBacked >= mapper->maxReserveBytes)
        {
            return nullptr;
        }

        size_t remaining = mapper->maxReserveBytes - currentBacked;
        size_t chunkSize = (count == 0) ? mapper->initialChunkSize : OverflowChunkSize;
        if (chunkSize < minRequiredSize)
            chunkSize = AlignUp(minRequiredSize, PageSize);
        if (chunkSize > remaining)
            chunkSize = remaining;
        if (chunkSize < minRequiredSize || chunkSize == 0)
        {
            return nullptr;
        }

        Chunk* chunk = &mapper->chunks[count];
        if (!InitChunk(mapper, chunk, chunkSize))
        {
            return nullptr;
        }

        size_t newBacked = currentBacked + chunkSize;
        mapper->backedBytes.store(newBacked, std::memory_order_release);
        mapper->numChunks.store(count + 1, std::memory_order_release);
        return chunk;
    }

    uint8_t* AllocFromChunk(Chunk* chunk, size_t size, size_t minOffset, size_t maxOffset)
    {
        if (maxOffset <= minOffset || maxOffset - minOffset < size)
            return nullptr;

        FreeSpan* prev = nullptr;
        for (FreeSpan* span = chunk->freeList; span != nullptr; prev = span, span = span->next)
        {
            size_t spanEnd = span->offset + span->size;
            if (spanEnd <= minOffset)
                continue;
            if (span->offset >= maxOffset)
                break;

            size_t lo = span->offset >= minOffset ? span->offset : AlignUp(minOffset, PageSize);
            size_t hi = spanEnd <= maxOffset ? spanEnd : maxOffset;
            if (hi < lo || hi - lo < size)
                continue;

            size_t allocEnd = lo + size;
            if (lo == span->offset && allocEnd == spanEnd)
            {
                if (prev != nullptr)
                    prev->next = span->next;
                else
                    chunk->freeList = span->next;
                free(span);
            }
            else if (lo == span->offset)
            {
                span->offset = allocEnd;
                span->size = spanEnd - allocEnd;
            }
            else if (allocEnd == spanEnd)
            {
                span->size = lo - span->offset;
            }
            else
            {
                FreeSpan* tail = static_cast<FreeSpan*>(malloc(sizeof(FreeSpan)));
                if (tail == nullptr)
                    return nullptr;
                tail->offset = allocEnd;
                tail->size = spanEnd - allocEnd;
                tail->next = span->next;
                span->size = lo - span->offset;
                span->next = tail;
            }

            chunk->usedBytes += size;
            return chunk->rx + lo;
        }

        return nullptr;
    }

    bool FreeToChunk(Chunk* chunk, size_t offset, size_t size)
    {
        if (size == 0 || offset > chunk->size || size > chunk->size - offset)
            return false;

        FreeSpan* prev = nullptr;
        FreeSpan* curr = chunk->freeList;
        while (curr != nullptr && curr->offset < offset)
        {
            prev = curr;
            curr = curr->next;
        }

        if (prev != nullptr && prev->offset + prev->size > offset)
            return false;
        if (curr != nullptr && offset + size > curr->offset)
            return false;

        bool mergePrev = (prev != nullptr && prev->offset + prev->size == offset);
        bool mergeCurr = (curr != nullptr && offset + size == curr->offset);

        if (mergePrev && mergeCurr)
        {
            prev->size += size + curr->size;
            prev->next = curr->next;
            free(curr);
        }
        else if (mergePrev)
        {
            prev->size += size;
        }
        else if (mergeCurr)
        {
            curr->offset = offset;
            curr->size += size;
        }
        else
        {
            FreeSpan* node = static_cast<FreeSpan*>(malloc(sizeof(FreeSpan)));
            if (node == nullptr)
                return false;
            node->offset = offset;
            node->size = size;
            node->next = curr;
            if (prev != nullptr)
                prev->next = node;
            else
                chunk->freeList = node;
        }

        chunk->usedBytes -= size;
        return true;
    }

    bool HasAnyFreeBlockOfSize(const DoubleMapper* mapper, size_t size)
    {
        size_t count = mapper->numChunks.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; i++)
        {
            for (const FreeSpan* span = mapper->chunks[i].freeList; span != nullptr; span = span->next)
            {
                if (span->size >= size)
                    return true;
            }
        }
        return false;
    }

    uint8_t* TryAllocInAddressWindow(Chunk* chunk, size_t size, uintptr_t loAddr, uintptr_t hiAddr)
    {
        uintptr_t chunkStart = reinterpret_cast<uintptr_t>(chunk->rx);
        uintptr_t chunkEnd = chunkStart + chunk->size;
        if (hiAddr <= chunkStart || loAddr >= chunkEnd)
            return nullptr;

        size_t minOffset = loAddr > chunkStart ? static_cast<size_t>(loAddr - chunkStart) : 0;
        size_t maxOffset = hiAddr < chunkEnd ? static_cast<size_t>(hiAddr - chunkStart) : chunk->size;
        maxOffset &= ~(PageSize - 1);
        return AllocFromChunk(chunk, size, minOffset, maxOffset);
    }

    Chunk* FindChunkByRX(DoubleMapper* mapper, const void* address, size_t size, size_t* outOffset)
    {
        uintptr_t addr = reinterpret_cast<uintptr_t>(address);
        size_t count = mapper->numChunks.load(std::memory_order_acquire);
        for (size_t i = 0; i < count; i++)
        {
            Chunk* chunk = &mapper->chunks[i];
            if (size > chunk->size)
                continue;
            uintptr_t base = reinterpret_cast<uintptr_t>(chunk->rx);
            if (addr >= base && addr - base <= chunk->size - size)
            {
                size_t offset = static_cast<size_t>(addr - base);
                if (size == 0 && offset == chunk->size)
                    continue;
                *outOffset = offset;
                return chunk;
            }
        }
        return nullptr;
    }

    Chunk* FindChunkByRW(DoubleMapper* mapper, const void* address, size_t size, size_t* outOffset)
    {
        uintptr_t addr = reinterpret_cast<uintptr_t>(address);
        size_t count = mapper->numChunks.load(std::memory_order_acquire);
        for (size_t i = 0; i < count; i++)
        {
            Chunk* chunk = &mapper->chunks[i];
            if (size > chunk->size)
                continue;
            uintptr_t base = reinterpret_cast<uintptr_t>(chunk->rw);
            if (addr >= base && addr - base <= chunk->size - size)
            {
                size_t offset = static_cast<size_t>(addr - base);
                if (size == 0 && offset == chunk->size)
                    continue;
                *outOffset = offset;
                return chunk;
            }
        }
        return nullptr;
    }

    Chunk* FindChunkByEither(DoubleMapper* mapper, const void* address, size_t size, size_t* outOffset)
    {
        Chunk* chunk = FindChunkByRX(mapper, address, size, outOffset);
        if (chunk != nullptr)
            return chunk;
        return FindChunkByRW(mapper, address, size, outOffset);
    }

    void NoteAllocationLocked(DoubleMapper* mapper, size_t size)
    {
        mapper->usedBytes.fetch_add(size, std::memory_order_relaxed);
    }
}

bool VMToOSInterface::CreateDoubleMemoryMapper(void** pHandle, size_t* pMaxExecutableCodeSize)
{
    DoubleMapper* mapper = static_cast<DoubleMapper*>(calloc(1, sizeof(DoubleMapper)));
    if (mapper == nullptr)
        return false;

    if (pthread_mutex_init(&mapper->lock, nullptr) != 0)
    {
        free(mapper);
        return false;
    }

    GetConfiguredSizes(&mapper->maxReserveBytes, &mapper->initialChunkSize);
    mapper->numChunks.store(0, std::memory_order_relaxed);
    mapper->backedBytes.store(0, std::memory_order_relaxed);
    mapper->usedBytes.store(0, std::memory_order_relaxed);
#ifdef TARGET_HORIZ_MIRROR
    const char* stagedEnv = getenv("DOTNET_HorizMirrorStagedAlias");
    mapper->stagedAlias = (stagedEnv != nullptr && stagedEnv[0] != '\0' && strcmp(stagedEnv, "0") != 0);
#endif

#ifdef __SWITCH2__
    Result roRc = kaihenGetRoSession(&mapper->roService);
    if (R_FAILED(roRc))
    {
        pthread_mutex_destroy(&mapper->lock);
        free(mapper);
        return false;
    }
#endif

    // Allocate the primary Jit chunk eagerly at startup while the native heap
    // is unfragmented; subsequent overflow chunks grow lazily in 8 MiB steps.
    if (EnsureNextChunk(mapper, mapper->initialChunkSize) == nullptr)
    {
        pthread_mutex_destroy(&mapper->lock);
        free(mapper);
        return false;
    }

    g_mapper = mapper;
    *pHandle = mapper;
    // ExecutableAllocator::AllocateOffset bumps m_freeOffset monotonically and only
    // recycles exact-size BlockRX entries, whereas DoubleMapper coalesces freed ranges
    // inside its Jit chunks and enforces maxReserveBytes directly.
    *pMaxExecutableCodeSize = VirtualOffsetCap;
    return true;
}

void VMToOSInterface::DestroyDoubleMemoryMapper(void* mapperHandle)
{
    DoubleMapper* mapper = static_cast<DoubleMapper*>(mapperHandle);
    if (mapper == nullptr)
        return;

    if (g_mapper == mapper)
        g_mapper = nullptr;

    pthread_mutex_lock(&mapper->lock);
    size_t count = mapper->numChunks.load(std::memory_order_relaxed);
    for (size_t i = 0; i < count; i++)
    {
        DestroyChunk(&mapper->chunks[i]);
    }
    mapper->numChunks.store(0, std::memory_order_relaxed);
    mapper->backedBytes.store(0, std::memory_order_relaxed);
    mapper->usedBytes.store(0, std::memory_order_relaxed);
    pthread_mutex_unlock(&mapper->lock);

    pthread_mutex_destroy(&mapper->lock);
    free(mapper);
}

void* VMToOSInterface::ReserveDoubleMappedMemory(void* mapperHandle, size_t offset, size_t size, const void* rangeStart, const void* rangeEnd)
{
    (void)offset;

    DoubleMapper* mapper = static_cast<DoubleMapper*>(mapperHandle);
    if (mapper == nullptr || size == 0)
        return nullptr;

    size_t alignedSize = AlignUp(size, PageSize);
    if (alignedSize < size || alignedSize > mapper->maxReserveBytes)
        return nullptr;

    pthread_mutex_lock(&mapper->lock);
    uint8_t* result = nullptr;

    if (rangeStart != nullptr && rangeStart == rangeEnd)
    {
        // ReserveAt(baseAddressRX, size)
        size_t chunkOffset = 0;
        Chunk* chunk = FindChunkByRX(mapper, rangeStart, alignedSize, &chunkOffset);
        if (chunk != nullptr && (chunkOffset & (PageSize - 1)) == 0)
        {
            result = AllocFromChunk(chunk, alignedSize, chunkOffset, chunkOffset + alignedSize);
        }
    }
    else if (rangeStart != nullptr || rangeEnd != nullptr)
    {
        // ReserveWithinRange(size, loAddress, hiAddress)
        uintptr_t loAddr = reinterpret_cast<uintptr_t>(rangeStart);
        uintptr_t hiAddr = rangeEnd != nullptr ? reinterpret_cast<uintptr_t>(rangeEnd) : UINTPTR_MAX;
        if (hiAddr > loAddr && hiAddr - loAddr >= alignedSize)
        {
            size_t count = mapper->numChunks.load(std::memory_order_relaxed);
            for (size_t i = 0; i < count; i++)
            {
                result = TryAllocInAddressWindow(&mapper->chunks[i], alignedSize, loAddr, hiAddr);
                if (result != nullptr)
                    break;
            }

            // Allocate a new overflow chunk during ReserveWithinRange only if no existing
            // chunk can satisfy an unconstrained fallback Reserve(size) anyway.
            if (result == nullptr && !HasAnyFreeBlockOfSize(mapper, alignedSize))
            {
                Chunk* newChunk = EnsureNextChunk(mapper, alignedSize);
                if (newChunk != nullptr)
                {
                    result = TryAllocInAddressWindow(newChunk, alignedSize, loAddr, hiAddr);
                }
            }
        }
    }
    else
    {
        // Unconstrained Reserve(size)
        size_t count = mapper->numChunks.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; i++)
        {
            result = AllocFromChunk(&mapper->chunks[i], alignedSize, 0, mapper->chunks[i].size);
            if (result != nullptr)
                break;
        }

        if (result == nullptr)
        {
            Chunk* newChunk = EnsureNextChunk(mapper, alignedSize);
            if (newChunk != nullptr)
            {
                result = AllocFromChunk(newChunk, alignedSize, 0, newChunk->size);
            }
        }
    }

    if (result != nullptr)
    {
        NoteAllocationLocked(mapper, alignedSize);
    }

    pthread_mutex_unlock(&mapper->lock);
    return result;
}

void* VMToOSInterface::CommitDoubleMappedMemory(void* pStart, size_t size, bool isExecutable)
{
    (void)isExecutable;

    DoubleMapper* mapper = g_mapper;
    size_t chunkOffset = 0;
    if (mapper == nullptr)
        return nullptr;

    Chunk* chunk = FindChunkByRX(mapper, pStart, size, &chunkOffset);
    if (chunk == nullptr)
        return nullptr;

#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
    if (IsStagedAlias(mapper) && size != 0)
    {
        pthread_mutex_lock(&mapper->lock);
        bool ok = EnsurePagesZeroPublished(mapper, chunk, chunkOffset, size);
        pthread_mutex_unlock(&mapper->lock);
        if (!ok)
            return nullptr;
    }
#endif

    return pStart;
}

bool VMToOSInterface::ReleaseDoubleMappedMemory(void* mapperHandle, void* pStart, size_t offset, size_t size)
{
    (void)offset;

    DoubleMapper* mapper = static_cast<DoubleMapper*>(mapperHandle);
    if (mapper == nullptr || size == 0)
        return false;

    size_t alignedSize = AlignUp(size, PageSize);
    if (alignedSize < size || alignedSize > mapper->maxReserveBytes)
        return false;

    size_t chunkOffset = 0;
    Chunk* chunk = FindChunkByRX(mapper, pStart, alignedSize, &chunkOffset);
    if (chunk == nullptr || (chunkOffset & (PageSize - 1)) != 0)
        return false;

    pthread_mutex_lock(&mapper->lock);
    if (!FreeToChunk(chunk, chunkOffset, alignedSize))
    {
        pthread_mutex_unlock(&mapper->lock);
        return false;
    }

    mapper->usedBytes.fetch_sub(alignedSize, std::memory_order_relaxed);
    memset(chunk->rw + chunkOffset, 0, alignedSize);

    bool ok = true;
#if defined(__SWITCH2__) || defined(TARGET_HORIZ_MIRROR)
    if (IsStagedAlias(mapper))
    {
        ok = PublishSlice(mapper, chunk, chunkOffset, alignedSize);
        if (ok)
        {
            SetZeroPublishedRange(chunk, chunkOffset / PageSize, (chunkOffset + alignedSize) / PageSize);
        }
    }
#else
    armDCacheFlush(chunk->rw + chunkOffset, alignedSize);
    armICacheInvalidate(chunk->rx + chunkOffset, alignedSize);
#endif
    pthread_mutex_unlock(&mapper->lock);
    return ok;
}

void* VMToOSInterface::GetRWMapping(void* mapperHandle, void* pStart, size_t offset, size_t size)
{
    (void)offset;

    DoubleMapper* mapper = static_cast<DoubleMapper*>(mapperHandle);
    if (mapper == nullptr)
        return nullptr;

    size_t chunkOffset = 0;
    Chunk* chunk = FindChunkByRX(mapper, pStart, size, &chunkOffset);
    if (chunk == nullptr)
        return nullptr;

    return chunk->rw + chunkOffset;
}

bool VMToOSInterface::ReleaseRWMapping(void* pStart, size_t size)
{
    DoubleMapper* mapper = g_mapper;
    size_t chunkOffset = 0;
    return mapper != nullptr && FindChunkByRW(mapper, pStart, size, &chunkOffset) != nullptr;
}

bool VMToOSInterface::AllocateThunksFromTemplateRespectsStartAddress()
{
    return false;
}

void* VMToOSInterface::CreateTemplate(void* pImageTemplate, size_t templateSize, void (*codePageGenerator)(uint8_t* pageBase, uint8_t* pageBaseRX, size_t size))
{
    (void)pImageTemplate;
    (void)templateSize;
    (void)codePageGenerator;
    return nullptr;
}

void* VMToOSInterface::AllocateThunksFromTemplate(void* pTemplate, size_t templateSize, void* pStart, void (*dataPageGenerator)(uint8_t* pageBase, size_t size))
{
    (void)pTemplate;
    (void)templateSize;
    (void)pStart;
    (void)dataPageGenerator;
    return nullptr;
}

bool VMToOSInterface::FreeThunksFromTemplate(void* thunks, size_t templateSize)
{
    (void)thunks;
    (void)templateSize;
    return false;
}

__attribute__((visibility("default")))
bool minipal_horiz_get_write_alias(void* address, void** writable, size_t* available)
{
    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return false;

    size_t chunkOffset = 0;
    Chunk* chunk = FindChunkByRX(mapper, address, 1, &chunkOffset);
    if (chunk == nullptr)
        return false;

    if (writable != nullptr)
        *writable = chunk->rw + chunkOffset;
    if (available != nullptr)
        *available = chunk->size - chunkOffset;
    return true;
}

__attribute__((visibility("default")))
bool minipal_horiz_publish_write_alias(void* rwAddress, size_t size)
{
    if (size == 0)
        return true;

    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return false;

    size_t chunkOffset = 0;
    Chunk* chunk = FindChunkByRW(mapper, rwAddress, size, &chunkOffset);
    if (chunk == nullptr)
        return false;

    return PublishSlice(mapper, chunk, chunkOffset, size);
}

__attribute__((visibility("default")))
bool minipal_horiz_flush_instruction_cache(void* address, size_t size)
{
    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return false;

    size_t chunkOffset = 0;
    Chunk* chunk = FindChunkByEither(mapper, address, size, &chunkOffset);
    if (chunk == nullptr)
        return false;

    if (size == 0)
        return true;

#ifdef TARGET_HORIZ_MIRROR
    if (!PublishSlice(mapper, chunk, chunkOffset, size))
        return false;
    __builtin___clear_cache(reinterpret_cast<char*>(chunk->rx + chunkOffset),
                            reinterpret_cast<char*>(chunk->rx + chunkOffset + size));
    return true;
#elif defined(__SWITCH2__)
    if (!PublishSlice(mapper, chunk, chunkOffset, size))
        return false;
    armICacheInvalidate(chunk->rx + chunkOffset, size);
    return true;
#else
    armDCacheFlush(chunk->rw + chunkOffset, size);
    armICacheInvalidate(chunk->rx + chunkOffset, size);
    return true;
#endif
}

__attribute__((visibility("default")))
bool minipal_horiz_get_code_arena_info(size_t* reserved, size_t* backed, size_t* chunks)
{
    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return false;

    size_t count = mapper->numChunks.load(std::memory_order_acquire);
    size_t backedSize = mapper->backedBytes.load(std::memory_order_acquire);
    if (reserved != nullptr)
        *reserved = mapper->maxReserveBytes;
    if (backed != nullptr)
        *backed = backedSize;
    if (chunks != nullptr)
        *chunks = count;
    return true;
}

__attribute__((visibility("default")))
size_t minipal_horiz_get_code_arena_used(void)
{
    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return 0;

    return mapper->usedBytes.load(std::memory_order_relaxed);
}

__attribute__((visibility("default")))
void* minipal_horiz_reserve_code(size_t size, void** writable)
{
    if (writable == nullptr || size == 0)
        return nullptr;
    *writable = nullptr;

    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr)
        return nullptr;

    size_t alignedSize = AlignUp(size, PageSize);
    if (alignedSize < size)
        return nullptr;

    void* rx = VMToOSInterface::ReserveDoubleMappedMemory(mapper, 0, alignedSize, nullptr, nullptr);
    if (rx == nullptr)
        return nullptr;

    if (VMToOSInterface::CommitDoubleMappedMemory(rx, alignedSize, true) == nullptr)
    {
        VMToOSInterface::ReleaseDoubleMappedMemory(mapper, rx, 0, alignedSize);
        return nullptr;
    }

    void* rw = VMToOSInterface::GetRWMapping(mapper, rx, 0, alignedSize);
    if (rw == nullptr)
    {
        VMToOSInterface::ReleaseDoubleMappedMemory(mapper, rx, 0, alignedSize);
        return nullptr;
    }

    *writable = rw;
    return rx;
}

__attribute__((visibility("default")))
bool minipal_horiz_release_code(void* rxAddress, size_t size)
{
    DoubleMapper* mapper = g_mapper;
    if (mapper == nullptr || rxAddress == nullptr || size == 0)
        return false;

    size_t alignedSize = AlignUp(size, PageSize);
    if (alignedSize < size)
        return false;

    return VMToOSInterface::ReleaseDoubleMappedMemory(mapper, rxAddress, 0, alignedSize);
}
