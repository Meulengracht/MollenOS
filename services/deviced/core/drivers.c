/**
 * Copyright 2021, Philip Meulengracht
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
 * The drivers deviced knows. Each driver manifest found in the ramdisk becomes
 * one entry here (DmDriverAdd). DmDriverFind picks the best matching driver for
 * a device, starts its process if it is not running yet, and hands the device
 * over once the driver has reported ready (DmHandleNotify). The match rules are
 * in match.c, the manifest parser is in configparser.c, and the ramdisk scan is
 * in initrd.c.
 */

//#define __TRACE

#include <devices.h>
#include <core/configparser.h>
#include <core/initrd.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/process.h>
#include <os/usched/mutex.h>
#include <os/usched/job.h>
#include <stdio.h>

#include <ctt_driver_service_client.h>

#include "device-private.h"
#include "drivers-private.h"

// FAILED marks a driver whose process could not be started. EXITED marks a
// driver whose process has ended (the child_exited event of processd). Neither
// is started again, and no device is queued for either.
enum DmDriverState {
    DmDriverState_NOTLOADED,
    DmDriverState_LOADING,
    DmDriverState_AVAILABLE,
    DmDriverState_FAILED,
    DmDriverState_EXITED
};

/**
 * @brief One driver known to discovery.
 * StartedHeader links the driver into g_startedDrivers once its process has
 * reported its endpoint (DmDriverState_AVAILABLE). From then on Handle and
 * Configuration never change and the entry is never freed, so
 * DmDriverControllerManifest can read them under g_startedDriversLock alone.
 * The entry stays in g_startedDrivers after the process has ended. State only
 * changes to DmDriverState_EXITED then, under g_driversLock and
 * g_startedDriversLock both, so the lookups by handle can read it under
 * g_startedDriversLock alone.
 */
struct __DmDriver {
    element_t                   ListHeader;
    element_t                   StartedHeader;
    uuid_t                      Id;
    uuid_t                      Handle;
    uuid_t                      Process;
    uint64_t                    Principal;
    enum DmDriverState          State;
    mstring_t*                  Path;
    struct DriverConfiguration* Configuration;
    list_t                      Devices; // list<struct __PendingDriverDevice>
    struct usched_mtx           DevicesLock;
};

struct __PendingDriverDevice {
    element_t ListHeader;
    uuid_t    Id;
};

static struct usched_mtx g_driversLock;
static list_t            g_drivers  = LIST_INIT;
static uuid_t            g_driverId = 1;

// Drivers that reported their endpoint, for lookups by handle. The lock is
// never held while another lock is taken, so it may be taken under the DMA
// lock and a bus lock, where g_driversLock must not be taken. A driver whose
// process has ended stays listed, and the lookups leave it out.
static struct usched_mtx g_startedDriversLock;
static list_t            g_startedDrivers = LIST_INIT;

// The system shutdown, protected by g_driversLock. Once it has started, no
// driver process is started any more. g_refusedStarts counts the drivers that
// were not started because of it, so only the first is logged as a warning.
static enum DmShutdownState g_shutdownState = DmShutdownNone;
static unsigned int         g_refusedStarts;

// Job entry for DmRamdiskDiscover. A job function takes two pointers, so the
// discovery function is not queued directly.
static void
__RamdiskDiscoverJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    DmRamdiskDiscover();
}

// Job entry for DmDeviceRefreshDrivers, for the same reason.
static void
__RefreshDriversJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    DmDeviceRefreshDrivers();
}

