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
 */

#ifndef __FIRMWARE_RP1_H__
#define __FIRMWARE_RP1_H__

#include <firmware/bindings/pci.h>
#include <dma-types.h>

#define FDT_RP1_MAX_REGISTERS   8
#define FDT_RP1_MAX_INTERRUPTS  8
#define FDT_RP1_INTERRUPT_COUNT 61

struct FdtRp1Range {
    uint64_t Base;
    uint64_t Length;
};

struct FdtRp1Interrupt {
    uint32_t Controller;
    uint32_t Number;
    // 1: signal changes from low to high; 4: signal stays high
    uint32_t Type;
};

struct FdtRp1Device {
    const char*            Name;
    const char*            Compatible;
    uint32_t               CompatibleLength;
    uint32_t               NodeOffset;
    uint32_t               Controller;
    struct FdtRp1Range     Registers[FDT_RP1_MAX_REGISTERS];
    uint32_t               RegisterCount;
    struct FdtRp1Interrupt Interrupts[FDT_RP1_MAX_INTERRUPTS];
    uint32_t               InterruptCount;
};

/**
 * @brief Process a temporary description of an enabled RP1 child.
 *
 * @param device Description valid for this call. Its strings remain valid while
 *               the original firmware tree stays mapped and unchanged.
 * @param context Caller data passed to FdtEnumerateRp1Children.
 */
typedef void (*FdtRp1DeviceFn)(
    _In_ const struct FdtRp1Device* device,
    _In_ void*                      context);

/**
 * @brief Find devices directly attached to the RP1 controller under this host.
 *
 * Checks the RP1 bus node and the controller's firmware ID before calling
 * callback, so a bus that cannot be used gives no child at all. Disabled nodes
 * are skipped. A child whose resources are malformed or unsupported is left out
 * with one error line, and the others are handed out.
 *
 * @param host PCI host whose RP1 controller should be examined.
 * @param ranges CPU physical memory ranges assigned to this RP1 endpoint by
 *               the bus owner. Firmware descriptions alone do not assign memory.
 *               Together they must cover the "ranges" of the RP1 bus, or no
 *               child is handed out. A child is left out unless every
 *               register range of it fits inside one of them.
 * @param rangeCount Number of entries in ranges; zero permits NULL.
 * @param callback Called with each device's temporary description; copy it if
 *                 needed later. Keep host->Tree alive while using its strings.
 * @param context Caller data passed to callback.
 * @return OS_EOK on success, OS_ENOENT if no RP1 controller is described, or
 *         an error for an invalid, ambiguous or unsupported bus description.
 */
__EXTERN oserr_t
FdtEnumerateRp1Children(
    _In_ const struct FdtPciHost*  host,
    _In_ const struct FdtRp1Range* ranges,
    _In_ uint32_t                  rangeCount,
    _In_ FdtRp1DeviceFn            callback,
    _In_ void*                     context);

/**
 * @brief Combine an RP1 peripheral's bus windows with a supplied PCI-to-RAM map.
 *
 * RP1 is the I/O hub connected over PCIe on Raspberry Pi 5. This applies RP1's
 * own dma-ranges to the PCI-to-RAM ranges supplied in @p parent, which gives
 * the RAM the peripheral can reach. The bus code passes the windows that are
 * programmed into the PCI host controller. FdtPciDmaMap gives the windows the
 * firmware describes. Does not inspect or change live hardware, allocate
 * buffers, or set cache policies.
 *
 * @param host      PCI host record used only to locate the RP1 node in the tree.
 * @param childNode Node offset of an enabled RP1 peripheral.
 * @param parent    PCI-to-RAM ranges active on the parent PCI host.
 * @param map       Receives the sorted child-to-RAM map on success. May point
 *                  to the same struct as @p parent. Unchanged on error. Gaps,
 *                  peer PCI windows, and MSI write targets are excluded.
 * @return OS_EOK on success, OS_ENOENT if the child is missing/disabled or no
 *         RAM is reachable, OS_EINVALPARAMS for malformed descriptions or a
 *         missing argument, or OS_ENOTSUPPORTED for missing dma-ranges, IOMMU
 *         paths, or full maps.
 */
__EXTERN oserr_t
FdtComposeRp1Dma(
    _In_  const struct FdtPciHost* host,
    _In_  uint32_t                 childNode,
    _In_  const FdtDmaMap_t*       parent,
    _Out_ FdtDmaMap_t*             map);

#endif //!__FIRMWARE_RP1_H__
