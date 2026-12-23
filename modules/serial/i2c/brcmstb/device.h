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
 * The transfer call of the Broadcom BSC I2C driver, by device. The shared I2C
 * library calls it for each call of the I2C contract.
 */

#ifndef __BRCMSTB_I2C_DEVICE_H__
#define __BRCMSTB_I2C_DEVICE_H__

#include <os/osdefs.h>

#include "engine.h"

/**
 * @brief Run a transfer on a controller (BscEngineTransfer). Transfers of one
 * device run one at a time. A caller waits for the device's lock without a
 * time limit. The I2C library lets one transfer at a time through, so only the
 * stop of the device can hold it.
 *
 * @param deviceId Device of the controller.
 * @param transfer The messages.
 * @return The answer of BscEngineTransfer, or OS_ENOENT for a device the
 *         driver does not serve.
 */
__EXTERN oserr_t
BscDeviceTransfer(
    _In_    uuid_t         deviceId,
    _InOut_ BscTransfer_t* transfer);

#endif //!__BRCMSTB_I2C_DEVICE_H__
