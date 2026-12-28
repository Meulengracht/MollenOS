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
 */

#ifndef __VALI_ARM64_GIC_ITS_H__
#define __VALI_ARM64_GIC_ITS_H__

#include <os/osdefs.h>

/**
 * @brief Create a record for every ITS in the MADT, and bring each unit up
 * when LPIs are on.
 *
 * Called once on the boot CPU after the GICv3 backend has turned LPIs on for
 * the boot CPU and before any secondary CPU starts. Unusable units stay
 * failed rather than halting boot.
 *
 * @return OS_EOK when the records exist, or OS_EOOM if allocating the records failed.
 */
__EXTERN oserr_t
Arm64ItsInitialize(void);

/**
 * @brief Registers the calls that give each PCI function a message controller
 * of its own (InterruptPciMessageOperations in interrupts/controller.h).
 *
 * Only in builds with ACPI, as the route from a PCI function to its ITS comes
 * from the IORT table. Called once on the boot CPU after Arm64ItsInitialize,
 * also when no unit is ready. The calls then answer that a function has no
 * controller of its own.
 *
 * @return OS_EOK, or the error of InterruptPciMessageRegisterOperations.
 */
__EXTERN oserr_t
Arm64ItsPciInitialize(void);

#endif //!__VALI_ARM64_GIC_ITS_H__
