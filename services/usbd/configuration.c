/**
 * MollenOS
 *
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
 *
 * Service - Usb Manager
 * - The rule that picks one configuration of a device that has several.
 *   It only looks at numbers from the descriptors and makes no request.
 */

#include <usb/usb.h>
#include "manager.h"

// RNDIS: communications class, abstract control subclass, vendor protocol.
#define RNDIS_SUBCLASS 0x02
#define RNDIS_PROTOCOL 0xFF

// ActiveSync: miscellaneous class, subclass 1, protocol 1.
#define ACTIVESYNC_SUBCLASS 0x01
#define ACTIVESYNC_PROTOCOL 0x01

// True when the first interface of the configuration speaks one of the two
// Ethernet over USB protocols that only Windows knows. Vali has no driver
// for either.
static bool
__IsWindowsNetworkProtocol(
    _In_ const UsbConfigurationSummary_t* summary)
{
    if (summary->Class == USB_CLASS_CDC && summary->Subclass == RNDIS_SUBCLASS &&
        summary->Protocol == RNDIS_PROTOCOL) {
        return true;
    }
    return summary->Class == USB_CLASS_MISC && summary->Subclass == ACTIVESYNC_SUBCLASS &&
           summary->Protocol == ACTIVESYNC_PROTOCOL;
}

uint8_t
UsbCoreChooseConfiguration(
    _In_ uint8_t                          deviceClass,
    _In_ const UsbConfigurationSummary_t* summaries,
    _In_ int                              summaryCount)
{
    const UsbConfigurationSummary_t* fallback = NULL;
    int                              i;

    for (i = 0; i < summaryCount; i++) {
        const UsbConfigurationSummary_t* summary = &summaries[i];
        bool                             hasInterface = summary->InterfaceCount != 0;

        // Many network adapters list a Windows-only configuration first and a
        // class configuration after it. Pass over the first one. It is still
        // the answer at the end when no other configuration could be read.
        if (summary->Index == 0 && hasInterface && __IsWindowsNetworkProtocol(summary)) {
            continue;
        }

        // Take the first configuration whose first interface follows a USB
        // class, as a class driver can run it.
        if (deviceClass != USB_CLASS_VENDOR_SPEC && hasInterface &&
            summary->Class != USB_CLASS_VENDOR_SPEC) {
            return summary->Index;
        }

        // Remember the first vendor specific one for when no other is left.
        if (fallback == NULL) {
            fallback = summary;
        }
    }

    if (fallback != NULL) {
        return fallback->Index;
    }
    return summaryCount > 0 ? summaries[0].Index : 0;
}
