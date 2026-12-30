/**
 * MollenOS
 *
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
 * Mass Storage Device Driver (Generic)
 */
//#define __TRACE

#include <ddk/convert/device.h>
#include <ddk/storage/convert.h>
#include <os/syslog.h>
#include <ioset.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/device.h>
#include "msd.h"

#include <ctt_driver_service_server.h>
#include <ctt_storage_service_server.h>

extern gracht_server_t* __crt_get_module_server(void);

// The disks, from before their setup starts until they are torn down. g_lock guards the
// list, and the State, the RemoveReason, the Registration and the Users of each disk. It
// is never held over a send, nor over a wait for anything but g_changed. g_changed is
// signalled when a disk has left the list, when a registration has ended and when the
// last job that used a disk is done with it.
static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_cnd g_changed;

static MSDDevice_t*
__FindDevice(
        _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

oserr_t
MsdDeviceBeginUse(
        _In_  uuid_t        deviceId,
        _Out_ MSDDevice_t** msdDeviceOut)
{
    MSDDevice_t* msdDevice;
    oserr_t      oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    msdDevice = __FindDevice(deviceId);
    if (msdDevice != NULL && msdDevice->State == MSD_DEVICE_READY) {
        msdDevice->Users++;
        *msdDeviceOut = msdDevice;
        oserr = OS_EOK;
    } else if (msdDevice != NULL && msdDevice->State == MSD_DEVICE_FAILED) {
        oserr = OS_EDEVFAULT;
    }
    usched_mtx_unlock(&g_lock);
    return oserr;
}

void
MsdDeviceEndUse(
        _In_ MSDDevice_t* msdDevice)
{
    usched_mtx_lock(&g_lock);
    msdDevice->Users--;
    if (msdDevice->Users == 0) {
        usched_cnd_notify_all(&g_changed);
    }
    usched_mtx_unlock(&g_lock);
}

// Tells filed that the disk goes away, if filed may list it. The mark is taken back before
// the send, so filed is told once, whichever job comes first.
static void
__TellFiled(
        _In_ MSDDevice_t*            msdDevice,
        _In_ enum DeviceRemoveReason reason)
{
    enum MsdRegistration registration;

    usched_mtx_lock(&g_lock);
    registration = msdDevice->Registration;
    if (registration == MSD_REGISTERED) {
        msdDevice->Registration = MSD_NOT_REGISTERED;
    }
    usched_mtx_unlock(&g_lock);

    if (registration == MSD_REGISTERED) {
        MSDDeviceUnregisterStorage(msdDevice, reason);
    }
}

void
MsdDeviceGiveUp(
        _In_ MSDDevice_t* msdDevice)
{
    usched_mtx_lock(&g_lock);
    if (msdDevice->State != MSD_DEVICE_READY) {
        usched_mtx_unlock(&g_lock);
        return;
    }
    msdDevice->State = MSD_DEVICE_FAILED;
    usched_mtx_unlock(&g_lock);

    // While the disk is still being registered, the job that does it tells filed.
    __TellFiled(msdDevice, DeviceRemoveGone);
}

oserr_t
OnLoad(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_changed);

    // Register supported protocols
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_storage_server_protocol);
    return UsbInitialize();
}

// Tears a disk down. The caller has set MSD_DEVICE_LEAVING, and no other job does this
// for the disk. The order matters:
// 1. A registration that runs is waited for. filed must get the unregister request
//    after the register request, and the answer tells whether it lists the disk.
// 2. filed is told. This comes before the wait for the requests, so that filed stops
//    using the disk early, also when a request takes long.
// 3. The jobs that still use the disk are waited for. No new one finds it.
// The disk stays on the list until then, so a job that waits for its end finds it.
static void
__TearDownDevice(
        _In_ MSDDevice_t*            msdDevice,
        _In_ enum DeviceRemoveReason reason)
{
    usched_mtx_lock(&g_lock);
    while (msdDevice->Registration == MSD_REGISTERING) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    usched_mtx_unlock(&g_lock);

    __TellFiled(msdDevice, reason);

    usched_mtx_lock(&g_lock);
    while (msdDevice->Users != 0) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    list_remove(&g_devices, &msdDevice->Header);
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);

    MSDDeviceDestroy(msdDevice);
}

// Takes one disk away, whatever it is doing:
// 1. A disk that is still set up is marked as leaving. The job that sets it up tears it
//    down when its current step returns.
// 2. A disk that leaves already is torn down by another job.
// In both cases this waits until the disk has left the list. The disk is looked up again
// after each wait, as it is freed by then.
// 3. A disk that is ready or was given up is torn down here.
// Returns OS_EOK when the disk is gone, or OS_ENOENT when there was none.
static oserr_t
__RemoveDevice(
        _In_ uuid_t                  deviceId,
        _In_ enum DeviceRemoveReason reason)
{
    MSDDevice_t* msdDevice;
    oserr_t      oserr = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    while ((msdDevice = __FindDevice(deviceId)) != NULL &&
           (msdDevice->State == MSD_DEVICE_STARTING || msdDevice->State == MSD_DEVICE_LEAVING)) {
        if (msdDevice->State == MSD_DEVICE_STARTING) {
            msdDevice->State = MSD_DEVICE_LEAVING;
            msdDevice->RemoveReason = reason;
        }
        oserr = OS_EOK;
        usched_cnd_wait(&g_changed, &g_lock);
    }

    if (msdDevice == NULL) {
        usched_mtx_unlock(&g_lock);
        return oserr;
    }
    msdDevice->State = MSD_DEVICE_LEAVING;
    msdDevice->RemoveReason = reason;
    usched_mtx_unlock(&g_lock);

    __TearDownDevice(msdDevice, reason);
    return OS_EOK;
}

