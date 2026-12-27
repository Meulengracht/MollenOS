/**
 * Copyright 2026, Philip Meulengracht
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
 *
 * Handles DMA events from the kernel, stops hosts in the right order and
 * retries cleanup that failed.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <internal/_syscalls.h>
#include <internal/_tls.h>
#include <os/handle.h>
#include <os/notification_queue.h>
#include <os/time.h>
#include <os/usched/job.h>
#include "device-private.h"
#include "dma-private.h"

// The delays before a stop is tried again, in milliseconds. A busy answer of the
// kernel means that the last work of a driver is still ending, which normally
// takes a fraction of a second. No other failure is expected to pass that soon.
#define __STOP_RETRY_BUSY_MS    10U
#define __STOP_RETRY_FAILURE_MS 1000U
#define __STOP_RETRY_MAX_MS     30000U

static OSHandle_t g_dmaEventQueue;
static bool       g_dmaEventsRead;

static void
__DmaRecoveryFailed(
    _In_ const char* operation,
    _In_ oserr_t error)
{
    oserr_t status;

    ERROR("DMA recovery: %s failed: %u; DMA is unavailable", operation, error);
    
    g_dmDmaState.ManagerState = DmDmaManagerUnavailable;
    if (g_dmDmaState.Manager == UUID_INVALID) {
        return;
    }

    // Destroying the manager handle stops the kernel from accepting new DMA
    // requests as well as new service starts. Keep all bus leases and records,
    // because they may still be protecting running hardware.
    status = Syscall_HandleDestroy(g_dmDmaState.Manager);
    if (status != OS_EOK && status != OS_EINCOMPLETE && status != OS_ENOENT) {
        ERROR("DMA recovery: manager close failed: %u", status);
        return;
    }
    g_dmDmaState.Manager = UUID_INVALID;
}

static DmDmaAttachment_t*
__FindEventAttachment(
    _In_ uint64_t id)
{
    DmDmaAttachment_t* entry;

    for (entry = g_dmDmaState.Devices; entry != NULL; entry = entry->Next) {
        if (entry->Id.Value == id) {
            return entry;
        }
    }
    return NULL;
}

// Needs g_dmDmaLock. Tells whether the principal saved with a binding is no
// longer the driver of its device: the device is gone, or its driver was
// cleared by DmDeviceDriverLost after the driver's process ended. The saved
// principal of a driver that is still bound, or whose cleanup has not reached
// its last step, is the driver of the device, so it is kept. The registry
// lock is taken under the DMA lock, as everywhere, and nothing is taken under
// it.
static bool
__BindingDriverGone(
    _In_ const DmDmaAttachment_t* entry)
{
    DmDevice_t* device;
    bool        gone;

    usched_mtx_lock(&g_dmDevicesLock);
    device = DmDeviceFindLocked(entry->Device);
    gone = device == NULL || device->DriverPrincipal != entry->Binding.Principal;
    usched_mtx_unlock(&g_dmDevicesLock);
    return gone;
}

static void
__ReleaseIdleLeases(void)
{
    DmDmaAttachment_t* entry;

    for (entry = g_dmDmaState.Devices; entry != NULL; entry = entry->Next) {
        if (!entry->Binding.Idle ||
            (entry->Host->State != DmDmaHostReady && entry->Host->State != DmDmaHostStopped)) {
            continue;
        }
        DmDmaLeaseRelease(&entry->Binding.Lease);
        entry->Binding.Result = (OSDmaBindingResult_t) { 0 };
        entry->Binding.Idle = false;

        // The cleanup after a driver's exit gave up on this lease or was told
        // it is kept (DmDmaForgetDriver), and has unbound the device since.
        // Nothing is held any more, so the saved binding of the ended driver
        // must not refuse the next one (DmDmaCheckAssignmentLocked).
        if (entry->Binding.Principal != 0 && __BindingDriverGone(entry)) {
            entry->Binding.Principal = 0;
            entry->Binding.RequestId = 0;
        }
    }
}

oserr_t
DmDmaDrainEventsLocked(void)
{
    OSDmaAttachmentEvent_t events[DMA_MANAGER_MAX_EVENTS];
    DmDmaAttachment_t*     entry;
    uint32_t              count;
    uint32_t              i;
    unsigned int          batches;
    oserr_t               status;

    g_dmaEventsRead = false;
    if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
        return OS_ECANCELLED;
    }

    // Limit how much one call reads, in case a broken kernel keeps returning
    // the same event. The next wakeup of the recovery job, or the next caller
    // that reads events, reads another batch.
    for (batches = 0; batches < DMA_MANAGER_MAX_ATTACHMENTS / DMA_MANAGER_MAX_EVENTS; batches++) {
        status = DMAManagerReadEvents(
            g_dmDmaState.Manager,
            events,
            DMA_MANAGER_MAX_EVENTS,
            &count
        );
        if (status != OS_EOK) {
            if (status != OS_EINTERRUPTED) {
                __DmaRecoveryFailed("event read", status);
            }
            return status;
        }
        g_dmaEventsRead |= count != 0;

        // Record every event before doing any more kernel work. The records
        // already exist, so a failed allocation cannot make us lose an event
        // that has already been read.
        for (i = 0; i < count; i++) {
            entry = __FindEventAttachment(events[i].Attachment);
            if (entry == NULL || entry->Host == NULL || events[i].Reserved != 0 ||
                (events[i].Reasons & ~(DMA_ATTACHMENT_IDLE | DMA_ATTACHMENT_STOP_REQUIRED |
                                      DMA_ATTACHMENT_CLEANUP_FAILED | DMA_ATTACHMENT_DEVICE_FAULT)) != 0) {
                __DmaRecoveryFailed("invalid event", OS_EPROTOCOL);
                return OS_EPROTOCOL;
            }

            // The IOMMU refused an access from this device and the kernel
            // stopped nothing. Only log it for now. The fault address and kind
            // are in the kernel log.
            if (events[i].Reasons & DMA_ATTACHMENT_DEVICE_FAULT) {
                WARNING("DMA recovery: device %u (attachment %llu, generation %llu) had a DMA access refused by the IOMMU",
                        entry->Device, (unsigned long long)entry->Id.Value,
                        (unsigned long long)events[i].Generation);
            }

            if (events[i].Reasons & (DMA_ATTACHMENT_STOP_REQUIRED | DMA_ATTACHMENT_CLEANUP_FAILED)) {
                // The same event can arrive more than once. Do not move a host
                // back to StopPending if it is already further along, or if its
                // bus cannot stop DMA at all.
                if (entry->Host->State == DmDmaHostReady) {
                    entry->Host->State = DmDmaHostStopPending;
                }
            }

            if ((events[i].Reasons & DMA_ATTACHMENT_IDLE) && entry->Binding.Lease != NULL &&
                events[i].Generation == entry->Binding.Result.Generation) {
                entry->Binding.Idle = true;
            }
        }
        if (count < DMA_MANAGER_MAX_EVENTS) {
            break;
        }
    }

    // A stop event for another device on the same host may arrive in a later
    // batch. Read all batches before releasing any lease, so a host-wide stop
    // always wins over a single idle device.
    __ReleaseIdleLeases();
    return OS_EOK;
}

// Sets when the stop of the host is tried again. minimumDelay is
// __STOP_RETRY_BUSY_MS or __STOP_RETRY_FAILURE_MS.
static void
__RetryDmaStop(
    _InOut_ DmDmaHost_t* host,
    _In_ const OSTimestamp_t* now,
    _In_ unsigned int minimumDelay)
{
    // A retry keeps both the original ticket and any stop that already worked.
    // The delay doubles on each attempt and is capped at 30 seconds, so a
    // kernel cleanup that keeps failing is not retried in a tight loop.
    //
    // The delay never gets shorter until the stop has finished. A failure after
    // busy answers waits at least one second, and a busy answer after a failure
    // keeps doubling the longer delay.
    host->RetryDelay *= 2;
    if (host->RetryDelay < minimumDelay) {
        host->RetryDelay = minimumDelay;
    }
    if (host->RetryDelay > __STOP_RETRY_MAX_MS) {
        host->RetryDelay = __STOP_RETRY_MAX_MS;
    }
    host->RetryAt = *now;
    OSTimestampAddNsec(&host->RetryAt, &host->RetryAt, (int64_t)host->RetryDelay * NSEC_PER_MSEC);
}

static bool
__DmaStopPending(
    _In_ const DmDmaHost_t* host)
{
    return host->State == DmDmaHostStopPending ||
           host->State == DmDmaHostStopPrepared ||
           host->State == DmDmaHostHardwareStopped;
}

static void
__ProcessDmaStops(
    _In_ OSTimestamp_t* now)
{
    DmDmaHost_t*       host;
    DmDmaAttachment_t* entry;
    oserr_t           status;

    for (host = g_dmDmaState.Hosts; host != NULL; host = host->Next) {
        if (!__DmaStopPending(host) ||
            OSTimestampCompare(&host->RetryAt, now) > 0) {
            continue;
        }

        if (host->State == DmDmaHostStopPending) {
            for (entry = g_dmDmaState.Devices; entry != NULL; entry = entry->Next) {
                if (entry->Host == host && entry->Id.Value != 0) {
                    break;
                }
            }

            if (entry == NULL) {
                __DmaRecoveryFailed("stop attachment lookup", OS_ENOENT);
                return;
            }

            status = DMAAttachmentPrepareStop(
                g_dmDmaState.Manager,
                &entry->Id,
                &host->Ticket
            );
            if (status != OS_EOK) {
                WARNING("DMA recovery: host %u prepare stop failed: %u", host->Device, status);
                __RetryDmaStop(host, now, __STOP_RETRY_FAILURE_MS);
                continue;
            }

            host->State = DmDmaHostStopPrepared;
        }

        if (host->State == DmDmaHostStopPrepared) {
            status = DmDeviceStopDma(host->Device);
            if (status != OS_EOK) {
                if (status == OS_ENOTSUPPORTED) {
                    WARNING("DMA recovery: host %u cannot stop its hardware; keeping its bus guards",
                            host->Device);
                    host->State = DmDmaHostStopUnsupported;
                } else {
                    WARNING("DMA recovery: host %u physical stop failed: %u", host->Device, status);
                    __RetryDmaStop(host, now, __STOP_RETRY_FAILURE_MS);
                }
                continue;
            }

            host->State = DmDmaHostHardwareStopped;
        }

        status = DMAAttachmentCompleteStop(
            g_dmDmaState.Manager,
            &host->Ticket
        );
        if (status == OS_EBUSY) {
            // The kernel is still ending the last work of the driver. That is
            // expected right after a driver has ended, so it is only a warning
            // once the stop has stayed busy for so long that the next attempt is
            // a second or more away.
            __RetryDmaStop(host, now, __STOP_RETRY_BUSY_MS);
            if (host->RetryDelay >= __STOP_RETRY_FAILURE_MS) {
                WARNING("DMA recovery: host %u stop is still busy, next attempt in %u ms",
                        host->Device, host->RetryDelay);
            } else {
                TRACE("DMA recovery: host %u stop is busy, next attempt in %u ms",
                      host->Device, host->RetryDelay);
            }
            continue;
        }

        if (status != OS_EOK) {
            WARNING("DMA recovery: host %u complete stop failed: %u", host->Device, status);
            __RetryDmaStop(host, now, __STOP_RETRY_FAILURE_MS);
            continue;
        }

        host->State = DmDmaHostStopped;
        host->RetryDelay = 0;
    }
    __ReleaseIdleLeases();
}

static void
__DmaRecoveryJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct ioset_event event;
    OSAsyncContext_t*  asyncContext = __tls_current()->async_context;
    DmDmaHost_t*       host;
    OSTimestamp_t      now;
    OSTimestamp_t      deadline;
    OSTimestamp_t      sleepUntil;
    OSTimestamp_t*     waitUntil;
    oserr_t            status;
    int                eventCount;
    bool               eventsRead;
    struct timespec    wakeAt;

    (void)argument;
    (void)cancellationToken;

    for (;;) {
        usched_mtx_lock(&g_dmDmaLock);
        if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
            usched_mtx_unlock(&g_dmDmaLock);
            return;
        }
        
        // Read events before the first wait and after every wakeup. The queue
        // only says something may have happened. The real work is in the
        // manager's event records.
        status = DmDmaDrainEventsLocked();
        if (status != OS_EOK) {
            usched_mtx_unlock(&g_dmDmaLock);
            if (status == OS_EINTERRUPTED) {
                usched_job_yield();
                continue;
            }
            return;
        }

        status = OSGetTime(OSTimeSource_MONOTONIC, &now);
        if (status != OS_EOK) {
            __DmaRecoveryFailed("clock read", status);
            usched_mtx_unlock(&g_dmDmaLock);
            return;
        }

        __ProcessDmaStops(&now);
        if (g_dmDmaState.ManagerState != DmDmaManagerReady) {
            usched_mtx_unlock(&g_dmDmaLock);
            return;
        }

        eventsRead = g_dmaEventsRead;
        waitUntil = NULL;

        for (host = g_dmDmaState.Hosts; host != NULL; host = host->Next) {
            if (!__DmaStopPending(host)) {
                continue;
            }

            if (waitUntil == NULL || OSTimestampCompare(&host->RetryAt, &deadline) < 0) {
                deadline = host->RetryAt;
                waitUntil = &deadline;
            }
        }
        usched_mtx_unlock(&g_dmDmaLock);

        if (eventsRead) {
            // The kernel keeps handing out events it has already given us, even
            // after a successful read. Sleeping for a second stops us from
            // spinning on full or partial batches and on duplicate events.
            // While we sleep, events are still read by dma_bind, by a device
            // request that turns DMA on and by device removal. Other device
            // requests do not read them, so an idle binding may wait up to
            // this second before its lease is released.
            //
            // A stop that is due earlier ends the sleep. This cannot spin. Every
            // pending host was just tried or is not due yet, so its RetryAt is
            // later than the time read above. One RetryAt ends at most one
            // sleep, and the delay to the next one doubles.
            sleepUntil = now;
            sleepUntil.Seconds++;
            if (waitUntil != NULL && OSTimestampCompare(waitUntil, &sleepUntil) < 0) {
                sleepUntil = *waitUntil;
            }
            wakeAt.tv_sec = sleepUntil.Seconds;
            wakeAt.tv_nsec = sleepUntil.Nanoseconds;
            if (usched_job_sleep(&wakeAt) != 0) {
                usched_mtx_lock(&g_dmDmaLock);
                __DmaRecoveryFailed("event backoff", OS_EUNKNOWN);
                usched_mtx_unlock(&g_dmDmaLock);
                return;
            }
            continue;
        }

        if (asyncContext != NULL) {
            OSAsyncContextInitialize(asyncContext);
        }

        status = OSNotificationQueueWait(
            &g_dmaEventQueue,
            &event,
            1,
            0,
            waitUntil,
            &eventCount,
            asyncContext
        );
        if (status != OS_EOK && status != OS_ETIMEOUT && status != OS_EINTERRUPTED) {
            usched_mtx_lock(&g_dmDmaLock);
            __DmaRecoveryFailed("queue wait", status);
            usched_mtx_unlock(&g_dmDmaLock);
            return;
        }
    }
}

oserr_t
DmDmaRecoveryInitialize(
    _In_ uuid_t manager)
{
    OSHandle_t         handle = { .ID = manager };
    struct ioset_event event = { .events = IOSETIN };
    oserr_t            status;
    oserr_t            cleanup;
    uuid_t             job;

    status = OSNotificationQueueCreate(0, &g_dmaEventQueue);
    if (status != OS_EOK) {
        ERROR("DmDmaRecoveryInitialize: queue creation failed: %u", status);
        return status;
    }

    status = OSNotificationQueueCtrl(
        &g_dmaEventQueue,
        IOSET_ADD,
    
        &handle,
        &event
    );
    if (status != OS_EOK) {
        ERROR("DmDmaRecoveryInitialize: manager subscription failed: %u", status);
        goto failure;
    }
    
    job = usched_job_queue(__DmaRecoveryJob, NULL);
    if (job == UUID_INVALID) {
        ERROR("DmDmaRecoveryInitialize: failed to queue event worker");
        status = OS_EOOM;
        goto failure;
    }
    return OS_EOK;

failure:
    cleanup = OSHandleRelease(&g_dmaEventQueue);
    if (cleanup != OS_EOK) {
        ERROR("DmDmaRecoveryInitialize: queue rollback failed: %u", cleanup);
    }
    return status;
}
