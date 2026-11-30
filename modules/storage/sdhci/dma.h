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
 * SDHCI engine, DMA memory of one controller: the DMA context, the ADMA2
 * descriptor table and the control buffer. Setup opens and allocates them
 * after the first full reset (SDHCIDmaSetup). Teardown frees the buffers and
 * closes the context only after a full reset has stopped the host's DMA
 * engine (SDHCIDmaFreeBuffers, then SDHCIDmaClose). The entries of the table
 * are built by adma.c.
 *
 * Threading: setup and teardown job only, while no worker loop runs (see
 * Threading at the top of controller.h).
 */

#ifndef __SDHCI_DMA_H__
#define __SDHCI_DMA_H__

#include <os/osdefs.h>
#include "adma.h"
#include "types.h"

// Bytes requested for the ADMA2 descriptor table. DMAAllocate rounds this up
// to a whole page, and the table is sized from the real allocation size.
#define SDHCI_ADMA_TABLE_REQUEST_SIZE 4096U
// Bytes requested for the control buffer. It holds command data such as the
// 8-byte SCR, the 64-byte switch status and the 512-byte eMMC EXT_CSD.
#define SDHCI_CONTROL_BUFFER_SIZE     512U
// Device address alignment for both allocations. ADMA2 needs 4 bytes for the
// 32-bit table and 8 bytes for the 64-bit table, so 8 covers both formats.
#define SDHCI_DMA_ALIGNMENT           8U

/**
 * @brief DMA resources of one controller.
 *
 * Each handle is NULL until it exists and is set back to NULL by the call that
 * releases it, so the handles themselves record which cleanup steps are left.
 * A cleanup-only context returned by a failed DMAOpen is kept in Context and
 * closed by teardown like any other.
 */
typedef struct SDHCIDma {
    struct DMAContext*   Context;
    // Highest device address the DMA context was opened with (inclusive).
    uint64_t             AddressLimit;
    // Selected descriptor format. Host control 1 selects the same format.
    enum SDHCIAdmaFormat Format;
    // Allocation that holds the descriptor table, and the table built over it.
    struct DMABuffer*    TableBuffer;
    SDHCIAdmaTable_t     Table;
    // Allocation published as SDHost_t.ControlBuffer.
    struct DMABuffer*    ControlBuffer;
} SDHCIDma_t;

/**
 * @brief Open the DMA context and allocate the descriptor table and the
 * control buffer.
 *
 * Order: DMAOpen with Dma.AddressLimit, then the table, then the control
 * buffer. Each allocation must be one aligned, continuous run of device
 * memory below the address limit, because the host gets one start address
 * for it. The table is set up over the whole allocation in Dma.Format.
 *
 * @param controller Controller whose DMA format and address limit are chosen
 *                   (SDHCICapabilitiesSelectDmaFormat).
 * @return OS_EOK, OS_ENOTSUPPORTED for an allocation the host cannot use, or
 *         the error of the DMA call. Every failure is logged. What was set up
 *         stays in Dma for teardown.
 */
__EXTERN oserr_t
SDHCIDmaSetup(
    _In_ SDHCIController_t* controller);

/**
 * @brief Free the control buffer and the descriptor table.
 *
 * Call it only once the host can no longer access them. Both buffers are
 * tried even when the first one fails. A buffer that was freed is set to
 * NULL, Host.ControlBuffer follows Dma.ControlBuffer, and the table is
 * cleared once its buffer is gone, so a retry frees only what is left.
 *
 * @param controller Controller in any state left by setup.
 * @return OS_EOK, or the error of the first failing free (logged).
 */
__EXTERN oserr_t
SDHCIDmaFreeBuffers(
    _In_ SDHCIController_t* controller);

/**
 * @brief Close the DMA context, if there is one, and clear Host.DMAContext.
 *
 * @param controller Controller whose buffers are freed.
 * @return OS_EOK, or the error of DMAClose (logged). The context is kept for
 *         a retry then.
 */
__EXTERN oserr_t
SDHCIDmaClose(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_DMA_H__
