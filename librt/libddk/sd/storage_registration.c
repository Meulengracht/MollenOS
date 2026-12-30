/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * SD storage adapter: registration with filed. See storage.h for
 * SDStorageRegister and SDStorageUnregister, and storage_private.h for how
 * the adapter files fit together.
 *
 * Registration runs on the controller worker, and the worker never blocks.
 * The three existing drivers show the two ways that are safe elsewhere. MSD
 * waits for the result, because its registration job holds no lock. AHCI and
 * virtio-blk send from the module main loop or under a lock that loop needs.
 * That loop is the only place that reads IPC answers, so they cannot wait,
 * and they drop the result. Waiting here would stop the worker, and with it
 * every completion and request of the controller, for an IPC round trip.
 * Dropping the result would lose filed's answer, which says whether the disk
 * was accepted (OS_EEXISTS for a pair that is still registered, for example).
 * So the worker sends the request and looks at its status every 10 ms with
 * gracht_client_get_status, which never waits. The main loop delivers the
 * answer meanwhile. Once it has arrived, the generated result function reads
 * it. After SD_STORAGE_REGISTRATION_WAIT_US (5 seconds) without an answer the
 * request is abandoned, so the client does not keep it, and the outcome is
 * reported as unknown.
 *
 * Threading: everything here runs on the controller worker. It touches only
 * the adapter's Registration fields, the IDs in its descriptor and the host.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_utils.h>

#include <sys_storage_service_client.h>

#include "storage_private.h"

// How often the worker looks for filed's answer to register or unregister.
// filed answers once it has checked its list, so the answer normally arrives
// at the first look. How long it looks is SD_STORAGE_REGISTRATION_WAIT_US.
#define __REGISTRATION_POLL_DELAY_US  10000U

// The state that filed's answer leads to, see SDStorageRegistrationState.
static enum SDStorageRegistrationState
__StateAfterAnswer(
    _In_ enum SDStorageRegistrationState waiting,
    _In_ oserr_t                         result)
{
    if (waiting == SDStorageRegistering) {
        if (result == OS_EOK || result == OS_ETIMEOUT || result == OS_EPROTOCOL) {
            return SDStorageRegistered;
        }
        return SDStorageNotRegistered;
    }
    if (result == OS_EOK || result == OS_ENOENT) {
        return SDStorageNotRegistered;
    }
    return SDStorageRegistered;
}

static void
__EndRegistration(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      result)
{
    SDStorageRegistration_t*    registration = &adapter->Registration;
    SDStorageRegistrationDoneFn done = registration->Done;
    void*                       context = registration->DoneContext;
    const char*                 name = registration->State == SDStorageRegistering ? "register" : "unregister";

    // filed answers OS_ENOENT to an unregister for a disk it does not list,
    // which leaves the disk unregistered as well.
    if (result == OS_EOK) {
        NOTICE("SD storage %u: filed accepted %s", adapter->Descriptor.DeviceID, name);
    } else if (result == OS_ENOENT && registration->State == SDStorageUnregistering) {
        NOTICE("SD storage %u: unregister ended with %u, filed did not list the disk",
               adapter->Descriptor.DeviceID, result);
    } else {
        ERROR("SD storage %u: %s ended with %u", adapter->Descriptor.DeviceID, name, result);
    }
    registration->State = __StateAfterAnswer(registration->State, result);
    done(adapter, result, context);
}

// Whether a register or unregister request waits for filed's answer.
static bool
__Waiting(
    _In_ SDStorage_t* adapter)
{
    return adapter->Registration.State == SDStorageRegistering ||
           adapter->Registration.State == SDStorageUnregistering;
}

static void
__AbandonRegistration(
    _In_ SDStorage_t* adapter)
{
    int status;

    status = gracht_client_abandon(GetGrachtClient(), &adapter->Registration.Message.base);
    if (status != 0) {
        WARNING("SD storage %u: dropping the filed request failed: %i", adapter->Descriptor.DeviceID, status);
    }
}

// Reads filed's result once the answer has arrived.
static oserr_t
__ReadRegistrationResult(
    _In_ SDStorage_t* adapter)
{
    SDStorageRegistration_t* registration = &adapter->Registration;
    oserr_t                  result = OS_EUNKNOWN;
    int                      status;

    if (registration->State == SDStorageRegistering) {
        status = sys_storage_register_result(GetGrachtClient(), &registration->Message.base, &result);
    } else {
        status = sys_storage_unregister_result(GetGrachtClient(), &registration->Message.base, &result);
    }
    if (status != 0) {
        ERROR("SD storage %u: reading filed's answer failed: %i", adapter->Descriptor.DeviceID, status);
        return OS_EPROTOCOL;
    }
    return result;
}

