/**
 * Copyright 2017, Philip Meulengracht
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
 *
 * High Performance Event Timer (HPET) Driver
 *  - Contains the implementation of the HPET driver for mollenos
 */
#ifndef _HPET_H_
#define _HPET_H_

#include <os/osdefs.h>

/**
 * @brief Initializes the HPET if present. This requires the presence of ACPI tables.
 */
KERNELAPI void KERNELABI HPETInitialize(void);

/**
 * @brief Detects whether or not the HPET is present.
 * @return True if present, otherwise false.
 */
KERNELAPI bool KERNELABI HPETIsPresent(void);

/**
 * @brief Returns whether or not the hpet is configured to use legacy routings.
 * @return True if the HPET has legacy routings
 */
KERNELAPI bool KERNELABI HPETIsEmulatingLegacyController(void);

/**
 * @brief Starts a comparator. It fires for the first time after one period of the
 * requested frequency. The main counter stops for a moment while this is set up.
 *
 * Without a legacy line, the comparator gets an MSI if it supports one, or else a
 * line from its interrupt map. The first such start registers that interrupt, and every
 * later one uses it again.
 *
 * With a legacy line, the comparator raises that line and never sends an MSI, also when
 * it supports one. This holds for this start only. A registered interrupt stays
 * registered for the next start without a legacy line.
 *
 * A comparator that already runs can be started again without a stop. Nothing of the
 * earlier start is kept.
 *
 * @param[In] index     The comparator to start. Must be below the number of timers
 *                      in the HPET.
 * @param[In] frequency How often the comparator fires, in Hz. Must not be 0. A period
 *                      below the minimum tick of the HPET is raised to that minimum.
 * @param[In] periodic  Non-zero to fire again after every period. A comparator without
 *                      support for this fires once.
 * @param[In] legacyIrq The line that legacy routing gives the comparator, or
 *                      INTERRUPT_NONE to use an interrupt registered for it.
 * @return OS_EOK on success, or OS_EUNKNOWN if the interrupt could not be registered.
 *         No HPET register is written then, and a comparator that already ran keeps
 *         running as before.
 */
KERNELAPI oserr_t KERNELABI
HPETComparatorStart(
    _In_ int      index,
    _In_ uint64_t frequency,
    _In_ int      periodic,
    _In_ int      legacyIrq);

/**
 * @brief Stops a comparator. One that was never started can be stopped too.
 *
 * An interrupt that was registered for the comparator stays registered, and the next
 * start without a legacy line uses it again.
 *
 * @param[In] index The comparator to stop. Must be below the number of timers in the HPET.
 * @return OS_EOK. Stopping a comparator does not fail today.
 */
KERNELAPI oserr_t KERNELABI
HPETComparatorStop(
        _In_ int index);

#endif //!_HPET_H_
