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
 * The dependency layer handles the stage, reset, clock, supply, PHY reset
 * and controller requests of a device (DmConsumerRequest in
 * dependency/consumer/requests.c). This file adds what only the platform bus
 * knows (PlatformRequestRules): the DMA grants and interrupt leases that
 * still use a device, the Ethernet MACs that the bus cannot bring up, the
 * kinds of controller a device may work as, and the release of its waiting
 * devices.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/ethernet.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>

// The kinds of controller a platform device may work as: every kind that a
// device of the firmware tree can have.
#define PLATFORM_CONTROLLER_KINDS DM_CONTROLLER_TREE_KINDS

// The CheckIdle entry of the platform bus, see struct DmConsumerStageChecks.
// DMA and IRQ users may still need clocks or power after the driver stops
// its engine, so they must finish cleanup before the dependencies go.
static oserr_t
__StageCheckIdle(
    _In_ void*            context,
    _In_ enum DeviceStage stage)
{
    struct PlatformEntry* entry = context;
    uint32_t              i;

    if (PlatformDmaInUse(entry)) {
        WARNING("__StageCheckIdle: node %u stage %u still has %u DMA references (%u)",
                entry->Firmware.FirmwareNode, stage, entry->DmaReferences, OS_EBUSY);
        return OS_EBUSY;
    }

    if (PlatformInterruptsInUse(entry, &i)) {
        WARNING("__StageCheckIdle: node %u stage %u interrupt %u is still allocated (%u)",
                entry->Firmware.FirmwareNode, stage, i, OS_EBUSY);
        return OS_EBUSY;
    }
    return OS_EOK;
}

// The CheckPrepare entry of the platform bus. An Ethernet MAC that the bus
// cannot bring up is rejected before any dependency is enabled.
static oserr_t
__StageCheckPrepare(
    _In_ void* context)
{
    return PlatformEthernetCheckPrepare(context);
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

// The ReleaseWaiting entry of the platform bus, see struct
// DmConsumerRequestRules. The caller holds the bus lock and the dependency
// lock.
static void
__RulesReleaseWaiting(
    _In_ void* bus)
{
    PlatformWaitingRelease(bus);
}

void
PlatformRequestRules(
    _In_  struct PlatformEntry*          entry,
    _Out_ struct DmConsumerRequestRules* rules)
{
    rules->Stage.CheckIdle = __StageCheckIdle;
    rules->Stage.CheckPrepare = __StageCheckPrepare;
    rules->Stage.Context = entry;
    rules->ControllerKinds = PLATFORM_CONTROLLER_KINDS;

    // The bus refuses every request of its devices while it is removed
    // (__PlatformControl in device.c), so no request gets this far then.
    rules->IsShuttingDown = NULL;
    rules->ReleaseWaiting = __RulesReleaseWaiting;
    rules->Bus = entry->Bus;
}

void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry)
{
    oserr_t status;

    // The driver's supply choices end with the device.
    DmConsumerSupplyChoicesClear(&entry->Consumer);

    if (entry->Consumer.Preparation != NULL) {
        // DMA and interrupt users keep clocks and supplies in use, so a
        // device that still has them keeps its dependencies. Bus removal
        // reports it.
        if (PlatformDmaInUse(entry) || PlatformInterruptsInUse(entry, NULL)) {
            WARNING("PlatformPreparationEnd: node %u is released with DMA or interrupts in use",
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

    // A MAC stays a user of the reset line of its PHY until its clocks are
    // released. The line keeps the level of the last pulse.
    DmPhyResetRelease(&entry->Consumer);
}
