/**
 * Copyright 2022, Philip Meulengracht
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

#ifndef __SERVED_INSTALL_H__
#define __SERVED_INSTALL_H__

#include <os/osdefs.h>

/**
 * @brief The job that installs any applications upon system install. This will only run if
 * the path /data/setup exists, and will install all applications shipped with the OS.
 * An application that cannot be installed is logged and skipped.
 * @return OS_EOK when every entry of /data/setup was handled or there is none, or OS_EUNKNOWN
 *         when the directory could not be read to its end. /data/setup is then kept.
 */
extern oserr_t InstallBundledApplications(void);

#endif //!__SERVED_INSTALL_H__
