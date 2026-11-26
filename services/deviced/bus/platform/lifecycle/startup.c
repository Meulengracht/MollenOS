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

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>
#include <ddk/utils.h>
#include <firmware/tree/shared-tree.h>
#include <os/usched/job.h>

// How far the platform part of startup has come. g_platformBus is NULL in
// __PlatformStartupNoBus, and also in __PlatformStartupFailed when the bus
// could not be created.
enum __PlatformStartup {
    // No platform bus exists yet. The static state starts here. The next call
    // creates the bus. A failure that a retry may fix stays here.
    __PlatformStartupNoBus = 0,
    // The bus exists. Each call publishes it again, which finishes a
    // publication that did not complete. The waiting device report is not
    // queued yet. A successful publication whose report is queued moves to
    // __PlatformStartupReportQueued.
    __PlatformStartupBusCreated,
    // As __PlatformStartupBusCreated, and the waiting device report is queued.
    // It is queued only once.
    __PlatformStartupReportQueued,
    // A failure that no retry can fix. g_platformStartupFailure holds it, and
    // every later call returns it without touching the bus. Nothing leaves it.
    __PlatformStartupFailed
};

static enum __PlatformStartup g_platformStartup = __PlatformStartupNoBus;
static struct PlatformBus*    g_platformBus;
static oserr_t                g_platformStartupFailure;

static void
__ReportWaitingDevices(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    if (g_platformBus == NULL) {
        TRACE("__ReportWaitingDevices: no platform bus");
        return;
    }
    PlatformWaitingReport(g_platformBus);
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

    if (g_platformStartup == __PlatformStartupReportQueued) {
        return;
    }

    // A failed queue is tried again after the next successful publication.
    job = usched_job_queue(__ReportWaitingDevices, NULL);
    if (job == UUID_INVALID) {
        ERROR("PlatformEnumerate: failed to queue the waiting device report");
        return;
    }
    g_platformStartup = __PlatformStartupReportQueued;
}

// Remembers a result that no retry can fix, so later calls return it.
static void
__RememberFailure(
    _In_ const struct DmStartupResult* result)
{
    if (result->Outcome == DmStartupFailed) {
        g_platformStartupFailure = result->Status;
        g_platformStartup = __PlatformStartupFailed;
    }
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

    // A failure that no retry can fix was remembered earlier.
    if (g_platformStartup == __PlatformStartupFailed) {
        __DmStartupFromStatus(g_platformStartupFailure, result);
        TRACE("PlatformEnumerate: skipping platform startup after an earlier failure (%u)",
              g_platformStartupFailure);
        return;
    }

    // The first attempt creates the bus. A failed creation ends this attempt.
    if (g_platformStartup == __PlatformStartupNoBus) {
        status = PlatformBusCreate(tree, &g_platformBus);
        if (status != OS_EOK) {
            ERROR("PlatformEnumerate: PlatformBusCreate failed (%u)", status);
            __DmStartupFromStatus(status, result);
            __RememberFailure(result);
            return;
        }
        g_platformStartup = __PlatformStartupBusCreated;
    }

    // Every attempt with a bus publishes it. The bus state and the publication
    // state tell a publication that waits for removal from a real failure.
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

    // The result follows the publication status, except that a publication
    // being removed is retried until rollback has removed its devices.
    __DmStartupFromStatus(status, result);
    if (g_platformBus->Publication.State == DmPublicationRemoving) {
        result->Outcome = DmStartupRetry;
    }
    __RememberFailure(result);
}
