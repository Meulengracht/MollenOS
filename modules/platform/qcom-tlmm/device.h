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
 * The device list of the TLMM driver (device.c): setting up and tearing
 * down a TLMM, and the three interrupt requests of deviced that main.c
 * passes on.
 */

#ifndef __QCOM_TLMM_DEVICE_H__
#define __QCOM_TLMM_DEVICE_H__

#include <os/osdefs.h>

/**
 * @brief Initialize the device list locks. Must be called once, before any
 * other function of this header.
 */
__EXTERN void
TlmmDeviceInitialize(void);

/**
 * @brief Add a TLMM to the device list and set it up, in the order the top
 * of device.c describes. A failed setup is logged and torn down again.
 *
 * @param deviceId Device ID that deviced gave the TLMM.
 * @param path     Its namespace path, for the log. Copied.
 */
__EXTERN void
TlmmDeviceRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path);

/**
 * @brief Tear down a TLMM and remove it from the device list.
 *
 * @return OS_EOK, OS_ENOENT for an unknown device, or the error of the
 *         teardown step that failed. The TLMM then stays on the list.
 */
__EXTERN oserr_t
TlmmDeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Make one teardown attempt for every TLMM, when the module unloads.
 */
__EXTERN void
TlmmDeviceReleaseAll(void);

/**
 * @brief interrupt_route: the interrupt resource that carries a pin.
 *
 * @return OS_EOK, OS_ENOENT for a TLMM that does not serve, or
 *         OS_ENOTSUPPORTED for a pin without a line of its own, or when the
 *         PDC can't be used.
 */
__EXTERN oserr_t
TlmmDeviceRoute(
    _In_  uuid_t    deviceId,
    _In_  uint32_t  pin,
    _Out_ uint32_t* resourceIndex);

/**
 * @brief interrupt_connect: programs the PDC pin that drives line for the
 * pin's trigger and enables it.
 *
 * @return OS_EOK, OS_ENOENT for a TLMM that does not serve, OS_EEXISTS for
 *         a pin that is connected already, OS_ENOTSUPPORTED for a pin or
 *         line without a PDC pin, or the error of the write.
 */
__EXTERN oserr_t
TlmmDeviceConnect(
    _In_ uuid_t   deviceId,
    _In_ uint32_t pin,
    _In_ uint32_t flags,
    _In_ uint32_t line);

/**
 * @brief interrupt_disconnect: clears the enable of a connected pin.
 *
 * @return OS_EOK, OS_ENOENT for a TLMM that does not serve or a pin that is
 *         not connected, or the error of the write.
 */
__EXTERN oserr_t
TlmmDeviceDisconnect(
    _In_ uuid_t   deviceId,
    _In_ uint32_t pin);

#endif //!__QCOM_TLMM_DEVICE_H__