void
DmDriversInitialize(void)
{
    uuid_t jobId;
    TRACE("DmDriversInitialize()");

    // Initialize the driver list locks before scheduling discovery.
    usched_mtx_init(&g_driversLock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_startedDriversLock, USCHED_MUTEX_PLAIN);

    // The ramdisk is the initial source of drivers. Schedule discovery and device
    // refresh in usched context.
    //
    // The refresh always runs after discovery has finished. deviced runs its
    // jobs on one execution unit, the ready queue is first in, first out, and
    // discovery never gives up the processor while it runs: it maps the
    // ramdisk with a direct system call and takes only g_driversLock, which
    // nothing holds across a wait before drivers exist.
    jobId = usched_job_queue(__RamdiskDiscoverJob, NULL);
    if (jobId == UUID_INVALID) {
        ERROR("DmDriversInitialize: failed to queue ramdisk discovery");
    }
    jobId = usched_job_queue(__RefreshDriversJob, NULL);
    if (jobId == UUID_INVALID) {
        ERROR("DmDriversInitialize: failed to queue driver refresh");
    }
}

oserr_t
DmDriverAdd(
    _In_ mstring_t*                   driverPath,
    _In_ struct DriverConfiguration* driverConfig)
{
    struct __DmDriver* driver;
    mstring_t*         path;
    TRACE("DmDriverAdd(path=%ms, class=%u, subclass=%u)",
          driverPath, driverConfig->Class, driverConfig->Subclass);

    // Both allocations happen before driverConfig is stored, so a failure
    // leaves driverConfig with the caller.
    path = mstr_clone(driverPath);
    if (!path) {
        ERROR("DmDriverAdd: failed to copy path %ms", driverPath);
        return OS_EOOM;
    }

    driver = malloc(sizeof(struct __DmDriver));
    if (!driver) {
        ERROR("DmDriverAdd: failed to allocate driver %ms", driverPath);
        mstr_delete(path);
        return OS_EOOM;
    }
    memset(driver, 0, sizeof(struct __DmDriver));

    ELEMENT_INIT(&driver->ListHeader, 0, driver);
    ELEMENT_INIT(&driver->StartedHeader, 0, driver);
    driver->Id            = g_driverId++;
    driver->Handle        = UUID_INVALID;
    driver->Process       = UUID_INVALID;
    driver->Principal     = 0;
    driver->State         = DmDriverState_NOTLOADED;
    driver->Path          = path;
    driver->Configuration = driverConfig;
    list_construct(&driver->Devices);
    usched_mtx_init(&driver->DevicesLock, USCHED_MUTEX_PLAIN);

    usched_mtx_lock(&g_driversLock);
    list_append(&g_drivers, &driver->ListHeader);
    TRACE("DmDriverAdd: added driver %u at %ms", driver->Id, driver->Path);
    usched_mtx_unlock(&g_driversLock);
    return OS_EOK;
}

static oserr_t
__SpawnDriver(
    _In_ struct __DmDriver* driver)
{
    OSProcessIdentity_t identity;
    OSProcessOptions_t* options;
    oserr_t             osStatus;
    char                args[32];
    char*               driverPath;
    TRACE("__SpawnDriver(%ms)", driver->Path);

    driverPath = mstr_u8(driver->Path);
    if (driverPath == NULL) {
        ERROR("__SpawnDriver: failed to encode path for driver %u", driver->Id);
        return OS_EOOM;
    }

    sprintf(&args[0], "--id %u", driver->Id);

    options = OSProcessOptionsNew();
    if (options == NULL) {
        ERROR("__SpawnDriver: failed to allocate options for driver %u", driver->Id);
        free(driverPath);
        return OS_EOOM;
    }

    OSProcessOptionsSetArguments(options, args);
    OSProcessOptionsSetCapabilities(options, driver->Configuration->Capabilities);

    // processd tells deviced when the process is gone (DmHandleDriverExit).
    OSProcessOptionsSetExitEvent(options, true);

    TRACE("__SpawnDriver: requested capabilities=0x%x", driver->Configuration->Capabilities);
    
    // The caller holds g_driversLock across the RPC and identity publication.
    // A lost reply can leave a running child. Record the attempt before sending
    // so discovery cannot spawn a second child or accept an unknown principal.
    driver->State = DmDriverState_LOADING;
    osStatus = OSProcessSpawn(driverPath, options, &identity);
    if (osStatus != OS_EOK) {
        ERROR("__SpawnDriver: driver %u (%s) process creation failed (%i), capabilities=0x%x",
              driver->Id, driverPath, osStatus, driver->Configuration->Capabilities);
        WARNING("__SpawnDriver: driver %u remains unavailable; spawn attempt requires cleanup", driver->Id);

        // The child may still be running, so the driver is not started again.
        // Its identity stays unknown, so DmHandleNotify refuses its readiness.
        driver->State = DmDriverState_FAILED;
        OSProcessOptionsDelete(options);
        free(driverPath);
        return osStatus;
    }
    OSProcessOptionsDelete(options);
    free(driverPath);

    // Wait for DmHandleNotify before registering devices with this process.
    driver->Process = identity.Process;
    driver->Principal = identity.Principal;
    TRACE("__SpawnDriver: driver %u is loading with process %u", driver->Id, driver->Process);

    return OS_EOK;
}

