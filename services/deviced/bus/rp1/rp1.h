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
 * RP1 is a controller chip used on some Raspberry Pi boards. It connects to the
 * main system over PCI Express (PCIe), a link for connecting devices. The system
 * lists RP1 as one PCI device, while firmware describes its internal hardware
 * blocks in a device tree: a list of devices and resources supplied at startup.
 *
 * This header is all that code outside bus/rp1 needs. The records and the
 * functions of the bus itself are in bus/rp1/bus.h.
 */

#ifndef __DEVICED_RP1_H__
#define __DEVICED_RP1_H__

// Forward declarations
struct PciFunctionHandler;

// The PCI function handler of RP1. Service startup passes it to PciInitialize.
// PCI then calls it for each RP1 function it finds, and the handler creates
// the bus of that function and its child devices.
extern const struct PciFunctionHandler g_rp1PciHandler;

#endif //!__DEVICED_RP1_H__
