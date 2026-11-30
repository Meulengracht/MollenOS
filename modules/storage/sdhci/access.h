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
 * SDHCI engine, register access. Every register access of the engine goes
 * through these functions, and they go through the read and write hooks of
 * the controller variant (variant.h). The fast interrupt handler is the one
 * exception, see controller.h. The register offsets and fields are in
 * registers.h.
 */

#ifndef __SDHCI_ACCESS_H__
#define __SDHCI_ACCESS_H__

#include <os/osdefs.h>
#include "types.h"

// Time between two register reads while waiting for a register value, in
// microseconds.
#define SDHCI_REGISTER_POLL_US 10U

/**
 * @brief Register access through the variant hooks.
 *
 * The write functions log a failed access with the device identity and the
 * register offset. Callers propagate the error without logging it again.
 */
__EXTERN uint8_t  SDHCIRead8(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN uint16_t SDHCIRead16(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN uint32_t SDHCIRead32(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN oserr_t  SDHCIWrite8(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint8_t value);
__EXTERN oserr_t  SDHCIWrite16(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint16_t value);
__EXTERN oserr_t  SDHCIWrite32(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint32_t value);

/**
 * @brief Wait until (register & mask) == expected, under a monotonic deadline.
 *
 * Reads the register every SDHCI_REGISTER_POLL_US with a busy wait. The
 * register is read once more after the deadline has passed, so a thread that
 * was not scheduled for a while does not report a timeout too early. Does not
 * log, the caller knows what it waited for.
 *
 * @param controller Controller to read.
 * @param offset Register offset.
 * @param width Register width in bytes: 1, 2 or 4.
 * @param mask Bits to compare.
 * @param expected Value the masked bits must have.
 * @param timeoutUs Longest wait in microseconds.
 * @return OS_EOK, OS_ETIMEOUT, OS_EINVALPARAMS for an unknown width, or the
 *         error from the busy wait.
 */
__EXTERN oserr_t
SDHCIWaitRegister(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           width,
    _In_ uint32_t           mask,
    _In_ uint32_t           expected,
    _In_ uint32_t           timeoutUs);

#endif //!__SDHCI_ACCESS_H__