static oserr_t
__RegisterDeviceForDriver(
    _In_ struct __DmDriver* driver,
    _In_ uuid_t             deviceId)
{
    struct __PendingDriverDevice* device;
    TRACE("__RegisterDeviceForDriver(driver=%u, device=%u)", driver->Id, deviceId);

    device = malloc(sizeof(struct __PendingDriverDevice));
    if (!device) {
        ERROR("__RegisterDeviceForDriver: failed to allocate binding for device %u, driver %u",
              deviceId, driver->Id);
        return OS_EOOM;
    }

    ELEMENT_INIT(&device->ListHeader, 0, device);
    device->Id = deviceId;

    usched_mtx_lock(&driver->DevicesLock);
    foreach (i, &driver->Devices) {
        if (((struct __PendingDriverDevice*)i->value)->Id == deviceId) {
            TRACE("__RegisterDeviceForDriver: device %u is already queued for driver %u", deviceId, driver->Id);
            usched_mtx_unlock(&driver->DevicesLock);
            free(device);
            return OS_EEXISTS;
        }
    }
    list_append(&driver->Devices, &device->ListHeader);
    usched_mtx_unlock(&driver->DevicesLock);
    return OS_EOK;
}

static void
__ForgetDriverDevice(
    _In_ struct __DmDriver* driver,
    _In_ uuid_t             deviceId)
{
    struct __PendingDriverDevice* device;

    usched_mtx_lock(&driver->DevicesLock);
    foreach (i, &driver->Devices) {
        device = i->value;
        if (device->Id == deviceId) {
            list_remove(&driver->Devices, &device->ListHeader);
            free(device);
            break;
        }
    }
    usched_mtx_unlock(&driver->DevicesLock);
}

void
DmDriverForgetDevice(
    _In_ uuid_t deviceId)
{
    TRACE("DmDriverForgetDevice(device=%u)", deviceId);
    usched_mtx_lock(&g_driversLock);
    foreach (i, &g_drivers) {
        __ForgetDriverDevice(i->value, deviceId);
    }
    usched_mtx_unlock(&g_driversLock);
}

oserr_t
DmDriverBeginRemoval(
    _In_  uuid_t                  deviceId,
    _In_  uint64_t                principal,
    _Out_ struct DmDeviceRemoval* removalOut)
{
    oserr_t status;

    usched_mtx_lock(&g_driversLock);

    // A stopped driver reads no more messages, so the removal would only run
    // into its time limit.
    if (g_shutdownState != DmShutdownNone) {
        usched_mtx_unlock(&g_driversLock);
        NOTICE("DmDriverBeginRemoval: device %u is not removed, the system is shutting down", deviceId);
        return OS_EBUSY;
    }

    status = DmDeviceBeginRemoval(deviceId, principal, removalOut);
    usched_mtx_unlock(&g_driversLock);
    return status;
}

