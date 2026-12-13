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
 * Holds platform devices back from their drivers until every dependency that
 * needs a runtime owner has one.
 *
 * A driver cannot finish DevicePrepare while a clock, supply or other
 * dependency has no owner. Handing it the device anyway only produces a failed
 * prepare and a driver that gives up. So the device stays published but is not
 * matched with a driver. When the last missing owner registers, binding is
 * enabled from a separate job. A device whose owner never appears stays
 * published and unassigned for the life of deviced. Whether a device must
 * wait is decided by DmConsumerWaitingCheck (dependency/consumer/waiting.c).
 *
 * Most waiting devices have no driver at all, for example the audio codec on
 * the Raspberry Pi 4. Their detail is only traced. Once the driver
 * configurations are known, PlatformWaitingReport names the waiting devices
 * that a known driver matches at NOTICE level, and logs one summary line.
 */

#include <ddk/utils.h>
#include <devices.h>
#include <drivers.h>
#include <os/usched/job.h>
#include <string.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/waiting.h>

static void
__PlatformBindWaiting(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uuid_t  deviceId = (uuid_t)(uintptr_t)argument;
    oserr_t status;

    _CRT_UNUSED(cancellationToken);

    // Runs without any lock held. Binding takes the DMA and registry locks
    // and may start the driver.
    status = DmDeviceEnableDriverBinding(deviceId);
    if (status != OS_EOK) {
        WARNING("__PlatformBindWaiting: device %u could not be bound (%u)", deviceId, status);
    }
}

void
PlatformWaitingRelease(
    _In_ struct PlatformBus* bus)
{
    struct PlatformEntry* entry;
    uuid_t                job;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Binding != PlatformBindingWaiting ||
            DmConsumerWaitingCheck(&entry->Consumer, DmWaitingLogNone)) {
            continue;
        }

        // A device that is still being published has no ID yet. Its publisher
        // sees the cleared flag and enables binding itself.
        if (entry->DeviceId == UUID_INVALID) {
            entry->Binding = PlatformBindingAllowed;
            continue;
        }

        // The job is the only thing that binds the device. Without it the
        // device keeps waiting, so the next release tries again and
        // PlatformWaitingReport still counts it.
        job = usched_job_queue(__PlatformBindWaiting, (void*)(uintptr_t)entry->DeviceId);
        if (job == UUID_INVALID) {
            ERROR("PlatformWaitingRelease: device %u binding job could not be queued, the device keeps waiting",
                  entry->DeviceId);
            continue;
        }

        entry->Binding = PlatformBindingAllowed;
        NOTICE("Platform: %s has every dependency owner, binding its driver",
               entry->Firmware.Base.Identification.Description);
    }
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
        held = entry->Binding == PlatformBindingWaiting && !entry->IsBus;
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
        if (entry->Binding == PlatformBindingWaiting) {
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