// Returns the ID of the first disk on the list, or UUID_INVALID.
static uuid_t
__FirstDevice(void)
{
    uuid_t deviceId = UUID_INVALID;

    usched_mtx_lock(&g_lock);
    if (g_devices.head != NULL) {
        deviceId = ((MSDDevice_t*)g_devices.head->value)->Device->Base.Id;
    }
    usched_mtx_unlock(&g_lock);
    return deviceId;
}

void
OnUnload(void)
{
    uuid_t deviceId;

    // The disks use the pool that UsbCleanup frees, so each one must be gone before it.
    // This also waits for a removal that is running. The devices may still be attached.
    while ((deviceId = __FirstDevice()) != UUID_INVALID) {
        (void)__RemoveDevice(deviceId, DeviceRemoveLeaving);
    }
    UsbCleanup();
}

oserr_t OnEvent(struct ioset_event* event)
{
    return OS_ENOTSUPPORTED;
}

// Registers a disk with filed after its setup. The caller has set MSD_REGISTERING and
// holds one use of the disk, which this gives back. A removal that comes in meanwhile
// waits for the end of the registration. filed can use the disk before it ends, so the
// disk may have been given up by then.
static void
__RegisterDevice(
        _In_ MSDDevice_t* msdDevice)
{
    enum MsdRegistration registration;
    bool                 failed;

    registration = MSDDeviceRegisterStorage(msdDevice);

    usched_mtx_lock(&g_lock);
    msdDevice->Registration = registration;
    failed = msdDevice->State == MSD_DEVICE_FAILED;
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);

    if (failed) {
        __TellFiled(msdDevice, DeviceRemoveGone);
    }
    MsdDeviceEndUse(msdDevice);
}

// Sets a new disk up and registers it with filed. filed sends its stat query
// right after it answers the register request. The stat query is handled in
// its own job, and that job can run before this one continues. The disk is
// therefore ready before it is registered, so the stat handler always finds it.
void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* device)
{
    UsbDevice_t*            usbDevice;
    MSDDevice_t*            msdDevice;
    enum DeviceRemoveReason reason = DeviceRemoveLeaving;
    oserr_t                 oserr;

    usbDevice = (UsbDevice_t*)from_sys_device(device);
    if (usbDevice == NULL) {
        ERROR("ctt_driver_register_device_invocation failed to read the device description");
        return;
    }

    msdDevice = MSDDeviceCreate(usbDevice);
    if (msdDevice == NULL) {
        return;
    }

    // The disk is on the list before the first wait of its setup, so a removal that
    // comes in meanwhile finds it.
    usched_mtx_lock(&g_lock);
    if (__FindDevice(msdDevice->Device->Base.Id) != NULL) {
        usched_mtx_unlock(&g_lock);
        WARNING("MSD device %u: the driver has this device already", msdDevice->Device->Base.Id);
        MSDDeviceDestroy(msdDevice);
        return;
    }
    list_append(&g_devices, &msdDevice->Header);
    usched_mtx_unlock(&g_lock);

    // MSDDeviceSetup logs why it fails. A drive without a medium is logged only at
    // debug level, and a pull not at all. Nothing is logged here.
    oserr = MSDDeviceSetup(msdDevice);

    usched_mtx_lock(&g_lock);
    if (oserr == OS_EOK && msdDevice->State == MSD_DEVICE_STARTING) {
        msdDevice->State = MSD_DEVICE_READY;
        msdDevice->Registration = MSD_REGISTERING;
        msdDevice->Users++;
        usched_mtx_unlock(&g_lock);
        __RegisterDevice(msdDevice);
        return;
    }

    // The setup failed, or a removal waits for this job. The disk was never registered,
    // so filed is not told.
    if (MsdDeviceIsLeaving(msdDevice)) {
        reason = msdDevice->RemoveReason;
    }
    msdDevice->State = MSD_DEVICE_LEAVING;
    msdDevice->RemoveReason = reason;
    usched_mtx_unlock(&g_lock);
    __TearDownDevice(msdDevice, reason);
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t oserr;

    oserr = __RemoveDevice(deviceId, reason);
    if (oserr == OS_EOK) {
        // Boot tests read this line.
        DEBUG("MSD device %u: the device is gone, the driver let it go", deviceId);
    }
    return oserr;
}

void ctt_storage_stat_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    struct sys_disk_descriptor gdescriptor = { 0 };
    StorageDescriptor_t        descriptor;
    MSDDevice_t*               device;
    oserr_t                    oserr;
    TRACE("[msd] [stat]");
    
    oserr = MsdDeviceBeginUse(deviceId, &device);
    if (oserr == OS_EOK) {
        // The answer points at the texts of the descriptor. They are copied, as a
        // removal may free the disk while the answer is sent.
        descriptor = device->Descriptor;
        MsdDeviceEndUse(device);
        TRACE("[msd] [stat] sectorCount %llu, sectorSize %u",
            descriptor.SectorCount,
            descriptor.SectorSize);
        to_sys_disk_descriptor_ddk(&descriptor, &gdescriptor);
    }
    
    ctt_storage_stat_response(message, oserr, &gdescriptor);
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    MSDDevice_t* device = __FindDevice(deviceId);
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }

    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}

// libddk requires these protocol handlers even though MSD does not use them.
void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId) { }