static void
__OnRegistrationCheck(
    _In_ SDWork_t* work)
{
    SDStorage_t*             adapter = work->Context;
    SDStorageRegistration_t* registration = &adapter->Registration;
    int                      state;
    oserr_t                  oserr;

    state = gracht_client_get_status(GetGrachtClient(), &registration->Message.base);
    if (state == GRACHT_MESSAGE_COMPLETED) {
        __EndRegistration(adapter, __ReadRegistrationResult(adapter));
        return;
    }
    if (state != GRACHT_MESSAGE_INPROGRESS) {
        ERROR("SD storage %u: the filed request failed in transport: %i", adapter->Descriptor.DeviceID, state);
        __AbandonRegistration(adapter);
        __EndRegistration(adapter, OS_EPROTOCOL);
        return;
    }
    if (registration->WaitedUs >= SD_STORAGE_REGISTRATION_WAIT_US) {
        __AbandonRegistration(adapter);
        __EndRegistration(adapter, OS_ETIMEOUT);
        return;
    }

    registration->WaitedUs += __REGISTRATION_POLL_DELAY_US;
    oserr = adapter->Host->Operations->Schedule(adapter->Host, &registration->Check, __REGISTRATION_POLL_DELAY_US);
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: scheduling the next look for filed's answer failed: %u",
              adapter->Descriptor.DeviceID, oserr);
        __AbandonRegistration(adapter);
        __EndRegistration(adapter, OS_ETIMEOUT);
    }
}

// Starts the wait for filed's answer to the request that was just sent.
// waiting is SDStorageRegistering or SDStorageUnregistering. When the worker
// cannot look for the answer, the request is abandoned and the state goes
// back to what it was.
static oserr_t
__WaitForRegistration(
    _In_ SDStorage_t*                    adapter,
    _In_ enum SDStorageRegistrationState waiting,
    _In_ SDStorageRegistrationDoneFn     done,
    _In_ void*                           context)
{
    SDStorageRegistration_t*        registration = &adapter->Registration;
    enum SDStorageRegistrationState before = registration->State;
    oserr_t                         oserr;

    registration->State = waiting;
    registration->WaitedUs = 0;
    registration->Done = done;
    registration->DoneContext = context;
    oserr = adapter->Host->Operations->Schedule(adapter->Host, &registration->Check, __REGISTRATION_POLL_DELAY_US);
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: scheduling the look for filed's answer failed: %u",
              adapter->Descriptor.DeviceID, oserr);
        __AbandonRegistration(adapter);
        registration->State = before;
        return oserr;
    }
    return OS_EOK;
}

oserr_t
SDStorageRegister(
    _In_ SDStorage_t*                adapter,
    _In_ SDStorageRegistrationDoneFn done,
    _In_ void*                       context)
{
    enum sys_storage_flags flags = 0;
    int                    status;

    if (adapter == NULL || done == NULL) {
        return OS_EINVALPARAMS;
    }
    if (__Waiting(adapter)) {
        return OS_EBUSY;
    }

    // The removable flag follows the slot, not the kind of card. A host
    // whose slot takes cards in and out (SD_HOST_FLAG_REMOVABLE) registers
    // every disk as removable, an MMC card in such a slot too. Only a slot
    // that firmware marks "non-removable", such as a soldered eMMC device,
    // registers without it. The bundled Compute Module trees mark their eMMC
    // slot "broken-cd" and not "non-removable", so that eMMC device is
    // registered as removable.
    if ((adapter->Host->Limits.Flags & SD_HOST_FLAG_REMOVABLE) != 0) {
        flags = SYS_STORAGE_FLAGS_REMOVABLE;
    }
    adapter->Registration.Message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    status = sys_storage_register(
        GetGrachtClient(),
        &adapter->Registration.Message.base,
        adapter->Descriptor.DriverID,
        adapter->Descriptor.DeviceID,
        flags
    );
    if (status != 0) {
        ERROR("SD storage %u: sending register to filed failed: %i", adapter->Descriptor.DeviceID, status);
        return OS_EUNKNOWN;
    }
    return __WaitForRegistration(adapter, SDStorageRegistering, done, context);
}

oserr_t
SDStorageUnregister(
    _In_ SDStorage_t*                       adapter,
    _In_ enum sys_storage_unregister_reason reason,
    _In_ SDStorageRegistrationDoneFn        done,
    _In_ void*                              context)
{
    int status;

    if (adapter == NULL || done == NULL) {
        return OS_EINVALPARAMS;
    }

    if (__Waiting(adapter)) {
        return OS_EBUSY;
    }

    adapter->Registration.Message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetFile());
    status = sys_storage_unregister(
        GetGrachtClient(),
        &adapter->Registration.Message.base,
        adapter->Descriptor.DriverID,
        adapter->Descriptor.DeviceID,
        reason
    );
    if (status != 0) {
        ERROR("SD storage %u: sending unregister to filed failed: %i", adapter->Descriptor.DeviceID, status);
        return OS_EUNKNOWN;
    }
    return __WaitForRegistration(adapter, SDStorageUnregistering, done, context);
}

enum SDStorageRegistrationState
SDStorageGetRegistration(
    _In_ SDStorage_t* adapter)
{
    if (adapter == NULL) {
        return SDStorageNotRegistered;
    }
    return adapter->Registration.State;
}

void
SDStorageRegistrationInitialize(
    _In_ SDStorage_t* adapter)
{
    adapter->Registration.State = SDStorageNotRegistered;
    adapter->Registration.Check.Function = __OnRegistrationCheck;
    adapter->Registration.Check.Context = adapter;
}
