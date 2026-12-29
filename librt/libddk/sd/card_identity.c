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
 * The identity of a card: what tells two cards apart. See card.h for
 * SDCardIdentity_t, SDCardTakeIdentity and SDCardIsSame.
 *
 * Threading: any job may call these functions. They read only the card and
 * the identity they are given.
 */

#include <string.h>
#include <ddk/sd/card.h>

void
SDCardTakeIdentity(
    _In_  const SDCard_t*   card,
    _Out_ SDCardIdentity_t* identity)
{
    identity->Kind = card->Kind;
    identity->SDCid = card->SDRegisters.Cid;
    identity->MMCCid = card->MMCRegisters.Cid;
    identity->SectorCount = card->SectorCount;
}

// Whether the MMC device that setup just found is the one described by
// identity. Every CID field counts, and the capacity.
static bool
__SameMmcDevice(
    _In_ const SDCardIdentity_t* identity,
    _In_ const SDCard_t*         card)
{
    const MMCCid_t* known = &identity->MMCCid;
    const MMCCid_t* found = &card->MMCRegisters.Cid;

    return known->ManufacturerId == found->ManufacturerId &&
           known->Cbx == found->Cbx &&
           known->OemId == found->OemId &&
           memcmp(known->ProductName, found->ProductName, sizeof(known->ProductName)) == 0 &&
           known->ProductRevision == found->ProductRevision &&
           known->SerialNumber == found->SerialNumber &&
           known->ManufactureYear == found->ManufactureYear &&
           known->ManufactureMonth == found->ManufactureMonth &&
           identity->SectorCount == card->SectorCount;
}

bool
SDCardIsSame(
    _In_ const SDCardIdentity_t* identity,
    _In_ const SDCard_t*         card)
{
    const SDCid_t* known = &identity->SDCid;
    const SDCid_t* found = &card->SDRegisters.Cid;

    if (identity->Kind != card->Kind) {
        return false;
    }
    if (card->Kind == SDCardKindMmc) {
        return __SameMmcDevice(identity, card);
    }
    return known->ManufacturerId == found->ManufacturerId &&
           memcmp(known->OemId, found->OemId, sizeof(known->OemId)) == 0 &&
           memcmp(known->ProductName, found->ProductName, sizeof(known->ProductName)) == 0 &&
           known->ProductRevision == found->ProductRevision &&
           known->SerialNumber == found->SerialNumber &&
           known->ManufactureYear == found->ManufactureYear &&
           known->ManufactureMonth == found->ManufactureMonth &&
           identity->SectorCount == card->SectorCount;
}