oserr_t
DmDriverFind(
    _In_ uuid_t                       deviceId,
    _In_ struct DriverIdentification* identification)
{
    struct __DmDriver* selected = NULL;
    struct __DmDriver* driver;
    unsigned int       best = 0;
    unsigned int       score;
    oserr_t            status;
    TRACE("DmDriverFind(device=%u)", deviceId);

    usched_mtx_lock(&g_driversLock);

    // Pair this check with ForgetDevice's discovery lock. Removal cannot leave
    // a queued binding behind even if it races a driver search.
    if (!DmDeviceIsBindable(deviceId)) {
        TRACE("DmDriverFind: device %u is not bindable", deviceId);
        usched_mtx_unlock(&g_driversLock);
        return OS_ENOENT;
    }

    foreach (i, &g_drivers) {
        driver = i->value;
        score = DmDriverMatchScore(driver->Configuration, identification);
        if (score && (!best || score < best)) {
            selected = driver;
            best = score;
        }
    }
    if (selected == NULL) {
        TRACE("DmDriverFind: no matching driver for device %u", deviceId);
        usched_mtx_unlock(&g_driversLock);
        return OS_ENOENT;
    }

    TRACE("DmDriverFind: selected driver %u for device %u with score %u",
          selected->Id, deviceId, best);

    // An ACPI device is matched by its _HID or a _CID, so the log says which
    // driver took it. The first name of the list is the _HID.
    if (identification->Kind == DriverIdentityAcpi) {
        DEBUG("DmDriverFind: ACPI device %u (%s) goes to %ms, matched by ID %u of its list",
              deviceId, identification->FirmwareIds, selected->Path, best);
    }

    // A driver that could not be started, or whose process has ended, will
    // never take the device. Queueing it would leave the device waiting for
    // good. An ended driver is not started again.
    if (selected->State == DmDriverState_FAILED) {
        WARNING("DmDriverFind: driver %u for device %u could not be started earlier",
                selected->Id, deviceId);
        usched_mtx_unlock(&g_driversLock);
        return OS_ENOENT;
    }
    if (selected->State == DmDriverState_EXITED) {
        WARNING("DmDriverFind: driver %u for device %u has ended and is not started again",
                selected->Id, deviceId);
        usched_mtx_unlock(&g_driversLock);
        return OS_ENOENT;
    }

    status = __RegisterDeviceForDriver(selected, deviceId);
    if (status != OS_EOK && status != OS_EEXISTS) {
        WARNING("DmDriverFind: queueing device %u for driver %u failed: %u",
                deviceId, selected->Id, status);
        usched_mtx_unlock(&g_driversLock);
        return status;
    }

    if (selected->State == DmDriverState_NOTLOADED) {
        // The drivers are being stopped for a system shutdown. A driver
        // started now would never be asked to stop.
        if (g_shutdownState != DmShutdownNone) {
            g_refusedStarts++;
            if (g_refusedStarts == 1) {
                WARNING("DmDriverFind: driver %u for device %u is not started, the system is shutting down",
                        selected->Id, deviceId);
            } else {
                TRACE("DmDriverFind: driver %u for device %u is not started (refusal %u)",
                      selected->Id, deviceId, g_refusedStarts);
            }
            status = OS_EBUSY;
            goto error;
        }

        status = __SpawnDriver(selected);
        if (status != OS_EOK) {
            WARNING("DmDriverFind: starting driver %u for device %u failed: %u",
                    selected->Id, deviceId, status);
            goto error;
        }
    } else if (selected->State == DmDriverState_AVAILABLE) {
        status = DmDevicesRegister(selected->Principal, selected->Handle, deviceId);
        if (status != OS_EOK && status != OS_EEXISTS) {
            WARNING("DmDriverFind: registering device %u with driver %u failed: %u",
                    deviceId, selected->Id, status);
            goto error;
        }
    }

    usched_mtx_unlock(&g_driversLock);
    return OS_EOK;

error:
    __ForgetDriverDevice(selected, deviceId);
    usched_mtx_unlock(&g_driversLock);
    return status;
}

