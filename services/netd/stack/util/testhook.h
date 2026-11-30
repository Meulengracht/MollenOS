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
 * Pause points for host tests.
 *
 * Some thread orders are too rare to hit by chance, so a host test stops a
 * thread at a chosen place to force one. Such a place is a pause hook: a
 * pointer to a function without arguments, which the test sets and clears.
 * NET_TEST_HOOK runs the hook if it is set.
 *
 * Hooks exist only when NET_CORE_TEST_HOOKS is defined, which only the host
 * tests do. Without it NET_TEST_HOOK compiles to nothing. Each hook variable
 * is declared in the private header of its directory, under the same macro.
 */

#ifndef __NETD_UTIL_TESTHOOK_H__
#define __NETD_UTIL_TESTHOOK_H__

#include <stddef.h>

#ifdef NET_CORE_TEST_HOOKS
#define NET_TEST_HOOK(hook) do { if ((hook) != NULL) { (hook)(); } } while (0)
#else
#define NET_TEST_HOOK(hook) ((void)0)
#endif

#endif //!__NETD_UTIL_TESTHOOK_H__
