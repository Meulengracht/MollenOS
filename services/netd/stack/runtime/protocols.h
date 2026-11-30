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
 * The protocol modules of the stack: ARP, IPv4 and ICMP (see ipv4/). This file
 * is the one place that says which modules a stack has and with which limits.
 *
 * Each module adds itself to the stack through the module interface (see
 * core/module.h). The stack then calls the modules, and frees them when it is
 * destroyed, so nothing here has to be kept or undone.
 */

#ifndef __NETD_RUNTIME_PROTOCOLS_H__
#define __NETD_RUNTIME_PROTOCOLS_H__

#include "../core/core.h"
#include "../ipv4/arp.h"
#include "../ipv4/icmp.h"
#include "../ipv4/ipv4.h"

/**
 * @brief The modules that NetProtocolsAdd added, for statistics and tests. The
 * stack frees them, so the pointers are valid until the stack is destroyed.
 */
typedef struct NetProtocolModules {
    NetArp_t*  Arp;
    NetIpv4_t* Ipv4;
    NetIcmp_t* Icmp;
} NetProtocolModules_t;

/**
 * @brief Adds the protocol modules to a stack. Call it once, after
 * NetCoreCreate and before the worker starts.
 *
 * @param modulesOut Optional. Receives the modules.
 * @return OS_EOK, or the error of the module that could not be added. After an
 *         error the stack must be destroyed, since it holds the modules that
 *         were added before the failure.
 */
__EXTERN oserr_t
NetProtocolsAdd(
    _In_  NetCore_t*            core,
    _Out_ NetProtocolModules_t* modulesOut);

#endif //!__NETD_RUNTIME_PROTOCOLS_H__
