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
 * The DMA route of a device of the ACPI device bus (stage B3 of
 * docs/acpi-device-bus-design.md). See dma.h.
 *
 * The checks, in order:
 *   1. A kernel-managed device gets no DMA. No driver gets it (D26).
 *   2. _CCA that failed or is not 0 or 1: no DMA.
 *   3. _DMA on the device or a device above it: no DMA. It restricts the
 *      addresses a device may use, which the bus does not support.
 *   4. No _CCA where the architecture requires it (AArch64): no DMA (D21).
 *      On x86 a device without _CCA is coherent.
 *   5. FirmwareDmaQuery with the device's path. The kernel answers from the
 *      firmware tables (on AArch64 the IORT, and the state an MMU-500 that
 *      Vali does not start was left in, D20). No route: no DMA.
 *   6. _CCA must agree with the coherency of the tables (D11).
 * The answer is direct or translated DMA up to the limit of the tables.
 */

#include <bus/acpi/dma.h>
#include <ddk/firmware/firmware.h>
#include <os/syslog.h>
#include <os/types/acpi_pci.h>
#include <string.h>

// Arm requires _CCA on every device that does DMA, and a device without one
// gets none. x86 keeps device DMA coherent, so a missing _CCA means coherent
// there. Linux has the same rule: CONFIG_ACPI_CCA_REQUIRED, which arm64
// selects (acpi_init_coherency in drivers/acpi/scan.c).
#if defined(__aarch64__)
#define __CCA_REQUIRED 1
#else
#define __CCA_REQUIRED 0
#endif

static const char* const g_routeNames[AcpiBusDmaRouteCount] = {
    [AcpiBusDmaNotResolved]       = "not resolved",
    [AcpiBusDmaDirect]            = "direct",
    [AcpiBusDmaKernelManaged]     = "kernel managed",
    [AcpiBusDmaBadCoherency]      = "bad _CCA",
    [AcpiBusDmaRangesObject]      = "_DMA",
    [AcpiBusDmaNoCoherency]       = "no _CCA",
    [AcpiBusDmaPathTooLong]       = "path too long",
    [AcpiBusDmaQueryFailed]       = "query failed",
    [AcpiBusDmaNotNamed]          = "not in the tables",
    [AcpiBusDmaRefused]           = "refused by the tables",
    [AcpiBusDmaTranslated]        = "translated",
    [AcpiBusDmaBadAnswer]         = "bad answer",
    [AcpiBusDmaCoherencyConflict] = "_CCA conflict"
};

const char*
AcpiBusDmaRouteName(
    _In_ enum AcpiBusDmaRoute route)
{
    if ((unsigned int)route >= AcpiBusDmaRouteCount) {
        return "unknown";
    }
    return g_routeNames[route];
}

// Asks the kernel about the device and checks the form of the answer. Sets
// dma->Route to a reason when there is no direct route, and leaves it at
// AcpiBusDmaDirect otherwise, with the limit and the table coherency.
static void
__QueryTables(
    _In_    const struct AcpiNode* node,
    _InOut_ struct AcpiBusDma*     dma,
    _Out_   uint32_t*              tableCoherentOut)
{
    OSFirmwareDmaQuery_t query = { 0 };
    OSFirmwareDmaRoute_t route = { 0 };
    size_t               length = strlen(node->Description.Path);
    oserr_t              status;

    if (length >= sizeof(query.Path)) {
        dma->Route = AcpiBusDmaPathTooLong;
        return;
    }

    query.Kind = OSFIRMWAREDMA_ACPI_PATH;
    memcpy(query.Path, node->Description.Path, length + 1);
    status = FirmwareDmaQuery(&query, &route);
    if (status != OS_EOK) {
        ERROR("acpi: FirmwareDmaQuery for %s failed (%u), the device gets no DMA",
              node->Description.Path, status);
        dma->Route = AcpiBusDmaQueryFailed;
        dma->Status = status;
        return;
    }

    if (route.Status == OS_ENOENT) {
        dma->Route = AcpiBusDmaNotNamed;
        return;
    }
    if (route.Status != OS_EOK) {
        dma->Route = AcpiBusDmaRefused;
        dma->Status = OSERR_VALID(route.Status) ? (oserr_t)route.Status : OS_EUNKNOWN;
        return;
    }

    // A route must be direct or translated, with a limit, and say 0 or 1 for
    // the coherency. Anything else means the kernel and deviced disagree about
    // the layout, so no DMA is the only safe answer.
    if ((route.Flags != ACPI_PCI_DMA_DIRECT && route.Flags != ACPI_PCI_DMA_TRANSLATED) ||
        route.AddressLimit == 0 || route.TableCoherent > 1) {
        ERROR("acpi: FirmwareDmaQuery for %s answered flags 0x%x, limit 0x%llx, coherency %u, "
              "the device gets no DMA", node->Description.Path, route.Flags,
              (unsigned long long)route.AddressLimit, route.TableCoherent);
        dma->Route = AcpiBusDmaBadAnswer;
        return;
    }

    dma->Route = route.Flags == ACPI_PCI_DMA_TRANSLATED ?
                 AcpiBusDmaTranslated : AcpiBusDmaDirect;
    dma->AddressLimit = route.AddressLimit;
    *tableCoherentOut = route.TableCoherent;
}

