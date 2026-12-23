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
 * Walks the platform devices that are held back from their drivers until every
 * dependency that needs a runtime owner has one. Why a device waits, and how
 * it is marked and released, is in dependency/consumer/waiting.c.
 *
 * Most waiting devices have no driver at all, for example the audio codec on
 * the Raspberry Pi 4. Their detail is only traced. Once the driver
 * configurations are known, PlatformWaitingReport names the waiting devices
 * that a known driver matches at NOTICE level, and logs one summary line.
 */

#include <ddk/utils.h>
#include <drivers.h>
#include <string.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>

void
PlatformWaitingRelease(
    _In_ struct PlatformBus* bus)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        DmConsumerWaitingRelease(&entry->Consumer, entry->DeviceId);
    }
}

void
PlatformWaitingReleaseCallback(
    _In_ void* context)
{
    struct PlatformBus* bus = context;

    usched_mtx_lock(&bus->Lock);
    if (bus->State != PlatformBusRemoving) {
        DmDependencyLock();
        PlatformWaitingRelease(bus);
        DmDependencyUnlock();
    }
    usched_mtx_unlock(&bus->Lock);
}

void
PlatformWaitingReport(
    _In_ struct PlatformBus* bus)
{
    struct PlatformEntry*       entry;
    struct DriverIdentification identification;
    char                        compatibles[PLATFORM_DEVICE_MAX_COMPATIBLES];
    uint32_t                    waiting = 0;
    uint32_t                    matched = 0;
    int                         held;

    // Entries are added when the bus is created and freed only when it is
    // destroyed, so the list can be walked without the lock. Driver matching
    // takes the driver list lock, which must not be taken under Bus->Lock.
    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        usched_mtx_lock(&bus->Lock);
        held = entry->Consumer.Binding == DmConsumerBindingWaiting && !entry->IsBus;
        if (held) {
            memcpy(compatibles, entry->Firmware.Compatibles, entry->Firmware.CompatibleLength);
        }
        usched_mtx_unlock(&bus->Lock);
        if (!held) {
            continue;
        }

        waiting++;
        memset(&identification, 0, sizeof(identification));
        identification.Kind = DriverIdentityPlatform;
        identification.FirmwareIds = compatibles;
        identification.FirmwareIdLength = entry->Firmware.CompatibleLength;
        if (!DmDriverAnyMatches(&identification)) {
            continue;
        }

        // Log the detail again at NOTICE level, if the device still waits.
        matched++;
        usched_mtx_lock(&bus->Lock);
        if (entry->Consumer.Binding == DmConsumerBindingWaiting) {
            // The check asks the owners, which the dependency lock protects.
            DmDependencyLock();
            DmConsumerWaitingCheck(&entry->Consumer, DmWaitingLogNotice);
            DmDependencyUnlock();
        }
        usched_mtx_unlock(&bus->Lock);
    }

    if (waiting != 0) {
        NOTICE("Platform: %u devices wait for dependency owners, %u of them have a matching driver",
               waiting, matched);
    }
}
