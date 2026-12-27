# Kernel DMA

The DMA stack handles device attachments, driver bindings, recovery groups,
translated IOMMU domains, and device address spaces. Dependencies point down
across three layers: `dma/` calls into `dma/space/`, which drives `dma/iommu/`
and `dma/iommu/backend/`.

No upward includes exist. Every file reads sibling headers, downward subfolder
headers, or public headers under `kernel/include/`. Nothing here includes
`<shm/...>`. Recovery stops and frees device contexts through
`DMABindingContextOps_t` in `<dma/binding.h>`, keeping DMA free of SHM types.

## File layout

### `dma/`

| File | Responsibility |
| --- | --- |
| `manager_internal.h` | Internal manager, handle table, and attachment structs shared across `dma/`. |
| `recovery_internal.h` | Internal recovery-group, binding, operation-gate, and stop-round declarations. |
| `domain_internal.h` | Internal translated domain, hardware ID connection, doorbell, and fault declarations. |
| `manager.c` | Manager creation, publication, close teardown, and manager registry locking. |
| `attachment.c` | Attachment validation, registration, removal, and per-attachment binding lookup. |
| `binding.c` | Driver binding handles, binding creation, publication, and teardown. |
| `binding_context.c` | Context attachment (`DMABindingAttachContext`), fast-path operation gate, and group revocation. |
| `groups.c` | Recovery group merging on attachment registration and splitting on removal. |
| `recovery.c` | Group blocking, running-operation draining, context revocation, and post-stop cleanup rounds. |
| `region_operation.c` | Recovery-group gating and commit spinlock (`DMABindingLockRegionCommit`) for DMA region calls. |
| `events.c` | Per-attachment event queuing, sequence numbering, batch snapshots, and watcher wakeups. |
| `domain.c` | Translated domain validation, registration, teardown, and ready-domain lookup (`DMADomainFindReadyLocked`). |
| `domain_create.c` | Syscall-level domain prepare (split into `__ValidateAndResolveDomain` and `__CreateAndConnectDomain`), publish, cancel, and destroy. |
| `domain_faults.c` | Translated-domain failure propagation (`DMATranslatedDomainFail`) and manager fault reporting (`DMAManagerReportFault`). |
| `domain_layout.h`, `domain_layout.c` | Pure IOVA bounds and reserved-range math from PCI windows, unit ranges, and firmware memory. |
| `connection.c` | Hardware ID reservation, routing, and disconnection on a translated domain's IOMMU unit. |
| `doorbell.c` | Mapping, cleanup, and lookup of PCI interrupt doorbell device addresses by unit and hardware ID. |
| `faults.c` | IOMMU fault worker (`DMAIOMMUProcessFaults`) and boot unit startup entry (`DMAIOMMUBootUnitsStart`). |

### `dma/space/`

| File | Responsibility |
| --- | --- |
| `private.h` | Internal `DMAAddressSpace` and `DMAAddressMapping` layouts, cached `Granularity` and `PhysicalLimit`, and mode dispatch declarations. |
| `translated.h` | Downward public-to-`dma/` header for translated space creation, firmware/doorbell mapping, and connection calls. |
| `address.c` | Reference counting, argument checks, and common prepare, install, and release entry points. |
| `direct.c` | Direct (non-IOMMU) range validation and physical-to-device segment walking. |
| `translated.c` | Translated space creation and teardown, buffer, register, and fixed mapping setup, and unit dispatch calls. |
| `iova.h`, `iova.c` | Red-black tree IOVA allocator enforcing granularity, alignment, boundary, limit, and reserved ranges. |

### `dma/iommu/` and `dma/iommu/backend/`

| File | Responsibility |
| --- | --- |
| `iommu/unit_internal.h` | Private `struct DMAIOMMUUnit` definition visible only inside `dma/iommu/`. |
| `iommu/unit.c` | Unit creation, failure latch, and locked health-checked dispatch wrappers declared in `<dma/iommu/unit.h>`. |
| `iommu/start.h`, `iommu/start.c` | Shared futex state and monotonic timeout deadline for boot-time IOMMU startup (`DMAIOMMUStartWait`). |
| `iommu/boot-units.c` | Boot unit registry (`DMAIOMMUBootUnitsAdd`), startup and fault worker (`DMAIOMMUBootUnitsStartWorker`), polling, and shutdown stop. |
| `iommu/backend/unit-base.c` | Common start, poll, teardown, and failure-latch gates for hardware backends. |
| `iommu/backend/memory.c` | Pre-allocated page-table pool allocation and retry-safe teardown. |
| `iommu/backend/page-table.c` | Up-front table page reservation and format-driven leaf entry management. |
| `iommu/backend/mapping.c` | Mapping install, remove, and destroy sequencing with backend TLB invalidation hooks. |
| `iommu/backend/deadline.c` | Monotonic timer deadline checks for hardware polling loops. |

## Lock ordering

Take DMA locks in these orders.

1. `g_managerRegistryLock` -> `manager->Lock`.
2. `manager->UpdateLock` -> `manager->Lock` -> `group->Lock` -> `group->Access.Lock`.

`group->Access.Lock` is an IRQ-safe spinlock around the fast operation counter
and recovery state. Keep it brief. Never take a mutex, log, walk attachment
lists, or run context callbacks while holding it.

