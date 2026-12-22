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
 */

#ifndef __FIRMWARE_ACPI_ACPICA_H__
#define __FIRMWARE_ACPI_ACPICA_H__

#include <acpi.h>
#include <acvaliu.h>

// Stack of the two jobs that run ACPICA code: the AML thread (namespace.c)
// and the SCI job (sci.c), which runs ACPICA's SCI handler. A job stack has
// no guard page, so a call chain that needs more than the stack overwrites
// the memory below it without any error. The default job stack is 16 KiB.
// The interpreter nests several frames for every method call and every
// nested object it parses, and AML can call methods many levels deep, so
// both jobs get the stack that the startup job of deviced gets (main.c).
#define ACPI_JOB_STACK_BYTES (64U * 1024U)

#endif //!__FIRMWARE_ACPI_ACPICA_H__
