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
 * The platform bus's part of deviced startup. This file holds the one platform
 * bus of the system. PlatformEnumerate creates the bus from the firmware tree
 * on its first call and publishes it. Later calls retry a publication that did
 * not finish. A failure that no retry can fix is remembered, and later calls
 * return it without touching the bus. The report of waiting devices (waiting.c)
 * is queued once, after the bus has been published.
 */

#include "private.h"
#include "waiting.h"
#include <ddk/utils.h>
#include <os/usched/job.h>

static struct PlatformBus* g_platformBus;
static oserr_t             g_platformStartupFailure;
static bool                g_platformWaitingReportQueued;

static void
__ReportWaitingDevices(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    PlatformReportWaiting();
}

/**
 * Queue the report of waiting platform devices once, after the bus has been
 * published. Publication decides which devices wait, so an earlier report sees
 * none of them. Ramdisk discovery is queued before any bus is enumerated and
 * jobs run in queue order, so the driver configurations are known by then.
 * This matters on boards with a PCIe host: its setup sleeps, which lets
 * earlier queued jobs run before the platform bus even exists.
 */
static void
__QueueWaitingReport(void)
{
    uuid_t job;

    if (g_platformWaitingReportQueued) {
        return;
    }

    job = usched_job_queue(__ReportWaitingDevices, NULL);
    if (job == UUID_INVALID) {
        ERROR("PlatformEnumerate: failed to queue the waiting device report");
        return;
    }
    g_platformWaitingReportQueued = true;
}

void
PlatformEnumerate(
    _Out_ struct DmStartupResult* result)
{
    struct FdtTree* tree = FirmwareGetTree();
    oserr_t         status;

    if (tree == NULL) {
        FirmwareGetStartupResult(result);
        TRACE("PlatformEnumerate: no firmware tree, startup outcome %u (%u)",
              result->Outcome, result->Status);
        return;
    }

    if (g_platformStartupFailure != OS_EOK) {
        __DmStartupFromStatus(g_platformStartupFailure, result);
        TRACE("PlatformEnumerate: skipping platform startup after an earlier failure (%u)",
              g_platformStartupFailure);
        return;
    }

    if (g_platformBus == NULL) {
        status = PlatformBusCreate(tree, &g_platformBus);
        __DmStartupFromStatus(status, result);
        
        if (status != OS_EOK) {
            ERROR("PlatformEnumerate: PlatformBusCreate failed (%u)", status);
            if (result->Outcome == DmStartupFailed) {
                g_platformStartupFailure = result->Status;
            }
            return;
        }
    } else {
        __DmStartupFromStatus(OS_EOK, result);
    }

    if (result->Outcome == DmStartupComplete) {
        status = PlatformBusPublish(g_platformBus);
        if (status != OS_EOK) {
            if (g_platformBus->State == PlatformBusRemoving ||
                g_platformBus->Publication.State == DmPublicationRemoving) {
                WARNING("PlatformEnumerate: platform bus %u publication is waiting for removal (%u)",
                        g_platformBus->DeviceId, status);
            } else {
                ERROR("PlatformEnumerate: PlatformBusPublish failed for platform bus %u (%u)",
                      g_platformBus->DeviceId, status);
            }
        } else {
            __QueueWaitingReport();
        }

        __DmStartupFromStatus(status, result);
        if (g_platformBus->Publication.State == DmPublicationRemoving) {
            // Retry until rollback removes the partially published devices.
            result->Outcome = DmStartupRetry;
        }
    }

    if (result->Outcome == DmStartupFailed) {
        g_platformStartupFailure = result->Status;
    }
}

void
PlatformReportWaiting(void)
{
    if (g_platformBus == NULL) {
        TRACE("PlatformReportWaiting: no platform bus");
        return;
    }
    PlatformWaitingReport(g_platformBus);
}
