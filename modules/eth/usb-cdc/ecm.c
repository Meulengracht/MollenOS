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
 * ECM framing rules. See ecm.h.
 */

#include <string.h>

#include "ecm.h"

uint32_t
UsbCdcEcmTransmitLength(
    _In_ uint32_t frameLength,
    _In_ uint16_t maxPacketSize)
{
    uint32_t length = frameLength < ETHERNET_MIN_FRAME_SIZE ? ETHERNET_MIN_FRAME_SIZE : frameLength;

    if (length % maxPacketSize == 0) {
        length++;
    }
    return length;
}

static oserr_t
__SubmitTx(
    _In_  EthernetSlot_t*              slot,
    _In_  uint16_t                     maxPacketSize,
    _Out_ struct ctt_usb_pipe_request* request)
{
    uint32_t frameLength = EthernetPacketLength(slot);
    uint32_t length = UsbCdcEcmTransmitLength(frameLength, maxPacketSize);
    uint32_t slotIndex;
    uint32_t offset;

    // The padding is written into the slot, so it must have the room. The
    // common code keeps 60 bytes free in every TX slot. A full frame of 1514
    // bytes is no multiple of a packet size, so the extra byte only comes
    // with shorter frames.
    if (length > EthernetPacketSpace(slot)) {
        return OS_EINVALPARAMS;
    }
    if (length > frameLength) {
        memset((uint8_t*)EthernetPacketBytes(slot) + frameLength, 0, length - frameLength);
    }

    EthernetPacketPosition(slot, &slotIndex, &offset);
    *request = (struct ctt_usb_pipe_request) {
        .slot = slotIndex,
        .offset = offset,
        .length = length
    };
    return OS_EOK;
}

static uint32_t
__CompleteTx(
    _In_ const EthernetSlot_t* slot)
{
    // The client is told the length of its frame, without the padding.
    return EthernetPacketLength(slot);
}

static void
__SubmitRx(
    _In_  EthernetSlot_t*              slot,
    _Out_ struct ctt_usb_pipe_request* request)
{
    uint32_t space = EthernetPacketSpace(slot);
    uint32_t slotIndex;
    uint32_t offset;

    // The common code only accepts a receive slot with room for a full frame
    // and the registered tailroom, which is the whole transfer. The smaller
    // value is taken so a transfer can never pass the end of the slot.
    EthernetPacketPosition(slot, &slotIndex, &offset);
    *request = (struct ctt_usb_pipe_request) {
        .slot = slotIndex,
        .offset = offset,
        .length = space < USBCDC_ECM_RECEIVE_LENGTH ? space : USBCDC_ECM_RECEIVE_LENGTH
    };
}

static enum UsbCdcReceiveResult
__CompleteRx(
    _In_  uint32_t  transferred,
    _Out_ uint32_t* frameLengthOut)
{
    *frameLengthOut = 0;
    if (transferred == 0) {
        return USBCDC_RECEIVE_NOTHING;
    }
    if (transferred < ETHERNET_HEADER_SIZE || transferred > ETHERNET_FRAME_SIZE) {
        return USBCDC_RECEIVE_ERROR;
    }
    *frameLengthOut = transferred;
    return USBCDC_RECEIVE_FRAME;
}

const struct UsbCdcFraming g_usbCdcEcmFraming = {
    .Name = "ECM",
    .Tailroom = USBCDC_ECM_TAILROOM,
    .SubmitTx = __SubmitTx,
    .CompleteTx = __CompleteTx,
    .SubmitRx = __SubmitRx,
    .CompleteRx = __CompleteRx
};
