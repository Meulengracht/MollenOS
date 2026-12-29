/**
 * Copyright 2021, Philip Meulengracht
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
 */

#define __TRACE

#include <usb/usb.h>
#include <ddk/utils.h>
#include <threads.h>
#include "hub.h"

oserr_t
HubGetStatus(
        _In_ HubDevice_t* hubDevice,
        _In_ HubStatus_t* status)
{
    TRACE("HubGetStatus(hubDevice=0x%" PRIxIN ")", hubDevice);
    if (UsbExecutePacket(&hubDevice->Base->DeviceContext,
                         USBPACKET_DIRECTION_IN | USBPACKET_DIRECTION_CLASS,
                         USBPACKET_TYPE_GET_STATUS, 0, 0,
                         0, 4, status) != USBTRANSFERCODE_SUCCESS) {
        return OS_EUNKNOWN;
    }
    else {
        return OS_EOK;
    }
}

oserr_t
HubGetPortStatus(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex,
        _In_ PortStatus_t* status)
{
    TRACE("HubGetPortStatus(hubDevice=0x%" PRIxIN ")", hubDevice);
    if (UsbExecutePacket(&hubDevice->Base->DeviceContext,
                         USBPACKET_DIRECTION_IN | USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER,
                         USBPACKET_TYPE_GET_STATUS, 0, 0,
                         portIndex, 4, status) != USBTRANSFERCODE_SUCCESS) {
        return OS_EUNKNOWN;
    }
    else {
        return OS_EOK;
    }
}

oserr_t
HubClearChange(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       change)
{
    enum USBTransferCode transferStatus;
    TRACE("HubClearChange(hubDevice=0x%" PRIxIN ", change=0x%x)", hubDevice, change);

    transferStatus = UsbExecutePacket(&hubDevice->Base->DeviceContext, USBPACKET_DIRECTION_CLASS,
                              USBPACKET_TYPE_CLR_FEATURE, change,
                              0, 0, 0, NULL);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
HubPortClearChange(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex,
        _In_ uint8_t       change)
{
    enum USBTransferCode transferStatus;
    TRACE("HubPortClearChange(hubDevice=0x%" PRIxIN ", portIndex=%u, change=0x%x)",
          hubDevice, portIndex, change);

    transferStatus = UsbExecutePacket(&hubDevice->Base->DeviceContext,
                                      USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER,
                                      USBPACKET_TYPE_CLR_FEATURE, change,
                                      0, portIndex, 0, NULL);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
HubPowerOnPort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex)
{
    enum USBTransferCode transferStatus;
    TRACE("HubPowerOnPort(hubDevice=0x%" PRIxIN ", portIndex=%u)", hubDevice, portIndex);

    transferStatus = UsbSetFeature(&hubDevice->Base->DeviceContext,
                                   USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER,
                                   portIndex,
                                   HUB_FEATURE_PORT_POWER);
    TRACE("HubPowerOnPort complete: address=%u port=%u USB-status=%u",
        hubDevice->Base->DeviceContext.device_address, portIndex, transferStatus);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

// How long a reset may take: this many status reads, this far apart.
#define __RESET_POLLS            50
#define __RESET_POLL_INTERVAL_MS 10

/**
 * @brief Runs one reset of a port and reads the state it leaves.
 *
 * A hot reset (PORT_RESET) goes over the running link. A warm reset
 * (BH_PORT_RESET) sets the link up from the start and only exists on a
 * SuperSpeed hub. Both show in the reset bit of the port until they are done.
 * Afterwards every change bit the reset left is cleared, as a hub reports a
 * change until then.
 *
 * @param warm Whether to run a warm reset.
 * @param state Receives the state of the port after the reset.
 * @return OS_EOK when the reset finished, whatever state it left. OS_ETIMEOUT
 *         when the port stayed in reset, OS_EDEVFAULT when a request failed,
 *         OS_ECANCELLED when the hub is being removed.
 */
static oserr_t
__RunReset(
        _In_  HubDevice_t*         hubDevice,
        _In_  uint8_t              portIndex,
        _In_  bool                 warm,
        _Out_ struct HubPortState* state)
{
    enum USBTransferCode transferStatus;
    PortStatus_t         portStatus;
    uint8_t              features[HUB_PORT_CHANGE_FEATURES_MAX];
    unsigned int         featureCount;
    oserr_t              oserr;

    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }

    transferStatus = UsbSetFeature(&hubDevice->Base->DeviceContext,
                                   USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER,
                                   portIndex,
                                   warm ? HUB_FEATURE_BH_PORT_RESET : HUB_FEATURE_PORT_RESET);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }

    for (int attempt = 0; attempt < __RESET_POLLS; attempt++) {
        if (HubIsLeaving(hubDevice)) {
            return OS_ECANCELLED;
        }

        oserr = HubGetPortStatus(hubDevice, portIndex, &portStatus);
        if (oserr != OS_EOK) {
            return OS_EDEVFAULT;
        }

        HubPortStateDecode(hubDevice->Kind, portStatus.Status, state);
        if (!state->Resetting) {
            featureCount = HubPortChangesToClear(hubDevice->Kind, portStatus.Change, &features[0]);
            for (unsigned int i = 0; i < featureCount; i++) {
                if (HubIsLeaving(hubDevice)) {
                    return OS_ECANCELLED;
                }
                oserr = HubPortClearChange(hubDevice, portIndex, features[i]);
                if (oserr != OS_EOK) {
                    return oserr;
                }
            }
            return OS_EOK;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = __RESET_POLL_INTERVAL_MS * NSEC_PER_MSEC }, NULL);
    }
    return OS_ETIMEOUT;
}

