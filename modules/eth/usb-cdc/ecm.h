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
 * ECM framing (Ethernet Control Model): one Ethernet frame is one USB
 * transfer, with no header and no checksum at its end. A frame can therefore
 * stay in the packet slot the client put it in.
 */

#ifndef __USB_CDC_ECM_H__
#define __USB_CDC_ECM_H__

#include "framing.h"

// Bytes of one receive transfer: a full frame (1514) and 22 more. 1536 is a
// multiple of 64, of the full-speed packet size and of the high-speed one.
// A receive slot must have that much room after the start of the frame,
// which the driver registers as tailroom.
#define USBCDC_ECM_RECEIVE_LENGTH 1536U
#define USBCDC_ECM_TAILROOM       (USBCDC_ECM_RECEIVE_LENGTH - ETHERNET_FRAME_SIZE)

/**
 * @brief Bytes of the transfer that sends a frame.
 *
 * A frame below 60 bytes is filled up to 60 with zeros, as the adapter adds
 * only the checksum. A transfer ends with a packet that is not full. A frame
 * whose length is a multiple of the packet size has no such packet, so it
 * gets one zero byte more. Receivers ignore bytes after the IP packet. Linux
 * does the same (usbnet_start_xmit without FLAG_SEND_ZLP).
 *
 * @param frameLength Bytes of the frame, from 14 to 1514.
 * @param maxPacketSize Packet size of the bulk OUT endpoint, not zero.
 * @return Bytes to send, at most 1514.
 */
__EXTERN uint32_t
UsbCdcEcmTransmitLength(
    _In_ uint32_t frameLength,
    _In_ uint16_t maxPacketSize);

// The ECM rules as a framing table.
__EXTERN const struct UsbCdcFraming g_usbCdcEcmFraming;

#endif //!__USB_CDC_ECM_H__