oserr_t
DmDriverControllerManifest(
    _In_  uuid_t                           driverHandle,
    _Out_ struct DriverControllerManifest* manifest)
{
    oserr_t status = OS_ENOENT;

    if (manifest == NULL) {
        return OS_EINVALPARAMS;
    }

    if (driverHandle == UUID_INVALID) {
        return OS_ENOENT;
    }

    // Only this lock is held while the list is read. Handle and the
    // configuration of a listed driver never change. A driver that has ended
    // serves no controller any more.
    usched_mtx_lock(&g_startedDriversLock);
    foreach (i, &g_startedDrivers) {
        struct __DmDriver* driver = i->value;

        if (driver->Handle == driverHandle && driver->State != DmDriverState_EXITED) {
            *manifest = driver->Configuration->Controller;
            status = OS_EOK;
            break;
        }
    }
    usched_mtx_unlock(&g_startedDriversLock);
    return status;
}

oserr_t
DmDriverRegisterWindows(
    _In_  uuid_t                        driverHandle,
    _Out_ struct DriverRegisterWindows* windows)
{
    oserr_t status = OS_ENOENT;

    if (windows == NULL) {
        return OS_EINVALPARAMS;
    }

    if (driverHandle == UUID_INVALID) {
        return OS_ENOENT;
    }

    // As DmDriverControllerManifest: only this lock is held while the list
    // is read, the configuration of a listed driver never changes, and a
    // driver that has ended is left out.
    usched_mtx_lock(&g_startedDriversLock);
    foreach (i, &g_startedDrivers) {
        struct __DmDriver* driver = i->value;

        if (driverHandle == driver->Handle && driver->State != DmDriverState_EXITED) {
            *windows = driver->Configuration->RegisterWindows;
            status = OS_EOK;
            break;
        }
    }
    usched_mtx_unlock(&g_startedDriversLock);
    return status;
}

int
DmDriverHasEnded(
    _In_ uuid_t driverHandle)
{
    int ended = 0;

    // The state only changes to ended under this lock.
    usched_mtx_lock(&g_startedDriversLock);
    foreach (i, &g_startedDrivers) {
        struct __DmDriver* driver = i->value;

        if (driver->Handle == driverHandle) {
            ended = driver->State == DmDriverState_EXITED;
            break;
        }
    }
    usched_mtx_unlock(&g_startedDriversLock);
    return ended;
}

int
DmDriverAnyMatches(
    _In_ const struct DriverIdentification* identification)
{
    int found = 0;

    usched_mtx_lock(&g_driversLock);
    foreach (i, &g_drivers) {
        struct __DmDriver* driver = i->value;

        if (DmDriverMatchScore(driver->Configuration, identification) != 0) {
            found = 1;
            break;
        }
    }
    usched_mtx_unlock(&g_driversLock);
    return found;
}

// Requires g_driversLock. The entry remains valid while that lock is held.
static struct __DmDriver*
__GetDriver(
    _In_ uuid_t id)
{
    struct __DmDriver* result = NULL;
    struct __DmDriver* driver;

    foreach (i, &g_drivers) {
        driver = i->value;
        if (driver->Id == id) {
            result = driver;
            break;
        }
    }
    return result;
}

static void
__SubscribeToDriver(
    _In_ struct __DmDriver* driver)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driver->Handle);
    int                      status;
    TRACE("__SubscribeToDriver(driver=%u, handle=%u)", driver->Id, driver->Handle);

    status = ctt_driver_subscribe(GetGrachtClient(), &msg.base);
    if (status != 0) {
        WARNING("__SubscribeToDriver: subscribing to driver %u failed: %i", driver->Id, status);
    }
}

