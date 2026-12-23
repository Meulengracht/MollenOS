/**
 * Copyright, Philip Meulengracht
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
 *
 * TCP header options (RFC 9293 section 3.2). Only the maximum segment size is
 * read and written. Window scaling, timestamps and SACK come later.
 */

#include "tcp-private.h"
#include <ddk/byteorder.h>

bool
NetTcpReadOptions(
    _In_    const uint8_t*       options,
    _In_    uint32_t             length,
    _InOut_ NetTcpSegmentInfo_t* segment)
{
    uint32_t offset = 0;
    uint32_t optionLength;
    uint8_t  kind;

    segment->Mss = 0;
    while (offset < length) {
        kind = options[offset];
        if (kind == NET_TCP_OPTION_END) {
            return true;
        }
        if (kind == NET_TCP_OPTION_NOP) {
            offset++;
            continue;
        }

        // Every other option has a length byte that counts the kind and
        // length bytes too. A missing length, a length below 2 or one that
        // runs past the header ends the list. RFC 9293 section 3.1 asks to be
        // prepared for such lengths, and Linux stops reading there as well.
        if (length - offset < 2) {
            return false;
        }
        optionLength = options[offset + 1];
        if (optionLength < 2 || optionLength > length - offset) {
            return false;
        }

        // An MSS option of another length is skipped like an unknown one.
        // The value only counts in a SYN (RFC 9293 section 3.7.1), and only
        // the steps for a SYN read it.
        if (kind == NET_TCP_OPTION_MSS && optionLength == NET_TCP_OPTION_MSS_SIZE) {
            segment->Mss = DDKReadBe16(&options[offset + 2]);
        }
        offset += optionLength;
    }
    return true;
}

void
NetTcpWriteMssOption(
    _In_  uint16_t mss,
    _Out_ uint8_t* buffer)
{
    buffer[0] = NET_TCP_OPTION_MSS;
    buffer[1] = NET_TCP_OPTION_MSS_SIZE;
    DDKWriteBe16(&buffer[2], mss);
}
