/**
 * Copyright 2021, Philip Meulengracht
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
 * The scan of the ramdisk for driver manifests (initrd.c). Used inside core
 * only.
 */

#ifndef __DEVICED_CORE_INITRD_H__
#define __DEVICED_CORE_INITRD_H__

#include <os/osdefs.h>

/**
 * @brief Maps the ramdisk and adds every driver manifest found in it to the
 * list of drivers (DmDriverAdd). A module whose manifest cannot be read or
 * added is logged and skipped, and the scan continues with the next module.
 * Runs as a job that DmDriversInitialize queues.
 */
__EXTERN void
DmRamdiskDiscover(void);

#endif //!__DEVICED_CORE_INITRD_H__
