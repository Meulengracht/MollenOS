# Kernel memory

Here live the kernel slab allocators, virtual address spaces, shared buffers,
and DMA stack. Architecture page tables stay in `kernel/arch/`.

| Location | Responsibility |
| --- | --- |
| `heap.c` | Kernel slab caches and heap allocation. |
| `memory.c` | Boot memory, physical allocator setup, and initial kernel mappings. |
| `memory_region.c` | Device memory region selection from the loader memory map. |
| `space/` | Virtual address spaces, shared process contexts, and tracked allocations. Covers mapping, unmapping, user copies, protection changes, and cross-core synchronization. |
| `shm/` | Core shared buffers, backing queries, process mappings, IPC and async ring helpers, opaque handle records, restricted views, byte-range access queues, and fixed regions. |
| `dma/` | DMA manager, device attachments, driver bindings, recovery groups, translated domains, and fault reporting. Subfolders hold `dma/space/` (direct and translated address spaces, IOVA allocator), `dma/iommu/` (unit dispatch, boot startup, fault worker), and `dma/iommu/backend/` (page-table, mapping, memory, deadline, and unit lifecycle helpers). |
| `dma_shm/` | Sibling bridge connecting `shm/` buffers to `dma/` devices. Holds device contexts, mappings, cache maintenance, streaming transfers, bounce storage, and fixed-region sessions. |

A program loader writes a new program through a second mapping of its memory.
When the program may execute that memory, the loader's mapping carries
`MAPPING_XHWSYNC`. Unmapping it, or a part of it, first calls
`ArchMmuSyncCode`, so no CPU runs what the memory held before. A program that
writes its own code asks for the same with `FlushHardwareCache`
(`MemorySpaceSyncUserCode` in `space/usercopy.c`).

## Include boundaries

Includes point downward across `shm/`, `dma/`, `dma_shm/`, and
`space/{map,mapping,allocations,unmap}.c`. Source files in those folders pull
headers only from their own directory, subfolders below them, or
`kernel/include/`. Zero `../` or `../../` paths exist there. `space/sync.c` is
the sole exception because it still includes `../../components/cpu_private.h`
across the CPU boundary.

`dma/` never includes `<shm/...>`. `shm/` never includes `<dma/...>`.
`dma_shm/` includes public headers from both trees and stays away from private
headers inside either folder.

| Public header | Role |
| --- | --- |
| `<utils/align.h>`, `<utils/range.h>` | Alignment helpers and overflow-safe byte-range checks shared across `space/`, `shm/`, `dma/`, and `dma_shm/`. |
| `<handles/global.h>`, `<handles/handle.h>` | Kernel handle creation, global lookup, checked release helpers (`DestroyHandleChecked`, `DestroyHandleUnpublishedChecked`, `DestroyHandleInContextChecked`). |
| `<memoryspace.h>` | Virtual address-space mapping, unmapping, and cache synchronization. |
| `<shm/view.h>`, `<shm/buffer.h>` | Restricted view resolution, `enum SHMCpuCachePolicy`, and opaque backing-buffer queries for `dma_shm/`. |
| `<shm/record.h>` | Opaque `SHMRecord_t` lifecycle and accessor calls for `kernel/api/` and `dma_shm/`. |
| `<dma/address.h>`, `<dma/attachment.h>`, `<dma/binding.h>`, `<dma/domain.h>` | DMA address spaces, manager attachments, binding context hooks, recovery gating, and translated domains. |
| `<dma/iommu/...>` | IOMMU unit dispatch, boot unit startup, fault polling, and backend helpers. |

`space/private.h` covers address-space contexts and tracked allocations. Read
[shm/README.md](shm/README.md) for shared buffers and access tracking,
[dma/README.md](dma/README.md) for DMA managers, recovery groups, address
spaces, and IOMMU units, and [dma_shm/README.md](dma_shm/README.md) for the
bridge layout and unified lock hierarchy.
