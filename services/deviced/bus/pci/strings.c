/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 */

#include <bus/pci/strings.h>

// Stands for every value of a subclass or interface. A code is eight bits wide,
// so no code has this value.
#define __CODE_ANY 0x100U

/**
 * @brief The name of a PCI class code, or of all codes that match. SubClass and
 * Interface can be __CODE_ANY.
 */
struct __PciClassName {
    uint8_t     Class;
    uint16_t    SubClass;
    uint16_t    Interface;
    const char* Name;
};

// The first entry that matches gives the name. So an entry with __CODE_ANY
// comes after the entries it is the fallback for, and the last entry of a
// class names the subclasses that are not listed.
static const struct __PciClassName g_classNames[] = {
    // Devices defined before the PCI class code field.
    { 0x00,       0x00,       __CODE_ANY, "Non-VGA-Compatible devices" },
    { 0x00,       0x01,       __CODE_ANY, "VGA-Compatible Device" },
    { 0x00,       __CODE_ANY, __CODE_ANY, "Unclassified Device" },

    // Mass Storage Controller.
    { 0x01,       0x00,       __CODE_ANY, "SCSI Bus Controller" },
    { 0x01,       0x01,       __CODE_ANY, "IDE Controller" },
    { 0x01,       0x02,       __CODE_ANY, "Floppy Disk Controller" },
    { 0x01,       0x03,       __CODE_ANY, "IPI Bus Controller" },
    { 0x01,       0x04,       __CODE_ANY, "RAID Controller" },
    { 0x01,       0x05,       0x20,       "ATA Controller (Single DMA)" },
    { 0x01,       0x05,       __CODE_ANY, "ATA Controller (Chained DMA)" },
    { 0x01,       0x06,       0x00,       "Serial ATA (Vendor Specific Interface)" },
    { 0x01,       0x06,       __CODE_ANY, "Serial ATA (AHCI 1.0)" },
    { 0x01,       0x07,       __CODE_ANY, "Serial Attached SCSI (SAS)" },
    { 0x01,       0x80,       __CODE_ANY, "Other Mass Storage Controller" },
    { 0x01,       __CODE_ANY, __CODE_ANY, "Unclassified Mass Storage Controller" },

    // Network Controller.
    { 0x02,       0x00,       __CODE_ANY, "Ethernet Controller" },
    { 0x02,       0x01,       __CODE_ANY, "Token Ring Controller" },
    { 0x02,       0x02,       __CODE_ANY, "FDDI Controller" },
    { 0x02,       0x03,       __CODE_ANY, "ATM Controller" },
    { 0x02,       0x04,       __CODE_ANY, "ISDN Controller" },
    { 0x02,       0x05,       __CODE_ANY, "WorldFip Controller" },
    { 0x02,       0x06,       __CODE_ANY, "PICMG 2.14 Multi Computing" },
    { 0x02,       0x80,       __CODE_ANY, "Other Network Controller" },
    { 0x02,       __CODE_ANY, __CODE_ANY, "Unclassified Network Controller" },

    // Display Controller.
    { 0x03,       0x00,       0x00,       "VGA-Compatible Controller" },
    { 0x03,       0x00,       __CODE_ANY, "8512-Compatible Controller" },
    { 0x03,       0x01,       __CODE_ANY, "XGA Controller" },
    { 0x03,       0x02,       __CODE_ANY, "3D Controller (Not VGA-Compatible)" },
    { 0x03,       0x80,       __CODE_ANY, "Other Display Controller" },
    { 0x03,       __CODE_ANY, __CODE_ANY, "Unclassified Display Controller" },

    // Multimedia Controller.
    { 0x04,       0x00,       __CODE_ANY, "Video Device" },
    { 0x04,       0x01,       __CODE_ANY, "Audio Device" },
    { 0x04,       0x02,       __CODE_ANY, "Computer Telephony Device" },
    { 0x04,       0x03,       __CODE_ANY, "Flash Card Controller" },
    { 0x04,       0x80,       __CODE_ANY, "Other Multimedia Device" },
    { 0x04,       __CODE_ANY, __CODE_ANY, "Unclassified Multimedia Device" },

    // Memory Controller.
    { 0x05,       0x00,       __CODE_ANY, "RAM Controller" },
    { 0x05,       0x01,       __CODE_ANY, "Flash Controller" },
    { 0x05,       0x80,       __CODE_ANY, "Other Memory Controller" },
    { 0x05,       __CODE_ANY, __CODE_ANY, "Unclassified Memory Controller" },

    // Bridge Device.
    { 0x06,       0x00,       __CODE_ANY, "Host Bridge" },
    { 0x06,       0x01,       __CODE_ANY, "ISA Bridge" },
    { 0x06,       0x02,       __CODE_ANY, "EISA Bridge" },
    { 0x06,       0x03,       __CODE_ANY, "MCA Bridge" },
    { 0x06,       0x04,       0x00,       "PCI-to-PCI Bridge" },
    { 0x06,       0x04,       __CODE_ANY, "PCI-to-PCI Bridge (Subtractive Decode)" },
    { 0x06,       0x05,       __CODE_ANY, "PCMCIA Bridge" },
    { 0x06,       0x06,       __CODE_ANY, "NuBus Bridge" },
    { 0x06,       0x07,       __CODE_ANY, "CardBus Bridge" },
    { 0x06,       0x08,       __CODE_ANY, "RACEway Bridge" },
    { 0x06,       0x09,       0x40,       "PCI-to-PCI Bridge (Semi-Transparent, Primary)" },
    { 0x06,       0x09,       __CODE_ANY, "PCI-to-PCI Bridge (Semi-Transparent, Secondary)" },
    { 0x06,       0x0A,       __CODE_ANY, "InfiniBrand-to-PCI Host Bridge" },
    { 0x06,       0x80,       __CODE_ANY, "Other Bridge Device" },
    { 0x06,       __CODE_ANY, __CODE_ANY, "Unclassified Bridge Device" },

    // Simple Communication Controllers.
    { 0x07,       0x00,       0x00,       "Generic XT-Compatible Serial Controller" },
    { 0x07,       0x00,       0x01,       "16450-Compatible Serial Controller" },
    { 0x07,       0x00,       0x02,       "16550-Compatible Serial Controller" },
    { 0x07,       0x00,       0x03,       "16650-Compatible Serial Controller" },
    { 0x07,       0x00,       0x04,       "16750-Compatible Serial Controller" },
    { 0x07,       0x00,       0x05,       "16850-Compatible Serial Controller" },
    { 0x07,       0x00,       0x06,       "16950-Compatible Serial Controller" },
    { 0x07,       0x00,       __CODE_ANY, "Generic Serial Controller" },
    { 0x07,       0x01,       0x00,       "Parallel Port" },
    { 0x07,       0x01,       0x01,       "Bi-Directional Parallel Port" },
    { 0x07,       0x01,       0x02,       "ECP 1.X Compliant Parallel Port" },
    { 0x07,       0x01,       0x03,       "IEEE 1284 Controller" },
    { 0x07,       0x01,       0xFE,       "IEEE 1284 Target Device" },
    { 0x07,       0x01,       __CODE_ANY, "Unclassified Port" },
    { 0x07,       0x02,       __CODE_ANY, "Multiport Serial Controller" },
    { 0x07,       0x03,       0x00,       "Generic Modem" },
    { 0x07,       0x03,       0x01,       "Hayes Compatible Modem (16450-Compatible Interface)" },
    { 0x07,       0x03,       0x02,       "Hayes Compatible Modem (16550-Compatible Interface)" },
    { 0x07,       0x03,       0x03,       "Hayes Compatible Modem (16650-Compatible Interface)" },
    { 0x07,       0x03,       0x04,       "Hayes Compatible Modem (16750-Compatible Interface)" },
    { 0x07,       0x03,       __CODE_ANY, "Unclassified Modem" },
    { 0x07,       0x04,       __CODE_ANY, "IEEE 488.1/2 (GPIB) Controller" },
    { 0x07,       0x05,       __CODE_ANY, "Smart Card" },
    { 0x07,       0x80,       __CODE_ANY, "Other Communications Device" },
    { 0x07,       __CODE_ANY, __CODE_ANY, "Unclassified Communications Device" },

    // Base System Peripherals.
    { 0x08,       0x00,       0x00,       "Generic 8259 PIC" },
    { 0x08,       0x00,       0x01,       "ISA PIC" },
    { 0x08,       0x00,       0x02,       "EISA PIC" },
    { 0x08,       0x00,       0x10,       "I/O APIC Interrupt Controller" },
    { 0x08,       0x00,       0x20,       "I/O(x) APIC Interrupt Controller" },
    { 0x08,       0x00,       __CODE_ANY, "Unclassified ISA Device" },
    { 0x08,       0x01,       0x00,       "Generic 8237 DMA Controller" },
    { 0x08,       0x01,       0x01,       "ISA DMA Controller" },
    { 0x08,       0x01,       0x02,       "EISA DMA Controller" },
    { 0x08,       0x01,       __CODE_ANY, "Unclassified DMA Controller" },
    { 0x08,       0x02,       0x00,       "Generic 8254 System Timer" },
    { 0x08,       0x02,       0x01,       "ISA System Timer" },
    { 0x08,       0x02,       0x02,       "EISA System Timer" },
    { 0x08,       0x02,       __CODE_ANY, "Unclassified System Timer" },
    { 0x08,       0x03,       0x00,       "Generic RTC Controller" },
    { 0x08,       0x03,       __CODE_ANY, "ISA RTC Controller" },
    { 0x08,       0x04,       __CODE_ANY, "Generic PCI Hot-Plug Controller" },
    { 0x08,       0x80,       __CODE_ANY, "Other System Peripheral" },
    { 0x08,       __CODE_ANY, __CODE_ANY, "Unclassified System Peripheral" },

    // Input Devices.
    { 0x09,       0x00,       __CODE_ANY, "Keyboard Controller" },
    { 0x09,       0x01,       __CODE_ANY, "Digitizer" },
    { 0x09,       0x02,       __CODE_ANY, "Mouse Controller" },
    { 0x09,       0x03,       __CODE_ANY, "Scanner Controller" },
    { 0x09,       0x04,       0x00,       "Gameport Controller (Generic)" },
    { 0x09,       0x04,       __CODE_ANY, "Gameport Contrlller (Legacy)" },
    { 0x09,       0x80,       __CODE_ANY, "Other Input Controller" },
    { 0x09,       __CODE_ANY, __CODE_ANY, "Unclassified Input Controller" },

    // Docking Stations.
    { 0x0A,       0x00,       __CODE_ANY, "Generic Docking Station" },
    { 0x0A,       __CODE_ANY, __CODE_ANY, "Other Docking Station" },

    // Processors.
    { 0x0B,       0x00,       __CODE_ANY, "386 Processor" },
    { 0x0B,       0x01,       __CODE_ANY, "486 Processor" },
    { 0x0B,       0x02,       __CODE_ANY, "Pentium Processor" },
    { 0x0B,       0x10,       __CODE_ANY, "Alpha Processor" },
    { 0x0B,       0x20,       __CODE_ANY, "PowerPC Processor" },
    { 0x0B,       0x30,       __CODE_ANY, "MIPS Processor" },
    { 0x0B,       0x40,       __CODE_ANY, "Co-Processor" },
    { 0x0B,       __CODE_ANY, __CODE_ANY, "Unclassified Processor" },

    // Serial Bus Controllers.
    { 0x0C,       0x00,       0x00,       "IEEE 1394 Controller (FireWire)" },
    { 0x0C,       0x00,       __CODE_ANY, "IEEE 1394 Controller (1394 OpenHCI Spec)" },
    { 0x0C,       0x01,       __CODE_ANY, "ACCESS.bus" },
    { 0x0C,       0x02,       __CODE_ANY, "SSA" },
    { 0x0C,       0x03,       0x00,       "USB UHCI (Universal Host Controller)" },
    { 0x0C,       0x03,       0x10,       "USB OHCI (Open Host Controller)" },
    { 0x0C,       0x03,       0x20,       "USB EHCI (Intel Enhanced Host Controller)" },
    { 0x0C,       0x03,       0x30,       "USB XHCI (Intel xHanced Host Controller)" },
    { 0x0C,       0x03,       0x80,       "Other USB Controller" },
    { 0x0C,       0x03,       0xFE,       "USB (Not Host Controller)" },
    { 0x0C,       0x03,       __CODE_ANY, "Unclassified USB Controller" },
    { 0x0C,       0x04,       __CODE_ANY, "Fibre Channel" },
    { 0x0C,       0x05,       __CODE_ANY, "SMBus" },
    { 0x0C,       0x06,       __CODE_ANY, "InfiniBand" },
    { 0x0C,       0x07,       0x00,       "IPMI SMIC Interface" },
    { 0x0C,       0x07,       0x01,       "IPMI Kybd Controller Style Interface" },
    { 0x0C,       0x07,       0x02,       "IPMI Block Transfer Interface" },
    { 0x0C,       0x07,       __CODE_ANY, "Unclassified IPMI Controller" },
    { 0x0C,       0x08,       __CODE_ANY, "SERCOS Interface Standard (IEC 61491)" },
    { 0x0C,       0x09,       __CODE_ANY, "CANbus" },
    { 0x0C,       0x80,       __CODE_ANY, "Other Serial Bus Controllers" },
    { 0x0C,       __CODE_ANY, __CODE_ANY, "Unclassified Serial Bus Controllers" },

    // Wireless Controllers.
    { 0x0D,       0x00,       __CODE_ANY, "iRDA Compatible Controller" },
    { 0x0D,       0x01,       __CODE_ANY, "Consumer IR Controller" },
    { 0x0D,       0x10,       __CODE_ANY, "RF Controller" },
    { 0x0D,       0x11,       __CODE_ANY, "Bluetooth Controller" },
    { 0x0D,       0x12,       __CODE_ANY, "Broadband Controller" },
    { 0x0D,       0x20,       __CODE_ANY, "Ethernet Controller (802.11a)" },
    { 0x0D,       0x21,       __CODE_ANY, "Ethernet Controller (802.11b)" },
    { 0x0D,       0x80,       __CODE_ANY, "Other Wireless Controller" },
    { 0x0D,       __CODE_ANY, __CODE_ANY, "Unclassified Wireless Controller" },

    // Intelligent I/O Controllers.
    { 0x0E,       0x00,       0x00,       "Message FIFO" },
    { 0x0E,       0x00,       __CODE_ANY, "I20 Architecture" },
    { 0x0E,       0x80,       __CODE_ANY, "Other Intelligent I/O Controllers" },
    { 0x0E,       __CODE_ANY, __CODE_ANY, "Unclassified Intelligent I/O Controllers" },

    // Satellite Communication Controllers.
    { 0x0F,       0x01,       __CODE_ANY, "TV Controller" },
    { 0x0F,       0x02,       __CODE_ANY, "Audio Controller" },
    { 0x0F,       0x03,       __CODE_ANY, "Voice Controller" },
    { 0x0F,       0x04,       __CODE_ANY, "Data Controller" },
    { 0x0F,       0x80,       __CODE_ANY, "Other Communication Controller" },
    { 0x0F,       __CODE_ANY, __CODE_ANY, "Unclassified Communication Controller" },

    // Encryption/Decryption Controllers.
    { 0x10,       0x00,       __CODE_ANY, "Network and Computing Encryption/Decryption" },
    { 0x10,       0x10,       __CODE_ANY, "Entertainment Encryption/Decryption" },
    { 0x10,       0x80,       __CODE_ANY, "Other Encryption/Decryption" },
    { 0x10,       __CODE_ANY, __CODE_ANY, "Unclassified Encryption/Decryption" },

    // Data Collection and Signal Processing Controllers.
    { 0x11,       0x00,       __CODE_ANY, "DPIO Modules" },
    { 0x11,       0x01,       __CODE_ANY, "Performance Counters" },
    { 0x11,       0x10,       __CODE_ANY, "Communications Synchronization Plus Time and Frequency Test/Measurment" },
    { 0x11,       0x20,       __CODE_ANY, "Management Card" },
    { 0x11,       0x80,       __CODE_ANY, "Other Data Acquisition/Signal Processing Controller" },
    { 0x11,       __CODE_ANY, __CODE_ANY, "Unclassified Data Acquisition/Signal Processing Controller" },
};

static int
__CodeMatches(
    _In_ uint16_t expected,
    _In_ uint8_t  code)
{
    return expected == __CODE_ANY || expected == code;
}

const char*
PciToString(
    _In_ uint8_t Class,
    _In_ uint8_t SubClass,
    _In_ uint8_t Interface)
{
    for (size_t i = 0; i < SIZEOF_ARRAY(g_classNames); i++) {
        const struct __PciClassName* entry = &g_classNames[i];

        if (entry->Class == Class && __CodeMatches(entry->SubClass, SubClass) &&
            __CodeMatches(entry->Interface, Interface)) {
            return entry->Name;
        }
    }
    return "Unclassified Device";
}
