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
 * How Ethernet frames travel in USB transfers. ECM puts one frame in one
 * transfer (ecm.c). NCM, which packs several frames into one block, is not
 * built yet. Each way of framing is one table of four functions, so the
 * pipes and the lifecycle of an adapter are the same for all of them.
 */

#ifndef __USB_CDC_FRAMING_H__
#define __USB_CDC_FRAMING_H__

#include <ctt_usbhost_service.h>

#include "../common/netadapter.h"

/**
 * @brief What a finished bulk IN transfer holds.
 */
enum UsbCdcReceiveResult {
    // One frame. Its length is in *frameLengthOut.
    USBCDC_RECEIVE_FRAME,
    // No bytes. The device ends a frame whose length is a multiple of the
    // packet size with an empty packet, which arrives as a transfer of its
    // own when the frame filled the one before. The slot is used again.
    USBCDC_RECEIVE_NOTHING,
    // Too short or too long for an Ethernet frame. The slot is used again
    // and the frame is counted as a receive error.
    USBCDC_RECEIVE_ERROR
};

/**
 * @brief The framing rules of one CDC subclass. All four functions are
 * called with the adapter lock held and make no request to the device.
 */
struct UsbCdcFraming {
    // Name of the subclass for log lines.
    const char* Name;
    // Bytes a MAC needs after a full frame in a receive slot.
    uint32_t    Tailroom;
    // Fills the request that sends the frame of an accepted TX slot. May
    // write padding behind the frame. maxPacketSize is the packet size of
    // the bulk OUT endpoint. On an error the slot is unchanged.
    oserr_t (*SubmitTx)(
        _In_  EthernetSlot_t*              slot,
        _In_  uint16_t                     maxPacketSize,
        _Out_ struct ctt_usb_pipe_request* request);
    // Frame bytes to report for a TX slot whose transfer succeeded.
    uint32_t (*CompleteTx)(
        _In_ const EthernetSlot_t* slot);
    // Fills the request that receives into an accepted RX slot.
    void (*SubmitRx)(
        _In_  EthernetSlot_t*              slot,
        _Out_ struct ctt_usb_pipe_request* request);
    // Judges a finished receive transfer of transferred bytes.
    enum UsbCdcReceiveResult (*CompleteRx)(
        _In_  uint32_t  transferred,
        _Out_ uint32_t* frameLengthOut);
};

#endif //!__USB_CDC_FRAMING_H__
