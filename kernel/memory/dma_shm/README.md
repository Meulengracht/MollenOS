# DMA-SHM bridge

This directory connects shared-memory buffers to DMA devices. It sits as a
sibling to `dma/` and `shm/` so neither subsystem depends on the other.

`dma/` never includes `<shm/...>`. `shm/` never includes `<dma/...>`. Files
here bridge the two through public headers under `kernel/include/dma/` and
`kernel/include/shm/`, keeping private structs out of reach on both sides. No
`../` include paths appear in this folder.

| Public header | Role |
| --- | --- |
| `<dma/address.h>` | Direct and translated device address spaces and segment walking. |
| `<dma/binding.h>` | Context attachment, operation admission, revocation, and region commit locking. |
| `<shm/buffer.h>` | Opaque backing queries, physical extent gathering, and kernel views. |
| `<shm/view.h>` | Restricted sub-range and permission view resolution. |
| `<shm/record.h>` | Handle wrapper serialization and pending operation tracking. |
| `<shm/access.h>` | Cache-line-widened byte-range access queues and quarantine. |
| `<shm/region.h>`, `<shm/region_usage.h>` | Fixed region table queries and per-region usage counters. |
| `<shm/device.h>`, `<shm/device_region.h>` | Public bridge entry points, `SHMDeviceMapRequest_t`, and region session calls. |
| `<utils/align.h>`, `<utils/range.h>` | Alignment helpers and overflow-safe byte-range checks. |

## File layout

11 source files and 3 internal headers live here.

| File | Responsibility |
| --- | --- |
| `private.h` | Internal `SHMDeviceContext`, `SHMDeviceMapping`, and operation token layouts. |
| `bounce.h` | Bounce storage structs and direct or translated bounce planning helpers. |
| `regions.h` | Fixed-region mapping state, per-region cache records, session structs, and token slots. |
| `context.c` | Device context setup, reference counting, and bounce usage accounting. |
| `device.c` | `SHMDeviceMap`, `SHMDeviceAllocate`, storage creation, and segment queries. |
| `cache.c` | Shared extent cache walk (`SHMDeviceCacheMaintainExtents`), prepare, and complete helpers. |
| `transfer.c` | Streaming sync (`SHMDeviceSyncForDevice`, `SHMDeviceSyncForCpu`) and persistent `BeginUse` / `EndUse`. |
| `layout.c` | Physical extent collection, bounce selection, and `DMAAddressMapping` setup. |
| `bounce.c` | Bounce unit planning, device-pool allocation, kernel views, release, and warning logs. |
| `cleanup.c` | Context list linking, mapping reference counting, and retry-safe resource cleanup. |
| `attachment.c` | Binding attachment, `DMABindingContextOps_t` callbacks, operation tokens, and exit cleanup. |
| `region_mapping.c` | Fixed-region validation, per-region cache work (via `SHMDeviceCacheMaintainExtents`), revocation, and stop cleanup. |
| `region_session.c` | Device region session creation, linking, close unlinking, and draining stopped sessions. |
| `region_use.c` | `Begin`, `End`, and process-exit `Cancel` for pre-allocated region transfer tokens. |

## Unified DMA and SHM lock ordering

When code touches locks across both subsystems, follow one global order. Deadlocks
happen fast if anyone flips a pair.

1. `SHMRecord.State` (`SHMRecordIdle` -> `SHMRecordUpdating` -> `SHMRecordClosed`) serializes syscalls per handle before any lock runs.
2. `manager->UpdateLock` -> `manager->Lock` -> `group->Lock`.
3. `buffer->Mutex` guards backing page commits, the `SHMBuffer.Access` range queue, and one-time region table setup.
4. `context->MappingLock` guards `context->Mappings`, mapping `HandleState` and `CleanupState`, bounce totals, and `mapping->Regions->Sessions`.
5. `group->Access.Lock` (IRQ spinlock) guards the binding operation counter and recovery group state.
6. `session->Lock` (IRQ spinlock) guards per-session token slots and phase transitions.
7. `region->Lock` (`SHMRegionUsage.Lock`, IRQ spinlock) guards per-region usage counters, exclusive state, and fault counts.

Three cross-subsystem edges matter most:

- `region_use.c` (`__ActivateToken`): cache maintenance finishes unlocked first. Then `DMABindingLockRegionCommit` acquires `group->Access.Lock`, verifies the binding, group, and IOMMU unit are live, and nests `session->Lock` to switch `token->Generation` and `token->Phase = SHMDeviceRegionActive`. `DMABindingUnlockRegionCommit` drops `group->Access.Lock` after `session->Lock` is released.
- `region_session.c` and `region_use.c`: `context->MappingLock` sits strictly above `session->Lock`, and `session->Lock` sits strictly above `region->Lock`. Never take a mutex while holding any IRQ spinlock.
- `DMABindingContextOps_t` callbacks: `Acquire` runs while `manager->Lock` and `group->Lock` are held, so it runs only a lock-free atomic increment on `context->References` and returns `OS_ECANCELLED` once the count reaches zero. `Revoke`, `CompleteStop`, and `Release` run after every DMA manager, group, and access lock is dropped.

Never hold `context->MappingLock` or any spinlock while calling `Revoke`,
`CompleteStop`, or `Release`, while tearing down `DMAAddressMapping` entries, or
while freeing bounce pages. `allocator->Lock` (`dma/space/iova.c`) and
`unit->Lock` (`dma/iommu/unit.c`) sit outside both lock trees and never nest
with anything above.