static void
__NotifyDevices(
    _In_ struct __DmDriver* driver)
{
    struct __PendingDriverDevice* device;
    oserr_t                       oserr;
    TRACE("__NotifyDevices(driver=%u, handle=%u)", driver->Id, driver->Handle);

    usched_mtx_lock(&driver->DevicesLock);
    foreach (i, &driver->Devices) {
        device = i->value;
        oserr = DmDevicesRegister(driver->Principal, driver->Handle, device->Id);
        if (oserr != OS_EOK) {
            WARNING("__NotifyDevices: notifying driver %u of device %u failed: %u",
                    driver->Id, device->Id, oserr);
        }
    }
    usched_mtx_unlock(&driver->DevicesLock);
}

void
DmHandleNotify(
    _In_ uint64_t principal,
    _In_ uuid_t   driverId,
    _In_ uuid_t   driverHandle)
{
    struct __DmDriver* driver;
    TRACE("DmHandleNotify(driver=%u, handle=%u)", driverId, driverHandle);

    // Lookup and authentication share the spawn lock. A ready message that
    // arrives during spawn waits until the identity is published or fails.
    usched_mtx_lock(&g_driversLock);
    driver = __GetDriver(driverId);
    if (!driver) {
        WARNING("DmHandleNotify: driver %u with handle %u was not found", driverId, driverHandle);
        goto exit;
    }

    if (driver->Process == UUID_INVALID || driver->Principal == 0) {
        WARNING("DmHandleNotify: driver %u has no confirmed spawn identity", driverId);
        goto exit;
    }

    if (principal != driver->Principal || driverHandle == UUID_INVALID) {
        WARNING("DmHandleNotify: driver %u sent an invalid identity or endpoint", driverId);
        goto exit;
    }

    if (driver->State == DmDriverState_AVAILABLE) {
        // A duplicate must not subscribe or register the devices again.
        if (driver->Handle != driverHandle) {
            WARNING("DmHandleNotify: driver %u sent a conflicting endpoint", driverId);
        }
        goto exit;
    }

    if (driver->State != DmDriverState_LOADING) {
        WARNING("DmHandleNotify: driver %u is not waiting for readiness", driverId);
        goto exit;
    }

    // Only the verified process may supply the endpoint used for service calls.
    driver->Handle = driverHandle;
    driver->State = DmDriverState_AVAILABLE;
    TRACE("DmHandleNotify: driver %u is available", driverId);

    // Devices are assigned to the driver by this handle from now on, so
    // lookups by handle can find its manifest. Handle is set first.
    usched_mtx_lock(&g_startedDriversLock);
    list_append(&g_startedDrivers, &driver->StartedHeader);
    usched_mtx_unlock(&g_startedDriversLock);
    __SubscribeToDriver(driver);

    // Register devices that were queued while the driver was starting.
    __NotifyDevices(driver);

exit:
    usched_mtx_unlock(&g_driversLock);
}

enum DmShutdownState
DmDriversShutdownBegin(void)
{
    enum DmShutdownState found;

    // DmDriverFind reads the state under the same lock, so no driver is
    // started once this returns.
    usched_mtx_lock(&g_driversLock);
    found = g_shutdownState;
    if (found == DmShutdownNone) {
        g_shutdownState = DmShutdownRunning;
    }
    usched_mtx_unlock(&g_driversLock);
    return found;
}

void
DmDriversShutdownDone(void)
{
    usched_mtx_lock(&g_driversLock);
    g_shutdownState = DmShutdownDone;
    usched_mtx_unlock(&g_driversLock);
}

