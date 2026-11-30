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
 * SD storage adapter: the identity of the disk. The serial and the model
 * come from the card's CID, and the descriptor that answers a stat query is
 * filled in once, when the adapter is created. See storage.h for
 * SDStorageFormatCardSerial, and storage_private.h for how the adapter files
 * fit together.
 *
 * Threading: SDStorageFormatCardSerial may be called from any job. It reads
 * only the card it is given. SDStorageFillDescriptor runs inside
 * SDStorageCreate, before any other job can see the adapter.
 * SDStorageSetSerialSuffix runs under the disk list lock, before the disk
 * list hands the adapter to any other job.
 */

#include <ddk/utils.h>
#include <os/types/storage.h>
#include <stdio.h>
#include <string.h>

#include "storage_private.h"

// Text for a CID product name that has no usable character.
#define __UNNAMED_PRODUCT "NONAME"

// Printable ASCII, from the space character up to the tilde. Every other
// byte of a CID text field is shown as '?' in the model.
#define __PRINTABLE_FIRST 0x20U
#define __PRINTABLE_LAST  0x7EU

static bool
__PathSafe(
    _In_ char character)
{
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9');
}

// Copies a CID text field without its trailing spaces and zero bytes. With
// pathSafe, every character other than a letter or digit becomes '_',
// otherwise every byte that is not printable ASCII becomes '?'. An empty
// result becomes __UNNAMED_PRODUCT. size must hold that text.
static void
__CopyCidText(
    _In_  const char* text,
    _In_  size_t      length,
    _In_  bool        pathSafe,
    _Out_ char*       copy,
    _In_  size_t      size)
{
    size_t used = 0;
    size_t i;

    while (length > 0 && (text[length - 1U] == ' ' || text[length - 1U] == '\0')) {
        length--;
    }
    for (i = 0; i < length && used + 1U < size; i++) {
        unsigned char character = (unsigned char)text[i];
        if (pathSafe) {
            copy[used++] = __PathSafe((char)character) ? (char)character : '_';
        } else {
            copy[used++] = (character >= __PRINTABLE_FIRST && character <= __PRINTABLE_LAST) ? (char)character : '?';
        }
    }
    if (used == 0) {
        snprintf(copy, size, "%s", __UNNAMED_PRODUCT);
        return;
    }
    copy[used] = '\0';
}

oserr_t
SDStorageFormatCardSerial(
    _In_  const SDCard_t*            card,
    _In_  enum SDStorageSerialSuffix suffix,
    _In_  uint32_t                   suffixNumber,
    _Out_ char*                      serial,
    _In_  size_t                     size)
{
    char        product[sizeof(card->MMCRegisters.Cid.ProductName) + sizeof(__UNNAMED_PRODUCT)];
    const char* prefix;
    uint8_t     manufacturerId;
    uint32_t    serialNumber;
    int         written;

    if (card == NULL || serial == NULL || size == 0) {
        return OS_EINVALPARAMS;
    }
    if (suffix != SDStorageSerialSuffixNone && suffix != SDStorageSerialSuffixGeneration &&
        suffix != SDStorageSerialSuffixDeviceId) {
        return OS_EINVALPARAMS;
    }

    // An MMC device takes the prefix "M" and its ProductName holds six raw
    // bytes and a terminating zero. An SD card takes "SD" and its
    // ProductName holds five raw bytes and a terminating zero.
    if (card->Kind == SDCardKindMmc) {
        prefix = "M";
        manufacturerId = card->MMCRegisters.Cid.ManufacturerId;
        serialNumber = card->MMCRegisters.Cid.SerialNumber;
        __CopyCidText(card->MMCRegisters.Cid.ProductName, sizeof(card->MMCRegisters.Cid.ProductName) - 1U, true,
                      product, sizeof(product));
    } else {
        prefix = "SD";
        manufacturerId = card->SDRegisters.Cid.ManufacturerId;
        serialNumber = card->SDRegisters.Cid.SerialNumber;
        __CopyCidText(card->SDRegisters.Cid.ProductName, sizeof(card->SDRegisters.Cid.ProductName) - 1U, true,
                      product, sizeof(product));
    }
    switch (suffix) {
        case SDStorageSerialSuffixGeneration:
            written = snprintf(serial, size, "%s%02X-%s-%08X-G%u", prefix, manufacturerId, product, serialNumber,
                               suffixNumber);
            break;
        case SDStorageSerialSuffixDeviceId:
            written = snprintf(serial, size, "%s%02X-%s-%08X-D%u", prefix, manufacturerId, product, serialNumber,
                               suffixNumber);
            break;
        default:
            written = snprintf(serial, size, "%s%02X-%s-%08X", prefix, manufacturerId, product, serialNumber);
            break;
    }
    if (written < 0 || (size_t)written >= size) {
        return OS_EBUFFER;
    }
    return OS_EOK;
}

