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
 * Turns what the network configuration service says about an interface into
 * the text that ifconfig prints.
 */

#ifndef __IFCONFIG_FORMAT_H__
#define __IFCONFIG_FORMAT_H__

#include <stddef.h>

#include <sys_netconfig_service.h>

// Room for the text of one interface with every address filled in.
#define IFCONFIG_TEXT_SIZE 1024

/**
 * @brief Writes the text block of one interface, with a newline after each
 * line and a zero at the end.
 *
 * @param info     The interface, as the service returned it.
 * @param text     Receives the text.
 * @param capacity The size of text in bytes. IFCONFIG_TEXT_SIZE is enough.
 * @return 0, or -1 if the text did not fit. text then holds what did fit.
 */
int
IfconfigFormatInterface(
    _In_  const struct sys_netif_info* info,
    _Out_ char*                        text,
    _In_  size_t                       capacity);

#endif //!__IFCONFIG_FORMAT_H__
