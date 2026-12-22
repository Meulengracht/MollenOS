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
 * the release of a device's dependencies when it goes away.
 *
 * The dependency layer handles the stage, reset, clock, supply, GPIO line
 * and controller requests of a device (DmConsumerRequest in
 * dependency/consumer/requests.c). This file adds what only the platform bus
 * knows (PlatformRequestRules): the DMA grants and interrupt leases that
 * still use a device, the kinds of controller a device may work as, and the
 * release of its waiting devices.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>

// The kinds of controller a platform device may work as: every kind that a
// device of the firmware tree can have.
#define PLATFORM_CONTROLLER_KINDS DM_CONTROLLER_TREE_KINDS

// The CheckIdle entry of the platform bus, see struct DmConsumerStageChecks.
// DMA and IRQ users may still need clocks or power after the driver stops
// its engine, so they must finish cleanup before the dependencies go. Runs
// from the device's request, without the dependency lock. The DMA references
// are counted under the bus lock, so the check takes it.
static oserr_t
__StageCheckIdle(
    _In_ void*            context,
    _In_ enum DeviceStage stage)
{
    struct PlatformEntry* entry = context;
    oserr_t               status = OS_EOK;
    uint32_t              i;

    usched_mtx_lock(&entry->Bus->Lock);
    if (PlatformDmaInUse(entry)) {
        WARNING("__StageCheckIdle: node %u stage %u still has %u DMA references (%u)",
                entry->Firmware.FirmwareNode, stage, entry->DmaReferences, OS_EBUSY);
        status = OS_EBUSY;
    } else if (PlatformInterruptsInUse(entry, &i)) {
        WARNING("__StageCheckIdle: node %u stage %u interrupt %u is still allocated (%u)",
                entry->Firmware.FirmwareNode, stage, i, OS_EBUSY);
        status = OS_EBUSY;
    }
    usched_mtx_unlock(&entry->Bus->Lock);
    return status;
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
    rules->Stage.CheckIdle = __StageCheckIdle;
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
    rules->Bus = entry->Bus;
}

void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry)
{
    int     inUse;
    oserr_t status;

    // The driver's supply choices end with the device.
    DmConsumerSupplyChoicesClear(&entry->Consumer);

    if (entry->Consumer.Preparation != NULL) {
        // DMA and interrupt users keep clocks and supplies in use, so a
        // device that still has them keeps its dependencies. Bus removal
        // reports it. The DMA references are counted under the bus lock.
        usched_mtx_lock(&entry->Bus->Lock);
        inUse = PlatformDmaInUse(entry) || PlatformInterruptsInUse(entry, NULL);
        usched_mtx_unlock(&entry->Bus->Lock);
        if (inUse) {
            ERROR("PlatformPreparationEnd: node %u is released with DMA or interrupts in use",
                    entry->Firmware.FirmwareNode);
            return;
        }

        status = DmConsumerRelease(&entry->Consumer);
        if (status != OS_EOK) {
            ERROR("PlatformPreparationEnd: node %u dependencies could not be released (%u)",
                  entry->Firmware.FirmwareNode, status);
            return;
        }
    }
}
