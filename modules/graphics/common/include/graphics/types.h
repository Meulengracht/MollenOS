/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 */

#ifndef __GRAPHICS_TYPES_H__
#define __GRAPHICS_TYPES_H__

#include <os/osdefs.h>

#define GRAPHICS_COMMON_VERSION 2U
#define GRAPHICS_MAX_SESSIONS 64U
#define GRAPHICS_MAX_CONTEXTS 64U
// Mesa's V3D driver makes one buffer for every texture, shader and piece of a
// command list, and keeps freed buffers in a cache, so a session needs
// thousands of buffers. The mapping table has the same number of entries.
#define GRAPHICS_MAX_BUFFERS 4096U
#define GRAPHICS_MAX_JOBS 64U
// Large enough for a 4K render target with four bytes for each pixel (about
// 32 MiB). It stays far below the 4 GiB that 32-bit GPU addresses reach and
// the 32-bit buffer size of V3D's CREATE_BO. The limit MaxSessionBytes
// decides how much a whole session can hold.
#define GRAPHICS_MAX_BUFFER_BYTES (256U * 1024U * 1024U)
#define GRAPHICS_MAX_JOB_ACCESSES 64U
#define GRAPHICS_MAX_JOB_DEPENDENCIES 16U
#define GRAPHICS_FEATURE_BUFFERS UINT64_C(1)
// The backend can bind buffers into the GPU address space at fixed addresses.
#define GRAPHICS_FEATURE_MAPPINGS UINT64_C(2)
// A client can map the storage of a buffer it holds into its own address space.
#define GRAPHICS_FEATURE_CLIENT_VIEWS UINT64_C(4)
// A client may read and write a buffer through its client view at any time,
// without CPU access calls on the view and without waiting for jobs for the
// sake of the CPU cache. The storage states it, see enum
// GraphicsClientViewAccessCalls in execution.h.
#define GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME UINT64_C(8)
// The service keeps a progress record for each session that imports a buffer,
// and another session can get a read-only token for it (open_progress). It
// comes with bit 5 when the storage table also has client view callbacks,
// which make the record's token (see graphics/progress_record.h).
#define GRAPHICS_FEATURE_PROGRESS UINT64_C(16)
// A client can import storage that another process shared through a grant
// token as a buffer of its session (import_buffer). The storage table states
// it with its Import callback, see execution.h.
#define GRAPHICS_FEATURE_IMPORT UINT64_C(32)

enum GraphicsBackendKind {
    GraphicsBackendTest = 1,
    GraphicsBackendV3d,
    GraphicsBackendAdreno
};

enum GraphicsObjectType {
    GraphicsObjectContext = 1,
    GraphicsObjectMapping = 2,
    GraphicsObjectCompletion = 3,
    GraphicsObjectBuffer = 4,
    GraphicsObjectCpuAccess = 5
};

/** CPU intent is separate from the lifetime of a persistent mapping. */
enum GraphicsCpuMode {
    GraphicsCpuRead = 1,
    GraphicsCpuWrite,
    // Only a complete overwrite may replace contents after a failed writer.
    GraphicsCpuOverwrite
};

/**
 * Access that a client asks for when it exports a client view of a buffer. The
 * token carries this access, and the kernel enforces it on every mapping and
 * CPU access session the client makes with the token.
 */
enum GraphicsClientViewAccess {
    GraphicsClientViewRead = 1,
    GraphicsClientViewReadWrite
};

/** Authenticated identity supplied by the transport, never decoded from IPC. */
struct GraphicsCaller {
    uint64_t Principal;
    uint64_t Endpoint;
};

/** Identifies one slot through reuse and through service restarts. */
struct GraphicsSessionRef {
    uint64_t DeviceGeneration;
    uint32_t Slot;
    uint64_t Generation;
};

/** Session-local reference. The stored type and generation must both match. */
struct GraphicsObjectRef {
    uint32_t Slot;
    uint64_t Generation;
    uint32_t Type;
};

/**
 * @brief Compare two typed object references field by field.
 * @param left First reference.
 * @param right Second reference.
 * @return True when slot, generation and type are all equal.
 */
static inline bool
GraphicsObjectRefEqual(
    _In_    const struct GraphicsObjectRef* left,
    _In_    const struct GraphicsObjectRef* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation &&
        left->Type == right->Type;
}

/**
 * @brief Tell whether a reference is all zero. Zero is never a valid slot or
 *        generation, so contracts use an all-zero reference to mean "none".
 * @param reference Reference to look at.
 * @return True when slot, generation and type are all zero.
 */
static inline bool
GraphicsObjectRefIsZero(
    _In_    const struct GraphicsObjectRef* reference)
{
    return reference->Slot == 0 && reference->Generation == 0 && reference->Type == 0;
}

/**
 * Per-session limits. All zero selects the context-only service.
 * MaxJobAccesses: Most accesses one job may name, at least 1.
 * MaxJobDependencies: Most completions one job may wait for. May be zero.
 * This is a native structure. The wire reports the two job limits through
 * get_job_limits, so the wire GraphicsResourceLimits keeps its layout.
 */
struct GraphicsResourceLimits {
    uint32_t MaxBuffers;
    uint32_t MaxJobs;
    uint64_t MaxBufferBytes;
    uint64_t MaxSessionBytes;
    uint32_t MaxJobAccesses;
    uint32_t MaxJobDependencies;
};

/** Immutable device identity and the actual limits configured for this instance. */
struct GraphicsDeviceInfo {
    uuid_t                   DeviceId;
    uint64_t                 DeviceGeneration;
    enum GraphicsBackendKind Backend;
    uint32_t                 MaxSessions;
    uint32_t                 MaxContextsPerSession;
    struct GraphicsResourceLimits Resources;
};

/** Closing blocks creation while existing contexts are being released. */
struct GraphicsSessionInfo {
    bool     Closing;
    uint32_t ContextCount;
};

/** A failed release leaves a context visible for diagnostics and retry. */
struct GraphicsContextInfo {
    bool     Closing;
    uint32_t Flags;
};

#endif //!__GRAPHICS_TYPES_H__
