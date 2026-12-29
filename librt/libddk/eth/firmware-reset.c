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
 * The reset pulse of the PHY, which the MAC driver sends itself through the
 * GPIO line request of deviced. See EthernetFirmwareResetPhy in firmware.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>

#include <ddk/eth/firmware.h>

// Waits the given time on the calling job, so the other jobs of the driver
// run meanwhile. When the job cannot sleep, because the monotonic clock
// cannot be read, it busy-waits instead, so the PHY still gets the whole
// time.
static oserr_t
__ResetWait(
    _In_ const EthernetFirmware_t* firmware,
    _In_ uint32_t                  microseconds,
    _In_ const char*               what)
{
    oserr_t status;

    if (microseconds == 0) {
        return OS_EOK;
    }

    if (usched_job_sleep_us(microseconds) == 0) {
        return OS_EOK;
    }

    WARNING("Ethernet %u: the %s wait of %u us could not sleep (errno %i), busy-waiting instead",
            firmware->Reset.Line.Device, what, microseconds, errno);
    status = DDKStallUs(microseconds);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: the %s wait of %u us failed (%u)", firmware->Reset.Line.Device, what,
              microseconds, status);
    }
    return status;
}

// Steps:
// 1. Make the line an output at the asserted level. Doing it in one request
//    means the line never shows the released level before the pulse.
// 2. Wait AssertUs.
// 3. Release the line.
// 4. Wait DeassertUs, so the PHY answers on MDIO afterwards.
// A failed step leaves the line as it is then, and the PHY may still be held
// in reset. The caller fails the start of the port.
oserr_t
EthernetFirmwareResetPhy(
    _In_ const EthernetFirmware_t* firmware)
{
    const EthernetReset_t* reset;
    oserr_t                status;

    if (firmware == NULL) {
        ERROR("EthernetFirmwareResetPhy: missing firmware answer");
        return OS_EINVALPARAMS;
    }

    reset = &firmware->Reset;
    if (reset->Source == EthernetResetNone) {
        return OS_EOK;
    }

    status = DeviceGpioLineSetOutput(&reset->Line, DEVICE_GPIO_LINE_ASSERTED);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: asserting the PHY reset line %s failed (%u)", reset->Line.Device,
              reset->Line.Property, status);
        return status;
    }

    status = __ResetWait(firmware, reset->AssertUs, "assert");
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceGpioLineSet(&reset->Line, DEVICE_GPIO_LINE_RELEASED);
    if (status != OS_EOK) {
        ERROR("Ethernet %u: releasing the PHY reset line %s failed (%u)", reset->Line.Device,
              reset->Line.Property, status);
        return status;
    }
    return __ResetWait(firmware, reset->DeassertUs, "release");
}
