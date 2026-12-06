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
 * The stage requests of a platform device: DevicePrepare, DeviceStart and
 * DeviceStop, and the reset of a prepared device.
 *
 * The dependency layer acquires and releases the dependencies of a device
 * (dependency/consumer/prepare.c). This file adds what only the platform bus
 * knows: the DMA grants and interrupt leases that still use a device, and the
 * Ethernet MACs that the bus cannot bring up.
 */

#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/ethernet.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>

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

oserr_t
PlatformDeviceSetStage(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum DeviceStage      stage)
{
    const struct DmConsumerStageChecks checks = {
        .CheckIdle = __StageCheckIdle,
        .CheckPrepare = __StageCheckPrepare,
        .Context = entry
    };

    // DmConsumerSetStage logs its own failures.
    return DmConsumerSetStage(&entry->Consumer, principal, stage, &checks);
}

oserr_t
PlatformDeviceReset(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    oserr_t status;

    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        ERROR("PlatformDeviceReset: node %u reset request has an invalid argument (length %zu) (%u)",
              entry->Firmware.FirmwareNode, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // No idle check on purpose: a device keeps its DMA context and its
    // interrupt lines over a reset. The stop path keeps its own check.
    status = DmConsumerReset(&entry->Consumer, principal);
    if (status != OS_EOK) {
        WARNING("PlatformDeviceReset: node %u reset failed (%u)", entry->Firmware.FirmwareNode, status);
        return status;
    }
    return OS_EOK;
}

void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry)
{
    oserr_t status;

    // The driver's supply choices end with the device.
    DmConsumerSupplyChoicesClear(&entry->Consumer);

    if (entry->Consumer.Preparation == NULL) {
        return;
    }

    // DMA and interrupt users keep clocks and supplies in use, so a device
    // that still has them keeps its dependencies. Bus removal reports it.
    if (PlatformDmaInUse(entry) || PlatformInterruptsInUse(entry, NULL)) {
        WARNING("PlatformPreparationEnd: node %u is released with DMA or interrupts in use",
                entry->Firmware.FirmwareNode);
        return;
    }

    status = DmConsumerRelease(&entry->Consumer);
    if (status != OS_EOK) {
        ERROR("PlatformPreparationEnd: node %u dependencies could not be released (%u)",
              entry->Firmware.FirmwareNode, status);
    }
}