oserr_t
DmDriversListStarted(
    _Out_ struct DmStartedDriver** driversOut,
    _Out_ uint32_t*                countOut)
{
    struct DmStartedDriver* drivers;
    struct __DmDriver*      driver;
    uint32_t                count;
    uint32_t                index = 0;

    *driversOut = NULL;
    *countOut = 0;

    // Handle and Path of a listed driver never change, and the entry is never
    // freed, so copying them under this lock alone is enough. A driver whose
    // process has ended is left out: it is not asked to stop.
    usched_mtx_lock(&g_startedDriversLock);
    count = 0;
    foreach (i, &g_startedDrivers) {
        if (((struct __DmDriver*)i->value)->State != DmDriverState_EXITED) {
            count++;
        }
    }
    if (count == 0) {
        usched_mtx_unlock(&g_startedDriversLock);
        return OS_EOK;
    }

    drivers = calloc(count, sizeof(struct DmStartedDriver));
    if (drivers == NULL) {
        usched_mtx_unlock(&g_startedDriversLock);
        ERROR("DmDriversListStarted: failed to allocate the list of %u drivers", count);
        return OS_EOOM;
    }

    foreach (i, &g_startedDrivers) {
        driver = i->value;
        if (driver->State == DmDriverState_EXITED) {
            continue;
        }
        drivers[index].Id     = driver->Id;
        drivers[index].Handle = driver->Handle;
        drivers[index].Path   = driver->Path;
        index++;
    }
    usched_mtx_unlock(&g_startedDriversLock);

    *driversOut = drivers;
    *countOut = count;
    return OS_EOK;
}

/**
 * @brief The child_exited event of one driver process, carried from the client
 * pump to the job that handles it.
 */
struct __DriverExit {
    uuid_t   Process;
    uint64_t Principal;
    int      ExitCode;
    bool     Crashed;
};

// Requires g_driversLock. Returns the driver whose spawn answered with this
// process handle, or NULL.
static struct __DmDriver*
__GetDriverByProcess(
    _In_ uuid_t process)
{
    struct __DmDriver* driver;

    foreach (i, &g_drivers) {
        driver = i->value;
        if (driver->Process == process) {
            return driver;
        }
    }
    return NULL;
}

// Requires g_driversLock. Takes the devices queued for or bound to the driver
// off its list, and returns their IDs in an array the caller frees. The list
// holds every device the driver was given (__NotifyDevices keeps them), so it
// is the list of its devices. Returns OS_EOOM when the copy could not be
// allocated, and the list is then left as it is.
static oserr_t
__TakeDriverDevices(
    _In_  struct __DmDriver* driver,
    _Out_ uuid_t**           devicesOut,
    _Out_ uint32_t*          countOut)
{
    struct __PendingDriverDevice* device;
    uuid_t*                       devices;
    uint32_t                      count;
    uint32_t                      index = 0;

    *devicesOut = NULL;
    *countOut = 0;

    usched_mtx_lock(&driver->DevicesLock);
    count = (uint32_t)list_count(&driver->Devices);
    if (count == 0) {
        usched_mtx_unlock(&driver->DevicesLock);
        return OS_EOK;
    }

    devices = malloc(count * sizeof(uuid_t));
    if (devices == NULL) {
        usched_mtx_unlock(&driver->DevicesLock);
        return OS_EOOM;
    }

    while (driver->Devices.head != NULL) {
        device = driver->Devices.head->value;
        list_remove(&driver->Devices, &device->ListHeader);
        devices[index++] = device->Id;
        free(device);
    }
    usched_mtx_unlock(&driver->DevicesLock);

    *devicesOut = devices;
    *countOut = count;
    return OS_EOK;
}

