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
 * The I2C owner of a controller's device.
 *
 * A device of the firmware tree that enabled DEVICE_CONTROLLER_I2C gets one
 * dependency owner of kind FdtPlatformI2c for its own node. A device whose
 * plan names that node waits until the owner is there, and is a user of the
 * controller while it is prepared.
 *
 * The owner changes no hardware and sends no request to the driver. A client
 * of an I2C controller sends its transfers to the driver itself
 * (contracts/i2c.gr). So the owner needs no state of its own: the Users count
 * of its registration (DmDependencyOwner in owners.h) is the only count, and
 * it keeps the controller's record while a device uses it.
 *
 * A device of the ACPI device bus has no node and gets no owner. Its record
 * has I2cNode set to FDT_CONTROLLER_NONE, and every function here leaves such
 * a record as it is.
 */

#include <ddk/utils.h>

#include <dependency/controller/record.h>
#include <dependency/owners.h>

// The owner's Accepts. DmDependencyFindOwner calls it with the dependency
// lock held, which protects State. An ended controller accepts nothing, so
// a device that names its node waits again.
static int
__I2cAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmController* controller = context;

    return controller->State == DmControllerWorking && dependency->Kind == FdtPlatformI2c;
}

// Hands out the record as the token. The caller has reserved a user of the
// owner before this call, and that reservation becomes the user of the token.
// The controller may have ended since the owner was found, so its state is
// read again here.
static oserr_t
__I2cAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmController* controller = context;

    if (!DmControllerIsWorking(controller)) {
        WARNING("__I2cAcquire: I2C controller node %u has ended (%u)",
                dependency->NodeOffset, OS_ENOTCONNECTED);
        return OS_ENOTCONNECTED;
    }
    *token = controller;
    return OS_EOK;
}

// There is nothing to undo. The caller lowers the user count after this. It
// works for an ended controller as well, so a device can always stop.
static oserr_t
__I2cRelease(
    _In_ void* context,
    _In_ void* token)
{
    _CRT_UNUSED(context);
    _CRT_UNUSED(token);
    return OS_EOK;
}

static const struct DmDependencyOperations g_i2cOperations = {
    .Acquire = __I2cAcquire,
    .Release = __I2cRelease,
    .Accepts = __I2cAccepts
};

oserr_t
DmI2cRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    oserr_t status;

    status = DmDependencyRegister(nodes->I2cNode, FdtPlatformI2c, &g_i2cOperations, controller);
    if (status != OS_EOK) {
        ERROR("DmI2cRegister: I2C node %u could not be registered (%u)", nodes->I2cNode, status);
        return status;
    }

    controller->I2cNode = nodes->I2cNode;
    return OS_EOK;
}

uint32_t
DmI2cUsers(
    _In_ const struct DmController* controller)
{
    if (controller->I2cNode == FDT_CONTROLLER_NONE) {
        return 0;
    }
    return DmDependencyUsers(controller->I2cNode, FdtPlatformI2c);
}

oserr_t
DmI2cUnregister(
    _In_ struct DmController* controller)
{
    uint32_t node = controller->I2cNode;
    uint32_t users;
    oserr_t  status;

    if (node == FDT_CONTROLLER_NONE) {
        return OS_EOK;
    }

    // The registration points into the controller record, so a node that
    // still has users must keep both.
    users = DmI2cUsers(controller);
    if (users != 0) {
        WARNING("DmI2cUnregister: I2C node %u still has %u users (%u)", node, users, OS_EBUSY);
        return OS_EBUSY;
    }

    status = DmDependencyUnregister(node, FdtPlatformI2c);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("DmI2cUnregister: I2C node %u could not be unregistered (%u)", node, status);
        return status;
    }

    // OS_ENOENT means the node has no registration, so nothing points into
    // the record for it.
    if (status == OS_ENOENT) {
        WARNING("DmI2cUnregister: I2C node %u was not registered", node);
    }
    controller->I2cNode = FDT_CONTROLLER_NONE;
    return OS_EOK;
}
