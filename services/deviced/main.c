/**
 * Copyright 2017, Philip Meulengracht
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
 * Device Manager
 * - Implementation of the device manager in the operating system.
 *   Keeps track of devices, their loaded drivers and bus management.
 */

//#define __TRACE

#include <assert.h>
#include <core/dma.h>
#include <bus/pci/discovery.h>
#include <bus/pci/host.h>
#include <bus/legacy/fixed.h>
#include <bus/rp1/rp1.h>
#include <bus/platform/platform.h>
#include <dependency/owners.h>
#include <firmware/tree/shared-tree.h>
#include "devices.h"
#include "drivers.h"
#include <ddk/service.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/usched/job.h>
#include <time.h>
#include <time-point.h>

#include <sys_device_service_server.h>
#include <ctt_driver_service_client.h>

static const struct PciFunctionHandler* const g_pciFunctionHandlers[] = {
    &g_rp1PciHandler
};

/**
 * @brief One step of device startup. Run stores the result of the step, and
 * Name is what the log calls the step.
 */
struct __StartupStep {
    const char* Name;
    void      (*Run)(
        _Out_ struct DmStartupResult* result);
};

// The steps of device startup, in the order they run. The firmware tree
// comes first, because the PCI hosts and the platform bus are read from it.
// The fixed legacy devices of a PC are registered before PCI, as they always
// were. Every step runs on every attempt and finds out by itself what it
// still has to do. A step that fails does not stop the steps after it, so a
// PCI failure does not keep the platform devices from being published.
static const struct __StartupStep g_startupSteps[] = {
#ifdef __OSCONFIG_DEVICETREE_SUPPORT
    { "firmware initialization", FirmwareInitialize },
#endif
#ifdef __OSCONFIG_HAS_LEGACY_PCI
    { "legacy device enumeration", LegacyEnumerate },
#endif
    { "PCI recovery and republication", PciRecoverAndRepublish },
#ifdef __OSCONFIG_DEVICETREE_SUPPORT
    { "platform enumeration", PlatformEnumerate },
#endif
};

static void
__RecoverDevices(
    _Out_ struct DmStartupResult* result)
{
    const struct __StartupStep* step;
    struct DmStartupResult      next;

    __DmStartupFromStatus(OS_EOK, result);

    for (size_t i = 0; i < SIZEOF_ARRAY(g_startupSteps); i++) {
        step = &g_startupSteps[i];
        step->Run(&next);
        if (next.Outcome == DmStartupRetry) {
            WARNING("__RecoverDevices: %s needs another attempt (%u)", step->Name, next.Status);
        } else if (next.Outcome == DmStartupFailed) {
            ERROR("__RecoverDevices: %s failed (%u)", step->Name, next.Status);
        }
        __DmStartupMerge(result, &next);
    }
}

static void
__RecoverDeviceStartup(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct timespec        deadline;
    int                    status;
    unsigned int           delay = 1;
    struct DmStartupResult result;

    _CRT_UNUSED(argument);

    // One service job retries startup. Sleeping lets device requests and driver
    // discovery run between attempts, even when startup keeps failing.
    while (!usched_is_cancelled(cancellationToken)) {
        status = DmTimeFromNow((uint64_t)delay * DM_USEC_PER_SEC, &deadline);
        if (status != TIME_UTC) {
            ERROR(
                "__RecoverDeviceStartup: timespec_get could not read the UTC clock (%i)",
                status
            );
            return;
        }

        status = usched_job_sleep(&deadline);
        if (status != 0) {
            ERROR(
                "__RecoverDeviceStartup: usched_job_sleep could not schedule a %u-second delay (%i)",
                delay,
                status
            );
            return;
        }

        if (usched_is_cancelled(cancellationToken)) {
            return;
        }

        __RecoverDevices(&result);
        if (result.Outcome != DmStartupRetry) {
            if (result.Outcome == DmStartupFailed) {
                ERROR(
                    "__RecoverDeviceStartup: device startup cannot complete with the current configuration (%u)",
                    result.Status
                );
            }
            return;
        }
        WARNING(
            "__RecoverDeviceStartup: device startup incomplete; retry delay was %u seconds (%u)",
            delay,
            result.Status
        );
        if (delay < 30) {
            delay *= 2;
            if (delay > 30) {
                delay = 30;
            }
        }
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    int                    status;
    oserr_t                oserr;
    uuid_t                 jobId;
    struct DmStartupResult result;

    TRACE("ServiceInitialize()");

    // Register the device service interface.
    status = gracht_server_register_protocol(
        startupOptions->Server,
        &sys_device_server_protocol
    );
    if (status != 0) {
        ERROR(
            "ServiceInitialize: device service protocol registration failed (%i)",
            status
        );
    }

    // Register the protocol used to send requests to drivers.
    status = gracht_client_register_protocol(GetGrachtClient(), &ctt_driver_client_protocol);
    if (status != 0) {
        ERROR(
            "ServiceInitialize: driver client protocol registration failed (%i)",
            status
        );
    }

    // Initialize device tracking and driver discovery before enumerating buses.
    PciInitialize(g_pciFunctionHandlers, SIZEOF_ARRAY(g_pciFunctionHandlers));
    DmDevicesInitialize();
    DmDependencyInitialize();
    oserr = DmDmaInitialize();
    if (oserr != OS_EOK) {
        ERROR("ServiceInitialize: DMA manager startup failed: %u", oserr);
    }
    DmDriversInitialize();

    TRACE("ServiceInitialize: enumerating buses");
    __RecoverDevices(&result);
    if (result.Outcome == DmStartupRetry) {
        WARNING(
            "ServiceInitialize: device startup incomplete; scheduling retry (%u)",
            result.Status
        );
        jobId = usched_job_queue(__RecoverDeviceStartup, NULL);
        if (jobId == UUID_INVALID) {
            ERROR("ServiceInitialize: failed to queue device startup retry");
        }
    } else if (result.Outcome == DmStartupFailed) {
        ERROR(
            "ServiceInitialize: device startup cannot complete with the current configuration (%u)",
            result.Status
        );
    }
}
