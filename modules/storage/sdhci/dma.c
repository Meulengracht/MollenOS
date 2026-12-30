/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * SDHCI engine, the DMA context, the ADMA2 descriptor table and the control
 * buffer of one controller, and their release at teardown. See dma.h.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID and the step that failed. Callers propagate the error without logging it
 * again.
 */

#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <string.h>

#include "adma.h"
#include "controller.h"
#include "dma.h"

static oserr_t
__OpenDma(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // A failed open can still return a context that exists only for cleanup.
    // It stays in Dma.Context, and teardown closes it like any other.
    status = DMAOpen(controller->Device->Id, controller->Dma.AddressLimit, &controller->Dma.Context);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: opening the DMA context (limit 0x%llx) failed: %u%s",
            controller->Device->Id, (unsigned long long)controller->Dma.AddressLimit, status,
            controller->Dma.Context != NULL ? ", cleanup context kept" : "");
        return status;
    }
    return OS_EOK;
}

static oserr_t
__CheckAllocation(
    _In_  SDHCIController_t*       controller,
    _In_  const struct DMABuffer*  buffer,
    _In_  const char*              name,
    _In_  size_t                   minimumSize,
    _Out_ uint64_t*                deviceAddressOut)
{
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    size_t                   size;

    // The host gets one start address for each buffer, so the device must see
    // the whole allocation as one aligned run below the DMA address limit.
    size = DMABufferSize(buffer);
    segments = DMABufferSegments(buffer, &segmentCount);
    if (segments == NULL || segmentCount != 1 || segments[0].Length < size || size < minimumSize) {
        ERROR("SDHCI %u: %s is not one continuous segment of at least %u bytes (%u segments, %u bytes)",
            controller->Device->Id, name, (uint32_t)minimumSize, segmentCount, (uint32_t)size);
        return OS_ENOTSUPPORTED;
    }
    if ((segments[0].Address % SDHCI_DMA_ALIGNMENT) != 0 ||
        segments[0].Address > controller->Dma.AddressLimit ||
        (uint64_t)size - 1U > controller->Dma.AddressLimit - segments[0].Address) {
        ERROR("SDHCI %u: %s at device address 0x%llx is misaligned or above the limit 0x%llx",
            controller->Device->Id, name, (unsigned long long)segments[0].Address,
            (unsigned long long)controller->Dma.AddressLimit);
        return OS_ENOTSUPPORTED;
    }
    *deviceAddressOut = segments[0].Address;
    return OS_EOK;
}

static oserr_t
__AllocateContinuous(
    _In_    SDHCIController_t* controller,
    _In_    size_t             length,
    _In_    const char*        name,
    _InOut_ struct DMABuffer** bufferOut)
{
    struct DMARequirements requirements = {
        .Length = length,
        .Alignment = SDHCI_DMA_ALIGNMENT,
        .Boundary = 0,
        .Contiguous = true
    };
    oserr_t status;

    status = DMAAllocate(controller->Dma.Context, &requirements, bufferOut);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: allocating the %s (%u bytes) failed: %u",
            controller->Device->Id, name, (uint32_t)length, status);
    }
    return status;
}

static oserr_t
__AllocateTable(
    _In_ SDHCIController_t* controller)
{
    uint64_t deviceAddress;
    oserr_t  status;

    status = __AllocateContinuous(
        controller,
        SDHCI_ADMA_TABLE_REQUEST_SIZE,
        "ADMA table",
        &controller->Dma.TableBuffer
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckAllocation(
        controller,
        controller->Dma.TableBuffer,
        "ADMA table",
        SDHCI_ADMA_TABLE_REQUEST_SIZE,
        &deviceAddress
    );
    if (status != OS_EOK) {
        return status;
    }

    // DMAAllocate rounds up to whole pages, so the table uses the real size.
    status = SDHCIAdmaTableInitialize(
        &controller->Dma.Table,
        controller->Dma.Format,
        DMABufferData(controller->Dma.TableBuffer),
        DMABufferSize(controller->Dma.TableBuffer),
        deviceAddress
    );
    if (status != OS_EOK) {
        ERROR("SDHCI %u: setting up the ADMA table at 0x%llx failed: %u",
            controller->Device->Id, (unsigned long long)deviceAddress, status);
    }
    return status;
}

static oserr_t
__AllocateControlBuffer(
    _In_ SDHCIController_t* controller)
{
    uint64_t deviceAddress;
    oserr_t  status;

    status = __AllocateContinuous(
        controller,
        SDHCI_CONTROL_BUFFER_SIZE,
        "control buffer",
        &controller->Dma.ControlBuffer
    );
    if (status != OS_EOK) {
        return status;
    }
    return __CheckAllocation(
        controller,
        controller->Dma.ControlBuffer,
        "control buffer",
        SDHCI_CONTROL_BUFFER_SIZE,
        &deviceAddress
    );
}

oserr_t
SDHCIDmaSetup(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    status = __OpenDma(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __AllocateTable(controller);
    if (status != OS_EOK) {
        return status;
    }
    return __AllocateControlBuffer(controller);
}

static oserr_t
__FreeBuffer(
    _In_    SDHCIController_t* controller,
    _In_    const char*        name,
    _InOut_ struct DMABuffer** buffer)
{
    oserr_t status;

    if (*buffer == NULL) {
        return OS_EOK;
    }

    status = DMAFree(buffer);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: freeing the %s failed: %u", controller->Device->Id, name, status);
    }
    return status;
}

oserr_t
SDHCIDmaFreeBuffers(
    _In_ SDHCIController_t* controller)
{
    oserr_t controlStatus;
    oserr_t tableStatus;

    // The two buffers do not depend on each other, so both are tried even
    // when the first one fails. DMAFree clears a slot only on success, so
    // the slots show what is left for a retry.
    controlStatus = __FreeBuffer(controller, "control buffer", &controller->Dma.ControlBuffer);
    controller->Host.ControlBuffer = controller->Dma.ControlBuffer;
    tableStatus = __FreeBuffer(controller, "ADMA table", &controller->Dma.TableBuffer);
    if (controller->Dma.TableBuffer == NULL) {
        memset(&controller->Dma.Table, 0, sizeof(SDHCIAdmaTable_t));
    }

    if (controlStatus != OS_EOK) {
        return controlStatus;
    }
    return tableStatus;
}

oserr_t
SDHCIDmaClose(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if (controller->Dma.Context == NULL) {
        return OS_EOK;
    }

    status = DMAClose(&controller->Dma.Context);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: closing the DMA context failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Host.DMAContext = NULL;
    return OS_EOK;
}
