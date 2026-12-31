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
 * The DMA description of a device of the ACPI device bus (stage B3 of
 * docs/acpi-device-bus-design.md, D20 and D21). bus.c works out the answer
 * of every published device once, after publication and before binding, and
 * keeps it in the device's context. DescribeDma and PrepareDma copy it.
 *
 * The answer combines what AML says (_CCA and _DMA, read by the walk in
 * firmware/acpi/devices.c) with what the kernel says from the firmware
 * tables (FirmwareDmaQuery with the device's path). Supported routes are
 * direct DMA (one range from address 0 up to the limit of the tables) and
 * translated DMA through an IOMMU unit started by the kernel, both with the
 * cache policy of _CCA.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __DEVICED_BUS_ACPI_DMA_H__
#define __DEVICED_BUS_ACPI_DMA_H__

#include <dma-types.h>
#include <firmware/acpi/devices.h>
#include <os/osdefs.h>

/**
 * The DMA route of one device: direct, or the reason it has none. The
 * reasons are in the order the checks run.
 */
enum AcpiBusDmaRoute {
    // The route was not worked out. The zero value, so a device whose
    // context was only zeroed never gets DMA.
    AcpiBusDmaNotResolved = 0,
    // Direct DMA up to AddressLimit, with CachePolicy.
    AcpiBusDmaDirect,
    // The kernel drives the device, and no driver gets it (D26).
    AcpiBusDmaKernelManaged,
    // _CCA failed, or is not 0 or 1.
    AcpiBusDmaBadCoherency,
    // The device or a device above it has _DMA, which the bus does not
    // support.
    AcpiBusDmaRangesObject,
    // No _CCA on an architecture that requires it (AArch64, D21).
    AcpiBusDmaNoCoherency,
    // The path does not fit the query (OSFIRMWAREDMA_PATH_LENGTH).
    AcpiBusDmaPathTooLong,
    // The FirmwareDmaQuery call itself failed.
    AcpiBusDmaQueryFailed,
    // The firmware tables do not name the device (OS_ENOENT from the
    // kernel). On AArch64 that means the IORT has no named component for it.
    AcpiBusDmaNotNamed,
    // The firmware tables give no usable route. Status holds the kernel's
    // reason, and the kernel logged the details.
    AcpiBusDmaRefused,
    // The tables say the DMA passes an IOMMU unit that the kernel starts.
    AcpiBusDmaTranslated,
    // The kernel answered flags or a limit that make no sense.
    AcpiBusDmaBadAnswer,
    // _CCA and the coherency of the tables (the IORT's CCA) disagree. The
    // device could see stale cache lines, so it gets no DMA.
    AcpiBusDmaCoherencyConflict,
    // Not a reason: the number of values above.
    AcpiBusDmaRouteCount
};

/**
 * @brief The DMA answer of one device. AddressLimit (inclusive) and
 * CachePolicy are set for AcpiBusDmaDirect and AcpiBusDmaTranslated. Status is
 * the error of the kernel for AcpiBusDmaQueryFailed and AcpiBusDmaRefused,
 * OS_EOK otherwise.
 */
struct AcpiBusDma {
    enum AcpiBusDmaRoute  Route;
    oserr_t               Status;
    uint64_t              AddressLimit;
    enum DmDmaCachePolicy CachePolicy;
};

/**
 * @brief Works out the DMA route of one device. Asks the kernel once
 * (FirmwareDmaQuery) unless an AML rule already refuses the device. Logs a
 * warning for a failed query and for a _CCA that disagrees with the tables.
 *
 * @param node   The device in the list of the walk.
 * @param dmaOut Receives the answer. Always written.
 */
__EXTERN void
AcpiBusDmaResolve(
    _In_  const struct AcpiNode* node,
    _Out_ struct AcpiBusDma*     dmaOut);

/**
 * @brief The text the log uses for a route: "direct", or the reason there is
 * none ("no _CCA", ...).
 *
 * @param route The route.
 * @return Static text. "unknown" for a value outside the enum.
 */
__EXTERN const char*
AcpiBusDmaRouteName(
    _In_ enum AcpiBusDmaRoute route);

/**
 * @brief Builds the DMA description the device manager registers for a
 * direct or translated route.
 *
 * For AcpiBusDmaDirect, sets one identity range from 0 to AddressLimit, the
 * cache policy, and hostId. For AcpiBusDmaTranslated, sets
 * DmDmaRouteKindTranslated with DmDmaRequesterAcpi and copies path into
 * AcpiPath.
 *
 * @param dma         The answer of AcpiBusDmaResolve.
 * @param hostId      The device ID of the DMA host, which is the device itself.
 * @param path        Normalized absolute ACPI path of the device.
 * @param description Receives the description on success.
 * @return OS_EOK, OS_EINVALPARAMS for invalid translated path, or
 *         OS_ENOTSUPPORTED when the route is neither direct nor translated.
 */
__EXTERN oserr_t
AcpiBusDmaDescribe(
    _In_  const struct AcpiBusDma* dma,
    _In_  uuid_t                   hostId,
    _In_  const char*              path,
    _Out_ DmDmaDescription_t*      description);

#endif //!__DEVICED_BUS_ACPI_DMA_H__
