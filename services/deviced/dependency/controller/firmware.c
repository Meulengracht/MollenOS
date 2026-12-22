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
 * Requests to the platform firmware inside deviced, see firmware.h. A request
 * goes to the driver of the device that enabled DEVICE_CONTROLLER_FIRMWARE.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/firmware.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

struct DmController*
DmFirmwareFindController(void)
{
    struct DmController* controller;

    for (controller = DmControllerNext(NULL); controller != NULL; controller = DmControllerNext(controller)) {
        if (controller->State == DmControllerWorking && (controller->Kinds & DEVICE_CONTROLLER_FIRMWARE)) {
            return controller;
        }
    }
    return NULL;
}

oserr_t
DmFirmwareStopDisplay(void)
{
    struct DmController* controller;
    oserr_t              status;

    DmDependencyLock();
    controller = DmFirmwareFindController();

    // No driver to send the request to. The caller logs the failure with
    // the device that asked.
    if (controller == NULL) {
        DmDependencyUnlock();
        return OS_ENOTCONNECTED;
    }

    // The asking device holds no user of the firmware controller, and the
    // stop may take seconds. Count it as a call in flight, so the record
    // stays even if its device goes away meanwhile.
    status = DmControllerCallBegin(controller);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&controller->OperationLock);
    status = DmControllerFirmwareStopDisplay(controller);
    usched_mtx_unlock(&controller->OperationLock);

    DmDependencyLock();
    DmControllerCallEnd(controller);
    DmDependencyUnlock();
    return status;
}