// Model: "SD card <product name>" for an SD card, "eMMC <product name>" for
// an MMC device, with unprintable bytes replaced by '?'.
static void
__FormatModel(
    _In_  const SDCard_t* card,
    _Out_ char*           model,
    _In_  size_t          size)
{
    char product[sizeof(card->MMCRegisters.Cid.ProductName) + sizeof(__UNNAMED_PRODUCT)];

    if (card->Kind == SDCardKindMmc) {
        __CopyCidText(card->MMCRegisters.Cid.ProductName, sizeof(card->MMCRegisters.Cid.ProductName) - 1U, false,
                      product, sizeof(product));
        snprintf(model, size, "eMMC %s", product);
        return;
    }
    __CopyCidText(card->SDRegisters.Cid.ProductName, sizeof(card->SDRegisters.Cid.ProductName) - 1U, false,
                  product, sizeof(product));
    snprintf(model, size, "SD card %s", product);
}

oserr_t
SDStorageFillDescriptor(
    _In_ SDStorage_t*                 adapter,
    _In_ const SDStorageParameters_t* parameters)
{
    StorageDescriptor_t* descriptor = &adapter->Descriptor;
    const SDCard_t*      card = adapter->Card;
    oserr_t              oserr;

    descriptor->DeviceID = parameters->DeviceId;
    descriptor->DriverID = parameters->DriverId;
    descriptor->Flags = card->WriteProtected ? STORAGE_READONLY : 0;
    descriptor->SectorSize = SD_STORAGE_SECTOR_SIZE;
    descriptor->SectorCount = card->SectorCount;
    descriptor->SectorsPerCylinder = 0;
    descriptor->LUNCount = 1;
    __FormatModel(card, descriptor->Model, sizeof(descriptor->Model));
    oserr = SDStorageFormatCardSerial(
        card,
        SDStorageSerialSuffixNone,
        0,
        descriptor->Serial,
        sizeof(descriptor->Serial)
    );
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: formatting the serial failed: %u", parameters->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
SDStorageSetSerialSuffix(
    _In_ SDStorage_t*               adapter,
    _In_ enum SDStorageSerialSuffix suffix)
{
    char     serial[sizeof(adapter->Descriptor.Serial)];
    uint32_t suffixNumber;
    oserr_t  oserr;

    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }

    suffixNumber = adapter->MediaGeneration;
    if (suffix == SDStorageSerialSuffixDeviceId) {
        suffixNumber = (uint32_t)adapter->Descriptor.DeviceID;
    }
    oserr = SDStorageFormatCardSerial(adapter->Card, suffix, suffixNumber, serial, sizeof(serial));
    if (oserr != OS_EOK) {
        ERROR("SD storage %u: formatting the serial with suffix %u failed: %u",
              adapter->Descriptor.DeviceID, (unsigned int)suffix, oserr);
        return oserr;
    }
    memcpy(adapter->Descriptor.Serial, serial, sizeof(serial));
    return OS_EOK;
}
