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
 * Driver DMA context lifecycle and properties.
 */

#ifndef __DDK_DMA_CONTEXT_H__
#define __DDK_DMA_CONTEXT_H__

#include <ddk/ddkdefs.h>
#include <os/types/dma.h>

_CODE_BEGIN

typedef struct DMAContext DMAContext_t;

// DMA_CONTEXT_* flags returned by DMAContextGetFlags.
// TRANSLATED: The device's DMA goes through an IOMMU. The device addresses of
// buffers and mappings are then not CPU physical addresses, and a device that
// ignores the platform's DMA setup would write to the wrong memory.
#define DMA_CONTEXT_TRANSLATED 0x1U

/**
 * @brief Gets a binding for the assigned controller and opens a DMA context for it.
 * A binding is the permission, issued by the device service, to do DMA for one
 * device. The DMA context is what the driver passes to every allocation and mapping
 * call. It lives in this process and cannot be sent to another process.
 *
 * This call does not enable the hardware. The kernel works out the device address
 * ranges and cache policy from the attachment registered for the device.
 * addressLimit can only lower the limit. Device addresses may differ from CPU
 * physical addresses.
 *
 * @param device Identity of the registered controller assigned to this driver.
 * @param addressLimit Highest device address the controller can use (inclusive).
 * Use UINT64_MAX when the controller has no limit of its own.
 * @param contextOut Must point to a NULL pointer. If the reply from the device
 * service is lost or a cleanup step fails, a context that only exists for cleanup
 * can be returned together with an error. Always close a non-NULL context. Such a
 * context refuses allocation and mapping, and only DMAClose can be called on it.
 * @return OS_EOK, OS_EBUSY if the device already has a context in this process, or
 * the error from the device service or the kernel. OS_EPROTOCOL means the request
 * to the device service has an unknown outcome.
 */
DDKDECL(oserr_t,
DMAOpen(
    _In_    uuid_t         device,
    _In_    uint64_t       addressLimit,
    _InOut_ DMAContext_t** contextOut));

/**
 * @brief Releases a context. All buffers and mappings made from it must be released
 * first. Calls must be serialized with creation and with other close calls. If
 * live buffers or mappings remain, the call returns OS_EBUSY and the context stays
 * usable. Once teardown has started, creating buffers and mappings is refused.
 * If the close fails, call it again with the same slot. Steps that already
 * succeeded are not repeated.
 *
 * A normal close does not contact the device service. If the reply to the binding
 * request was lost during DMAOpen, close sends that request again to find out what
 * happened. If that cannot be resolved, for example because the device was revoked,
 * the cleanup context stays until the process exits. Closing never stops the
 * hardware, and a leftover cleanup context is not proof that it has stopped.
 *
 * @param context Slot that is cleared on success. NULL or an empty slot does
 * nothing.
 * @return OS_EOK, OS_EBUSY while buffers or mappings remain, or a cleanup or
 * transport error.
 */
DDKDECL(oserr_t,
DMAClose(
    _InOut_ DMAContext_t** context));

/**
 * @brief Reports properties of an open DMA context. The device service decides
 * them when DMAOpen asks for the binding, and they stay the same for the life
 * of the context.
 *
 * @param context Open context returned by DMAOpen. Must be serialized against
 * DMAClose. A context that only exists for cleanup is refused.
 * @param flagsOut Receives the DMA_CONTEXT_* flags. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL argument or a cleanup-only context.
 */
DDKDECL(oserr_t,
DMAContextGetFlags(
    _In_  DMAContext_t* context,
    _Out_ uint32_t*     flagsOut));

_CODE_END
#endif //!__DDK_DMA_CONTEXT_H__
