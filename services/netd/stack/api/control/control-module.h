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
 *
 * The control module: the side the stack sees. The runtime adds it with
 * NetControlAdd and hands it to its user, which only uses control.h.
 *
 * The module is a protocol module (core/module.h) that receives no frames. It
 * passes interface events, its own expired timers and the start of the
 * shutdown to the hooks of its user, and it holds nothing, so it is always
 * idle. Modules quiesce in the order they were added. Adding the control
 * module after UDP makes UDP refuse new sockets before the user closes its
 * own in the Quiesce hook.
 */

#ifndef __NETD_CONTROL_CONTROL_MODULE_H__
#define __NETD_CONTROL_CONTROL_MODULE_H__

#include "control.h"

/**
 * @brief Creates the control module and adds it to the stack. It has no hooks
 * until its user calls NetControlSetHooks, and it ignores every interface
 * event until then. Call it like NetCoreAddModule, before the worker starts.
 *
 * @param services   What the stack offers (see NetCoreGetServices).
 * @param controlOut Receives the module. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_EOOM, or the
 *         error of AddModule. After an error the stack must be destroyed.
 */
__EXTERN oserr_t
NetControlAdd(
    _In_  const NetModuleServices_t* services,
    _Out_ NetControl_t**             controlOut);

#endif //!__NETD_CONTROL_CONTROL_MODULE_H__
