/**
 * Copyright 2011, Philip Meulengracht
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
 * OS Interface
 * - This header describes the os-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __MOLLENOS_H__
#define __MOLLENOS_H__

#include <os/osdefs.h>
#include <os/types/query.h>

/* Cache Type Definitions
 * Flags that can be used when requesting a flush of one of the hardware caches */
#define CACHE_INSTRUCTION   1
#define CACHE_MEMORY        2

_CODE_BEGIN

/**
 * @brief Converts an OS error code to its errno value without modifying errno.
 * @param code OS error code to convert.
 * @return The corresponding errno value, or EINVAL if code is out of range.
 */
CRTDECL(int,
OsErrToErrNoCode(
        _In_ oserr_t code));

/**
 * @brief Converts an OS error code to its errno value and stores it in errno.
 * @param code OS error code to convert.
 * @return 0 if code is OS_EOK, or -1 otherwise.
 */
CRTDECL(int,
OsErrToErrNo(
        _In_ oserr_t code));

/**
 * @brief Query system information.
 * @param request System information query to perform.
 * @param buffer Buffer that receives the query result.
 * @param maxSize Size of buffer in bytes.
 * @param bytesQueriedOut Receives the number of bytes written or required.
 * @return OS_EOK on success; otherwise, an error code.
 */
CRTDECL(oserr_t,
OSSystemQuery(
        _In_ enum OSSystemQueryRequest request,
        _In_ void*                     buffer,
        _In_ size_t                    maxSize,
        _In_ size_t*                   bytesQueriedOut));

/**
 * @brief Flushes a range of hardware cache lines.
 *
 * A program that writes code into its own memory must call this with
 * CACHE_INSTRUCTION before it runs the code. Otherwise the CPU may run what the
 * memory held before. The whole range must be mapped memory of the calling
 * process that is in use: a page that was reserved but never touched makes the
 * call fail. The range can cover several mappings that lie next to each other.
 * Nothing is flushed when the call fails.
 *
 * @param Cache Cache class to flush, such as CACHE_INSTRUCTION or CACHE_MEMORY.
 * @param Start Start address of the range to flush.
 * @param Length Length of the range in bytes. Must not be zero for CACHE_INSTRUCTION.
 * @return OS_EOK on success; otherwise, an error code.
 */
CRTDECL(oserr_t,
FlushHardwareCache(
        _In_ int    Cache,
        _In_ void*  Start,
        _In_ size_t Length));

_CODE_END
#endif //!__MOLLENOS_H__
