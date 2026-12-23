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
 * What the platform bus adds to the dependency requests of its devices, and
 * to the cleanup after a driver whose process ended.
 *
 * The dependency layer handles the stage, reset, clock, supply, GPIO line
 * and controller requests of a device (DmConsumerRequest in
 * dependency/consumer/requests.c). This file adds what only the platform bus
 * knows (PlatformRequestRules): the DMA leases and interrupt leases that
 * still use a device, the kinds of controller a device may work as, the
 * release of its waiting devices, and the release of the interrupt leases of
 * an ended driver.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <devices.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>

// The kinds of controller a platform device may work as: every kind that a
// device of the firmware tree can have.
#define PLATFORM_CONTROLLER_KINDS DM_CONTROLLER_TREE_KINDS

// The InUse entry of the platform bus, see struct DmConsumerStageChecks.
// DMA and IRQ users may still need clocks or power after the driver stops
// its engine, so they must finish cleanup before the dependencies go. The
// device is busy, so its interrupt leases do not change, and
// PlatformPrepareDma grants no new DMA. Takes the registry lock only.
static int
__PlatformInUse(
    _In_ void* context)
{
    struct PlatformEntry* entry = context;
    uint32_t              i;

    if (DmDeviceDmaInUse(entry->DeviceId)) {
        WARNING("__PlatformInUse: node %u still has a DMA lease", entry->Firmware.FirmwareNode);
        return 1;
    }
    if (PlatformInterruptsInUse(entry, &i)) {
        WARNING("__PlatformInUse: node %u interrupt %u is still allocated", entry->Firmware.FirmwareNode, i);
        return 1;
    }
    return 0;
}

// The ReleaseInterrupts entry of the platform bus, see struct
// DmConsumerRequestRules. The leases belong to the busy device, so no lock is
// needed. Each lease that stays is logged.
static void
__PlatformReleaseInterrupts(
    _In_ void* context)
{
    PlatformInterruptsRelease(context);
}

int
PlatformIsRuntimeBusy(
    _In_ const struct PlatformEntry* entry)
{
    // Partial setup may still have dependency tokens. These must be released
    // before removal, even if preparation never completed.
    if (entry->Consumer.Preparation != NULL || entry->Consumer.Controller != NULL) {
        return 1;
    }
    return PlatformInterruptsInUse(entry, NULL);
}

void
PlatformRequestRules(
    _In_  struct PlatformEntry*          entry,
    _Out_ struct DmConsumerRequestRules* rules)
{
    rules->Stage.InUse = __PlatformInUse;
    // A MAC whose PHY has a reset line waits for the line's controller
    // through its plan, so the bus refuses no device before a prepare.
    rules->Stage.CheckPrepare = NULL;
    rules->Stage.Context = entry;
    rules->ControllerKinds = PLATFORM_CONTROLLER_KINDS;

    // The bus refuses every request of its devices while it is removed
    // (__PlatformControl in device.c), so no request gets this far then.
    rules->IsShuttingDown = NULL;

    // Takes the bus lock and the dependency lock itself, and skips a bus
    // that is being removed.
    rules->ReleaseWaiting = PlatformWaitingReleaseCallback;
    rules->ReleaseInterrupts = __PlatformReleaseInterrupts;
    rules->Lock = &entry->Bus->Lock;
    rules->Idle = &entry->Bus->Idle;
    rules->Bus = entry->Bus;
}
