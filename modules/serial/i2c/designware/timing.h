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
 * The timing of the clock line: from the ACPI node of the controller, or computed.
 */

#ifndef __DESIGNWARE_I2C_TIMING_H__
#define __DESIGNWARE_I2C_TIMING_H__

#include <os/osdefs.h>

/**
 * @brief The speeds of the bus that the driver knows.
 */
enum DesignwareSpeed {
    // 100 kHz.
    DESIGNWARE_SPEED_STANDARD,
    // 400 kHz.
    DESIGNWARE_SPEED_FAST
};

/**
 * @brief Where the counts of a timing come from.
 */
enum DesignwareTimingSource {
    DESIGNWARE_TIMING_COMPUTED,
    // FMCN or SSCN of the ACPI node.
    DESIGNWARE_TIMING_FIRMWARE
};

/**
 * @brief The timing for one speed, in cycles of the source clock. High and Low are how
 * long the clock line is high and low. Hold is the value of DW_HOLD, for how long the data
 * line stays after the clock falls. Source tells where High and Low come from.
 */
typedef struct DesignwareTiming {
    enum DesignwareSpeed        Speed;
    enum DesignwareTimingSource Source;
    uint32_t                    High;
    uint32_t                    Low;
    uint32_t                    Hold;
} DesignwareTiming_t;

/**
 * @brief The speed of the bus in Hz.
 */
__EXTERN uint32_t
DesignwareSpeedHz(
    _In_ enum DesignwareSpeed speed);

/**
 * @brief The name of the method that gives the timing for a speed.
 */
__EXTERN const char*
DesignwareSpeedMethod(
    _In_ enum DesignwareSpeed speed);

/**
 * @brief Compute the timing for a speed from the source clock of the chipset.
 */
__EXTERN void
DesignwareTimingCompute(
    _In_  enum DesignwareSpeed speed,
    _Out_ DesignwareTiming_t*  timing);

/**
 * @brief Give the timing for a speed. The driver evaluates FMCN (400 kHz) or SSCN (100
 * kHz) of the controller's ACPI node. It is a package of three integers: high, low and
 * hold. A value of 0 is computed. So is everything when the node has no such method, when
 * the method fails, or when a value does not fit its register. A method that is there but
 * can't be used gives one debug line. May wait up to the deadline of an evaluation (5
 * seconds).
 *
 * @param deviceId Device of the controller.
 * @param name     Its name, for the log.
 * @param speed    The speed of the bus.
 * @param timing   Receives the timing.
 * @return OS_EOK, or OS_EOOM.
 */
__EXTERN oserr_t
DesignwareTimingQuery(
    _In_  uuid_t               deviceId,
    _In_  const char*          name,
    _In_  enum DesignwareSpeed speed,
    _Out_ DesignwareTiming_t*  timing);

#endif //!__DESIGNWARE_I2C_TIMING_H__
