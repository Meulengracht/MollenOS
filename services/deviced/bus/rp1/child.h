/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

#ifndef __DEVICED_RP1_CHILD_H__
#define __DEVICED_RP1_CHILD_H__

#include <device-bus.h>

// The device operations of every RP1 child device. The context of a
// registration that uses them is the child's struct Rp1Child.
extern const DmDeviceBusOperations_t g_rp1ChildBusOperations;

#endif //!__DEVICED_RP1_CHILD_H__