// Whether a port can be used after a reset. A SuperSpeed port enables itself
// when its link is up, so it must be enabled and its link must be sound. A
// USB 2 port only has to hold a device.
static bool
__IsUsableAfterReset(
        _In_ HubDevice_t*               hubDevice,
        _In_ const struct HubPortState* state)
{
    if (hubDevice->Kind == HUB_KIND_SUPERSPEED) {
        return state->Connected && state->Enabled && !HubPortNeedsWarmReset(hubDevice->Kind, state);
    }
    return state->Connected;
}

oserr_t
HubResetPort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex)
{
    struct HubPortState state = { 0 };
    PortStatus_t        portStatus;
    bool                warm = false;
    oserr_t             oserr;
    TRACE("HubResetPort(hubDevice=0x%" PRIxIN ", portIndex=%u)", hubDevice, portIndex);

    // A link that hangs in SS.Inactive or in Compliance Mode does not take a
    // hot reset, so the state of the link decides which reset comes first.
    if (hubDevice->Kind == HUB_KIND_SUPERSPEED) {
        oserr = HubGetPortStatus(hubDevice, portIndex, &portStatus);
        if (oserr != OS_EOK) {
            return OS_EDEVFAULT;
        }
        HubPortStateDecode(hubDevice->Kind, portStatus.Status, &state);
        warm = HubPortNeedsWarmReset(hubDevice->Kind, &state);
    }

    oserr = __RunReset(hubDevice, portIndex, warm, &state);
    if (oserr == OS_EOK && __IsUsableAfterReset(hubDevice, &state)) {
        return OS_EOK;
    }
    if (oserr == OS_EDEVFAULT) {
        return oserr;
    }
    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }

    // An empty port stays empty. Anything else that a hot reset of a
    // SuperSpeed port left unusable gets one warm reset. Linux retries a
    // reset in the same way (hub_port_reset).
    if (oserr == OS_EOK && !state.Connected && !HubPortNeedsWarmReset(hubDevice->Kind, &state)) {
        return OS_ENOENT;
    }
    if (hubDevice->Kind != HUB_KIND_SUPERSPEED || warm) {
        return oserr != OS_EOK ? oserr : OS_EDEVFAULT;
    }

    WARNING("USB hub %u: the reset of port %u left it unusable, trying a warm reset",
            hubDevice->Base->Base.Id, portIndex);
    oserr = __RunReset(hubDevice, portIndex, true, &state);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!__IsUsableAfterReset(hubDevice, &state)) {
        return state.Connected ? OS_EDEVFAULT : OS_ENOENT;
    }
    return OS_EOK;
}

oserr_t
HubDisablePort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex)
{
    enum USBTransferCode transferStatus;
    TRACE("HubDisablePort(hubDevice=0x%" PRIxIN ", portIndex=%u)", hubDevice, portIndex);

    if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {
        return HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_PORT_ENABLE);
    }

    // The new link state travels in the high byte of wIndex.
    transferStatus = UsbSetFeature(&hubDevice->Base->DeviceContext,
                                   USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_OTHER,
                                   (uint16_t)(portIndex | (HUB_LINK_U3 << 8)),
                                   HUB_FEATURE_PORT_LINK_STATE);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}