void
AcpiBusDmaResolve(
    _In_  const struct AcpiNode* node,
    _Out_ struct AcpiBusDma*     dmaOut)
{
    struct AcpiBusDma dma = { .Route = AcpiBusDmaDirect, .Status = OS_EOK };
    uint32_t          tableCoherent = 0;
    uint32_t          coherent;

    // The AML rules come first, so a device that can't get DMA anyway does
    // not make the kernel look at the firmware tables or an IOMMU unit.
    if (node->Role == AcpiNodeKernelManaged) {
        dma.Route = AcpiBusDmaKernelManaged;
    } else if (node->Coherency == AcpiCoherencyInvalid) {
        dma.Route = AcpiBusDmaBadCoherency;
    } else if (node->HasDmaObject) {
        WARNING("acpi: %s or a device above it has _DMA, which is not supported, the device gets no DMA",
                node->Description.Path);
        dma.Route = AcpiBusDmaRangesObject;
    } else if (node->Coherency == AcpiCoherencyMissing && __CCA_REQUIRED) {
        dma.Route = AcpiBusDmaNoCoherency;
    } else {
        __QueryTables(node, &dma, &tableCoherent);
    }

    if (dma.Route != AcpiBusDmaDirect && dma.Route != AcpiBusDmaTranslated) {
        *dmaOut = dma;
        return;
    }

    // Without _CCA (x86 only, see above) the tables decide.
    if (node->Coherency == AcpiCoherencyMissing) {
        coherent = tableCoherent;
    } else {
        coherent = node->Coherency == AcpiCoherencyCoherent ? 1U : 0U;
    }
    if (coherent != tableCoherent) {
        WARNING("acpi: %s has _CCA %u but the firmware tables say coherency %u, the device gets no DMA",
                node->Description.Path, coherent, tableCoherent);
        dma.Route = AcpiBusDmaCoherencyConflict;
        dma.AddressLimit = 0;
        *dmaOut = dma;
        return;
    }

    dma.CachePolicy = coherent != 0 ? DmDmaCacheCoherent : DmDmaCacheNonCoherent;
    *dmaOut = dma;
}

oserr_t
AcpiBusDmaDescribe(
    _In_  const struct AcpiBusDma* dma,
    _In_  uuid_t                   hostId,
    _In_  const char*              path,
    _Out_ DmDmaDescription_t*      description)
{
    DmDmaDescription_t result = { 0 };

    if (dma->Route == AcpiBusDmaTranslated) {
        size_t length;

        if (path == NULL || path[0] != '\\') {
            return OS_EINVALPARAMS;
        }
        length = strlen(path);
        if (length == 0 || length >= sizeof(result.AcpiPath)) {
            return OS_EINVALPARAMS;
        }

        result.HostId = hostId;
        result.RouteKind = DmDmaRouteKindTranslated;
        result.RequesterKind = DmDmaRequesterAcpi;
        result.AddressLimit = dma->AddressLimit;
        result.CachePolicy = dma->CachePolicy;
        memcpy(result.AcpiPath, path, length + 1);
        *description = result;
        return OS_EOK;
    }

    if (dma->Route != AcpiBusDmaDirect) {
        return OS_ENOTSUPPORTED;
    }

    // Device addresses are physical addresses, from 0 up to the limit. The
    // length of the whole 64-bit range does not fit in a uint64_t, so it
    // leaves out the last byte, as the PCI bus does.
    result.HostId = hostId;
    result.RouteKind = DmDmaRouteKindDirect;
    result.AddressLimit = dma->AddressLimit;
    result.CachePolicy = dma->CachePolicy;
    result.Map.Count = 1;
    result.Map.Ranges[0].DeviceBase = 0;
    result.Map.Ranges[0].PhysicalBase = 0;
    result.Map.Ranges[0].Length = dma->AddressLimit == UINT64_MAX ? UINT64_MAX : dma->AddressLimit + 1;
    *description = result;
    return OS_EOK;
}
