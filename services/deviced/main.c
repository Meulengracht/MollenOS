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
#ifdef __OSCONFIG_RPI
#include <bus/rp1/rp1.h>
#endif
#ifdef __OSCONFIG_DEVICETREE_SUPPORT
#include <bus/platform/platform.h>
#endif
#ifdef __OSCONFIG_ACPI_SUPPORT
#include <bus/acpi/bus.h>
#endif
#include <dependency/owners.h>
#ifdef __OSCONFIG_ACPI_SUPPORT
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/tables.h>
#endif
#ifdef __OSCONFIG_DEVICETREE_SUPPORT
#include <firmware/tree/shared-tree.h>
#endif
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
#include <sys_process_service_client.h>
#include <ctt_driver_service_client.h>

#ifdef __OSCONFIG_RPI
static const struct PciFunctionHandler* const g_pciFunctionHandlers[] = {
    &g_rp1PciHandler
};
#endif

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
// Every step runs on every attempt and finds out by itself what it still has
// to do. A step that fails does not stop the steps after it, so a PCI
// failure does not keep the platform devices from being published.
// In a build with ACPI, ACPICA's table manager lists the tables before PCI
// starts. The namespace step then loads the namespace and finds the PCI
// roots, which the PCI step uses. The ACPI device bus comes after PCI and
// publishes the other namespace devices. The fixed legacy devices of a PC
// come after the bus, as fixed.c registers the PS/2 controller only when the
// namespace lists none (D27 of docs/acpi-device-bus-design.md).
static const struct __StartupStep g_startupSteps[] = {
#ifdef __OSCONFIG_DEVICETREE_SUPPORT
    { "firmware initialization", FirmwareInitialize },
#endif
#ifdef __OSCONFIG_ACPI_SUPPORT
    { "ACPI tables", AcpiTablesStart },
    { "ACPI namespace", AcpiNamespaceStart },
#endif
    { "PCI recovery and republication", PciRecoverAndRepublish },
#ifdef __OSCONFIG_ACPI_SUPPORT
    { "ACPI device bus", AcpiBusEnumerate },
#endif
#ifdef __OSCONFIG_HAS_LEGACY_PCI
    { "legacy device enumeration", LegacyEnumerate },
#endif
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

// Stack of the job that runs device startup. A job stack has no guard page,
// so a call chain that needs more than the stack overwrites the memory below
// it without any error. The default job stack is 16 KiB. Startup has the
// deepest call chains in deviced, because the DMA description of a device is
// several KiB and each of the nested calls that describe a device behind a
// PCI host keeps its own copy. The children of RP1 on the Raspberry Pi 5 need
// about 19 KiB.
#define __STARTUP_STACK_BYTES (64U * 1024U)

// The job that runs device startup. The first attempt runs at once. When a
// step needs another attempt, the job sleeps and tries again, with a delay
// that doubles up to 30 seconds. Sleeping lets device requests and driver
// discovery run between attempts, even when startup keeps failing.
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

    while (!usched_is_cancelled(cancellationToken)) {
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
            "__RecoverDeviceStartup: device startup incomplete; next attempt in %u seconds (%u)",
            delay,
            result.Status
        );

        status = DmTimeFromNow((uint64_t)delay * DM_USEC_PER_SEC, &deadline);
        if (status != TIME_MONOTONIC) {
            ERROR(
                "__RecoverDeviceStartup: timespec_get could not read the monotonic clock (%i)",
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
    int                          status;
    oserr_t                      oserr;
    uuid_t                       jobId;
    struct usched_job_parameters parameters;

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

    // Register the events of the protocol used to send requests to drivers.
    status = ctt_driver_client_register(GetGrachtClient(), &g_dmDriverEvents);
    if (status != 0) {
        ERROR(
            "ServiceInitialize: driver client protocol registration failed (%i)",
            status
        );
    }

    // Register the exit event of the driver processes. processd sends it to
    // the client that spawned them, which is this one. It is registered before
    // the first driver is spawned.
    status = sys_process_client_register(GetGrachtClient(), &g_dmProcessEvents);
    if (status != 0) {
        ERROR(
            "ServiceInitialize: process client protocol registration failed (%i)",
            status
        );
    }

    // Initialize device tracking and driver discovery before enumerating buses.
#ifdef __OSCONFIG_RPI
    PciInitialize(g_pciFunctionHandlers, SIZEOF_ARRAY(g_pciFunctionHandlers));
#else
    PciInitialize(NULL, 0);
#endif
    DmDevicesInitialize();
    DmDependencyInitialize();
    oserr = DmDmaInitialize();
    if (oserr != OS_EOK) {
        ERROR("ServiceInitialize: DMA manager startup failed: %u", oserr);
    }
    DmDriversInitialize();

    // Enumerate the buses in a job of its own. The job that runs
    // ServiceInitialize has the default stack, which is too small for the
    // startup steps (see __STARTUP_STACK_BYTES).
    TRACE("ServiceInitialize: queueing device startup");
    usched_job_parameters_init(&parameters);
    parameters.stack_size = __STARTUP_STACK_BYTES;
    jobId = usched_job_queue3(__RecoverDeviceStartup, NULL, &parameters);
    if (jobId == UUID_INVALID) {
        ERROR(
            "ServiceInitialize: failed to queue device startup with a %u KiB stack, no bus is enumerated",
            __STARTUP_STACK_BYTES / 1024U
        );
    }
}