`allocator->Lock` (`dma/space/iova.c`) and `unit->Lock` (`dma/iommu/unit.c`)
sit outside the manager lock tree. Never nest either one with
`manager->UpdateLock`, `manager->Lock`, `group->Lock`, or `group->Access.Lock`,
and never nest `allocator->Lock` with `unit->Lock`.

See [dma_shm/README.md](../dma_shm/README.md) for the combined lock order when
DMA bindings call into `dma_shm/` contexts or region sessions, including the
`group->Access.Lock -> session->Lock` edge in `__ActivateToken`.

Context callbacks follow a strict split. `DMABindingContextOps_t.Acquire` runs
while `manager->Lock` and `group->Lock` are held, so it runs only a lock-free
atomic reference increment and returns `OS_ECANCELLED` once the count hits zero.
`Revoke`, `CompleteStop`, and `Release` run after every DMA manager, recovery
group, and access lock is dropped, using the reference returned by `Acquire`.

## Object lifecycles

### Manager prepare, publish, and close

Creation happens in two steps. `DMAManagerPrepareCreate` allocates the manager
in `DMAManagerPreparing`, installs its handle, and registers it under
`g_managerRegistryLock`. Once the handle ID copies out to userspace,
`DMAManagerPublish` switches it to `DMAManagerLive`. On copy failure,
`DMAManagerCancelCreate` marks the manager closed and drops the user handle.

Closing the manager handle skips `UpdateLock`, so a stuck userspace copy cannot
stall teardown. `__CloseManagerLocked` sets `DMAManagerClosed` under
`manager->Lock` and blocks every recovery group. Group cancellation runs
outside locks. `DMAManagerDetachClosed` drops the global registry reference once
zero attachments and zero domains remain.

### Translated domains

`DMAManagerPrepareDomain` splits setup into `__ValidateAndResolveDomain` and
`__CreateAndConnectDomain`. First it waits for boot IOMMU startup, resolves
every requester route to one unit and hardware ID, and computes IOVA bounds and
merged reserved ranges with `DMADomainLayoutBuild`. Then it calls
`DMATranslatedDomainCreate` to allocate the translated space and prepare
hardware IDs, maps interrupt doorbell pages and firmware ranges, and runs
`DMATranslatedDomainConnect` to point those hardware IDs at the domain's page
table.

New domains start busy (`CallState = DMADomainCallRunning`). Other syscalls wait
until the ID reaches userspace, where `DMAManagerPublishDomain` clears
`CallState` to `DMADomainCallIdle` or `DMAManagerCancelDomain` tears the domain
down on copy failure. `DMAManagerDestroyDomain` rejects domains with active
members or another running call, sets `DMATranslatedDomainClosing`, disconnects
hardware IDs, releases doorbell and firmware mappings, and frees the address
space outside manager locks. A second reference in `ConnectionSpace` keeps page
tables alive until hardware disconnection ends.

### Recovery group stop rounds

Each recovery group tracks DMA admission through `group->Access.State`:

```text
DMARecoveryLive -> DMARecoveryBlocked -> DMARecoveryStopCleaning -> DMARecoveryStopCleaned -> DMARecoveryLive
                                                ^       |
                                                |       v (cleanup failed)
                                        DMARecoveryStopConfirmed
```

Blocking a group bumps `Stop.Round`, closes active bindings, and rejects new DMA
work until running operations drain to zero. On the first
`DMAManagerCompleteStop` call, the group moves straight from
`DMARecoveryBlocked` to `DMARecoveryStopCleaning`. `group->Stop.Phase` (`Idle`,
`Cancelling`, `CancelAgain`, `Cleanup`) serializes cancellation and stop
cleanup under `group->Lock` while `Revoke` and `CompleteStop` run unlocked.
Failed cleanup resets `Phase` to `Idle` and puts `Access.State` into
`DMARecoveryStopConfirmed`, so the next `DMAManagerCompleteStop` with the same
ticket retries cleanup.

### Boot units and fault polling worker

`ArchIommuDiscover` registers each unit through `DMAIOMMUBootUnitsAdd` in
`DMAIOMMUBootUnitWaiting`. Once threading starts, `kernel/machine.c` calls
`DMAIOMMUBootUnitsStart()` in `kernel/memory/dma/faults.c`, which delegates to
`DMAIOMMUBootUnitsStartWorker(DMAIOMMUProcessFaults)`. That saves the poll
callback, sets the shared monotonic deadline through `DMAIOMMUStartBegin`, and
spawns the `iommu` kernel thread.

The thread starts every waiting unit and calls `DMAIOMMUStartFinish` to wake
callers waiting in `DMAIOMMUStartWait`. If no unit started, it exits. Otherwise
it sleeps `DMA_IOMMU_FAULT_POLL_PERIOD_NS` (100 ms) between rounds and calls
`DMAIOMMUProcessFaults`, polling units `0` through `DMA_IOMMU_MAX_UNITS - 1` in
batches of `DMA_IOMMU_FAULT_BATCH` (16 records). Device faults forward to
`DMAManagerReportFault` in `domain_faults.c`, while failed units trigger
recovery.
