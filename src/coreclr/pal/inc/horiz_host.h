// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Contract between the horiz runtime and the application that links it.
//
// On Horizon the runtime is linked statically into the application, which owns
// process startup, the heap layout and the native libraries. The application
// configures the runtime through the functions below before it initializes the
// runtime, and may implement the hooks to provide services the OS does not have.

#ifndef __HORIZ_HOST_H__
#define __HORIZ_HOST_H__

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

//
// Implemented by the runtime
//

#if defined(__GNUC__) || defined(__clang__)
#define HORIZ_HOST_API __attribute__((visibility("default")))
#else
#define HORIZ_HOST_API
#endif

// Translate an address in the runtime's executable code arena to its writable
// alias. Returns false for addresses outside the arena or in parts of it that are
// not backed yet. *available is the number of bytes from the address to the end
// of the backed memory.
HORIZ_HOST_API bool minipal_horiz_get_write_alias(void* address, void** writable, size_t* available);

// Make code written through the writable alias visible to instruction fetch.
// Accepts either alias. Returns false for ranges that are not entirely in backed
// memory of the arena.
HORIZ_HOST_API bool minipal_horiz_flush_instruction_cache(void* address, size_t size);

// Publish non-instruction data written through the writable alias so reads from
// the executable alias observe it on staged-alias targets (Switch 2 / ounce and
// Linux mirror with DOTNET_HorizMirrorStagedAlias=1). No-op returning true on
// coherent targets (Switch 1 / nx).
HORIZ_HOST_API bool minipal_horiz_publish_write_alias(void* rwAddress, size_t size);

// The code arena allocates up to DOTNET_HorizCodeArenaReserve bytes (hexadecimal;
// defaults to 160 MB on Switch 1 / nx and 256 MB on Switch 2 / ounce and mirror),
// starting with an eager 128 MB initial Jit chunk (overridable via
// DOTNET_HorizCodeArenaInitial) and growing lazily in 8 MB overflow chunks as
// needed. Reports the maximum configured size, the currently allocated chunk
// bytes, and the number of Jit chunks in use. Any pointer may be NULL. Returns
// false before the arena is created.
HORIZ_HOST_API bool minipal_horiz_get_code_arena_info(size_t* reserved, size_t* backed, size_t* chunks);

// Reserve and commit a 4 KB-aligned slice from the runtime's executable code
// arena for external dynamic code generators and trampolines. Returns the
// executable (RX) address and stores its writable (RW) alias in *writable, or
// returns NULL on failure.
HORIZ_HOST_API void* minipal_horiz_reserve_code(size_t size, void** writable);

// Release a slice previously returned by minipal_horiz_reserve_code.
HORIZ_HOST_API bool minipal_horiz_release_code(void* rxAddress, size_t size);

// Number of bytes currently allocated inside the backed Jit chunks.
HORIZ_HOST_API size_t minipal_horiz_get_code_arena_used(void);

// FlushProcessWriteBuffers: execute a full memory barrier on every other thread
// known to the runtime, by pausing and resuming each with svcSetThreadActivity.
// Used by the PAL and the GC; costs two system calls per thread. Device only (the
// horiz mirror uses membarrier).
void horiz_flush_process_write_buffers(void);

//
// Hooks the application may implement (the runtime has weak defaults)
//

// Called when the runtime terminates the process (Environment.Exit and
// unhandled exceptions) so that the application can shut down the services
// it started. Does not return.
void runtime_exit_pal_terminate(int exitCode);

#ifdef __cplusplus
}
#endif

#endif // __HORIZ_HOST_H__