// The job of one driver exit. It runs on its own, so the client pump that
// received the event never waits for it. An event that arrives before the
// answer to the spawn request waits here for g_driversLock, which DmDriverFind
// holds across the spawn until the process and principal are stored.
static void
__DriverExitJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct __DriverExit* driverExit = argument;
    struct __DmDriver*   driver;
    enum DmShutdownState shutdown;
    uuid_t*              devices = NULL;
    uint32_t             count = 0;
    uuid_t               driverId;
    mstring_t*           path;
    oserr_t              status;
    _CRT_UNUSED(cancellationToken);

    usched_mtx_lock(&g_driversLock);
    driver = __GetDriverByProcess(driverExit->Process);
    if (driver == NULL) {
        usched_mtx_unlock(&g_driversLock);
        WARNING("__DriverExitJob: process %u ended, but deviced started no driver with it", driverExit->Process);
        free(driverExit);
        return;
    }

    if (driver->Principal != driverExit->Principal) {
        usched_mtx_unlock(&g_driversLock);
        WARNING("__DriverExitJob: process %u of driver %u ended with another principal than its spawn gave",
                driverExit->Process, driver->Id);
        free(driverExit);
        return;
    }

    // A second event for the same process changes nothing.
    if (driver->State == DmDriverState_EXITED) {
        usched_mtx_unlock(&g_driversLock);
        TRACE("__DriverExitJob: driver %u has ended before", driver->Id);
        free(driverExit);
        return;
    }

    // The state is read by the lookups by handle under the lock of the
    // started drivers alone, so it changes under both locks.
    usched_mtx_lock(&g_startedDriversLock);
    driver->State = DmDriverState_EXITED;
    usched_mtx_unlock(&g_startedDriversLock);

    status = __TakeDriverDevices(driver, &devices, &count);
    if (status != OS_EOK) {
        ERROR("__DriverExitJob: the devices of driver %u could not be copied, they keep the driver: %u",
              driver->Id, status);
    }
    driverId = driver->Id;
    path = driver->Path;
    shutdown = g_shutdownState;
    usched_mtx_unlock(&g_driversLock);

    if (driverExit->ExitCode == 0 && !driverExit->Crashed) {
        NOTICE("__DriverExitJob: driver %u (%ms) process %u ended with exit code 0, %u devices",
               driverId, path, driverExit->Process, count);
    } else {
        ERROR("__DriverExitJob: driver %u (%ms) process %u ended with exit code %i%s, %u devices",
              driverId, path, driverExit->Process, driverExit->ExitCode,
              driverExit->Crashed ? " after a crash" : "", count);
    }

    // The drivers are stopped for a system shutdown, and stay idle after it.
    // The machine turns off next, so the devices are left as they are.
    if (shutdown != DmShutdownNone) {
        NOTICE("__DriverExitJob: driver %u ended during the system shutdown, its devices are left as they are",
               driverId);
        free(devices);
        free(driverExit);
        return;
    }

    for (uint32_t i = 0; i < count; i++) {
        // DmDeviceDriverLost logs a request that never returned itself, with
        // the number of requests, and a device whose removal has started.
        status = DmDeviceDriverLost(devices[i], driverExit->Principal);
        if (status != OS_EOK && status != OS_ENOENT && status != OS_ETIMEOUT && status != OS_EBUSY) {
            WARNING("__DriverExitJob: device %u of driver %u was not cleaned up: %u",
                    devices[i], driverId, status);
        }
    }
    free(devices);
    free(driverExit);
}

void
DmHandleDriverExit(
    _In_ uuid_t   process,
    _In_ uint64_t principal,
    _In_ int      exitCode,
    _In_ bool     crashed)
{
    struct __DriverExit* driverExit;
    uuid_t               job;

    driverExit = malloc(sizeof(struct __DriverExit));
    if (driverExit == NULL) {
        ERROR("DmHandleDriverExit: process %u ended, but its exit could not be recorded", process);
        return;
    }

    driverExit->Process = process;
    driverExit->Principal = principal;
    driverExit->ExitCode = exitCode;
    driverExit->Crashed = crashed;

    job = usched_job_queue(__DriverExitJob, driverExit);
    if (job == UUID_INVALID) {
        ERROR("DmHandleDriverExit: process %u ended, but the job that cleans up after it could not be queued",
              process);
        free(driverExit);
    }
}
