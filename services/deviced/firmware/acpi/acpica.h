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
 * The ACPICA headers as deviced includes them. Every deviced file that calls
 * ACPICA includes this header instead of <acpi.h>.
 *
 * deviced runs the one AML interpreter of the system. The kernel never runs
 * AML (kernel/include/acpi_no_aml.h).
 */

#ifndef __FIRMWARE_ACPI_ACPICA_H__
#define __FIRMWARE_ACPI_ACPICA_H__

#include <acpi.h>
#include <acvaliu.h>

#endif //!__FIRMWARE_ACPI_ACPICA_H__
