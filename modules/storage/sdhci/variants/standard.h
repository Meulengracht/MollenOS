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
 * Standard SDHCI controller variant, used by PCI hosts. It accesses
 * registers at their documented widths, adds no write delay and corrects no
 * capability. The register access functions, the hooks that have nothing to
 * do and the capability decoder are shared. Another variant whose host takes
 * standard accesses, or that has nothing to do for one of those hooks, uses
 * them as they are. It can also decode the standard fields first and then
 * correct them.
 */

#ifndef __SDHCI_VARIANT_STANDARD_H__
#define __SDHCI_VARIANT_STANDARD_H__

#include <os/osdefs.h>
#include "../types.h"
#include "../variant.h"

/**
 * @brief Hooks of the standard variant. Its bus to memory carries 64-bit
 * ADMA2 addresses.
 */
__EXTERN const SDHCIVariant_t g_sdhciStandardVariant;

/**
 * @brief Register access at the register's own width and offset, with no
 * delay after a write. These are the standard variant's read and write
 * hooks (see SDHCIVariant_t), for a host that accepts 8, 16 and 32-bit
 * accesses as the specification describes.
 */
__EXTERN uint8_t  SDHCIStandardRead8(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN uint16_t SDHCIStandardRead16(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN uint32_t SDHCIStandardRead32(_In_ SDHCIController_t* controller, _In_ uint32_t offset);
__EXTERN oserr_t  SDHCIStandardWrite8(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint8_t value);
__EXTERN oserr_t  SDHCIStandardWrite16(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint16_t value);
__EXTERN oserr_t  SDHCIStandardWrite32(_In_ SDHCIController_t* controller, _In_ uint32_t offset, _In_ uint32_t value);

/**
 * @brief The hooks of a host with nothing to do for them (see SDHCIVariant_t).
 * WriteDelayUs returns zero, the host accepts back-to-back writes at every
 * card clock. RestoreConfiguration and ConfigureBus write nothing and return
 * OS_EOK.
 */
__EXTERN uint32_t SDHCIStandardWriteDelayUs(_In_ SDHCIController_t* controller, _In_ uint32_t cardClockHz);
__EXTERN oserr_t  SDHCIStandardRestoreConfiguration(_In_ SDHCIController_t* controller);
__EXTERN oserr_t  SDHCIStandardConfigureBus(_In_ SDHCIController_t* controller, _In_ const SDBusSettings_t* settings);

/**
 * @brief Decode the standard capability fields by host version.
 *
 * Version 2 hosts have a 6-bit base clock field, version 3 and later an 8-bit
 * field. The 64-bit ADMA2 bit and the slot type exist from version 3, and only
 * the version 3 meaning of the 64-bit bit (the 12-byte table entry) is used.
 * Eight data lines are reported when the host says it supports them. Whether
 * the slot is wired for them is up to the slot's board values. From version
 * 3 the high capabilities word gives the SD UHS-I modes SDR50, SDR104 and
 * DDR50 as timings, SDR104 also as MMC HS200, and whether SDR50 needs tuning.
 *
 * @param controller Controller being set up, used for log lines.
 * @param raw Register values as read.
 * @param capabilitiesOut Receives the decoded fields. MaximumClockHz,
 *                        MinimumClockHz and DmaAddressLimit are set to "no
 *                        limit".
 * @return OS_EOK, or OS_ENOTSUPPORTED (logged) when the host does not answer,
 *         its version is 1.00 or unknown, or a field holds a reserved value
 *         for that version.
 */
__EXTERN oserr_t
SDHCIStandardDecodeCapabilities(
    _In_  SDHCIController_t*            controller,
    _In_  const SDHCIRawCapabilities_t* raw,
    _Out_ SDHCICapabilities_t*          capabilitiesOut);

#endif //!__SDHCI_VARIANT_STANDARD_H__
