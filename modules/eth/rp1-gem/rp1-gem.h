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
 * Ethernet driver for the Cadence GEM inside RP1, the I/O chip of the
 * Raspberry Pi 5, Pi 500 and Compute Module 5. See docs/rp1-gem-design.md.
 *
 * This is stage 3 of that design: the driver sets up the GEM, the MDIO port
 * and the PHY, publishes a network adapter and moves frames from the GEM
 * interrupt. Without the interrupt it falls back to polling.
 *
 * Each part of the driver has its own header, and this file ties them
 * together:
 *
 * - axi.h          AXI bus settings from firmware.
 * - diagnostics.h  Optional counters and logging for a diagnostic image.
 * - interrupt.h    The interrupt and its fast handler.
 * - mac.h          GEM identification, stop and setup.
 * - mdio.h         Register access to the PHY over the management bus.
 * - link.h         PHY link reads and the GEM speed and duplex settings.
 * - queues.h       The rings: setup, start, pause, resume and stop.
 * - transfer.h     Frames through the queues.
 * - process.h      Regular work: link polling, ring service, interrupt wake-ups
 *                  and teardown retries.
 * - registers.h    Register map and register access.
 */

#ifndef __RP1_GEM_H__
#define __RP1_GEM_H__

#include <ddk/devices/resources.h>

#include "../common/diagnostics.h"
#include "../common/firmware.h"
#include "../common/netadapter.h"
#include "axi.h"
#include "diagnostics.h"
#include "interrupt.h"
#include "link.h"
#include "mac.h"
#include "mdio.h"
#include "process.h"
#include "queues.h"
#include "registers.h"
#include "transfer.h"

// Firmware compatible string this driver supports.
#define RP1_GEM_COMPATIBLE "raspberrypi,rp1-gem"

// The name of the clock in "clock-names" whose rate sets the MDC divider.
#define RP1_GEM_PCLK_NAME "pclk"

/**
 * Controller lifetime, protected by the adapter lock. Creation advances from
 * RP1_GEM_STATE_NEW through RP1_GEM_STATE_PREPARED and RP1_GEM_STATE_MAPPED to
 * RP1_GEM_STATE_READY. Failed creation leaves the last completed stage for
 * Rp1GemControllerDestroy. Registers stay mapped from RP1_GEM_STATE_MAPPED
 * through RP1_GEM_STATE_UNMAPPING, including a failed unmap.
 * RP1_GEM_STATE_DESTROYED is final.
 */
enum Rp1GemState {
    RP1_GEM_STATE_NEW,
    // The platform device is prepared. Registers are not mapped yet.
    RP1_GEM_STATE_PREPARED,
    // Registers are mapped. MAC, MDIO or PHY setup may be partial.
    RP1_GEM_STATE_MAPPED,
    // The adapter is published and can carry frames.
    RP1_GEM_STATE_READY,
    // The adapter is unpublished. The queues must stop before anything is released.
    RP1_GEM_STATE_STOPPING,
    // The MAC has stopped. Remaining resource releases may be retried.
    RP1_GEM_STATE_STOPPED,
    // The platform device has stopped. Only the register mapping remains.
    RP1_GEM_STATE_UNMAPPING,
    RP1_GEM_STATE_DESTROYED
};

/**
 * @brief State of one RP1 GEM controller. The adapter lock serializes access.
 * Adapter is the handle the common adapter code works with, and its
 * Controller field points back at this structure. Device is the platform
 * device description, which the module frees after the controller is
 * destroyed. Registers is the mapped register window. Configuration is what
 * firmware said about the PHY and its wiring, Axi the AXI settings from the
 * firmware node, and Mac the address in use. PclkIndex is the position of
 * pclk in the node's "clock-names", and so in its "clocks". MdcDivider is the
 * NCFGR.CLK value picked from the pclk rate. Hardware is what the GEM was built with.
 * Mdio and Bus give the common PHY code access to the management bus. Phy.Bus
 * is set when PHY initialization begins, including failed attempts. Cleanup
 * clears it after attempting PhyStop, once the queues have stopped.
 * Dma is the context the queue storage is allocated from. The common code
 * also maps the client slots through it (EthernetDevice.Dma). Interrupt is
 * the GEM interrupt, or its state NONE while the driver polls.
 * State is the controller lifetime. Teardown holds the retry schedule once a
 * teardown attempt has failed.
 */
struct Rp1GemController {
    EthernetDevice_t                   Adapter;
    Device_t*                          Device;
    DeviceIo_t                         Registers;
    EthernetFirmware_t                 Configuration;
    Rp1GemAxi_t                        Axi;
    uint8_t                            Mac[RP1_GEM_MAC_ADDRESS_SIZE];
    uint32_t                           PclkIndex;
    uint32_t                           MdcDivider;
    enum Rp1GemState                   State;
    Rp1GemHardware_t                   Hardware;
    Rp1GemMdio_t                       Mdio;
    MdioBus_t                          Bus;
    PhyDevice_t                        Phy;
    Rp1GemLink_t                       Link;
    struct DMAContext*                 Dma;
    Rp1GemQueues_t                     Queues;
    Rp1GemInterrupt_t                  Interrupt;
    Rp1GemTeardownRetry_t              Teardown;
#ifdef VALI_ETHERNET_DIAGNOSTICS
    Rp1GemDiagnostics_t                Diagnostics;
#endif
};

/**
 * @brief Check whether a device is an RP1 GEM this driver supports.
 * @param device Device description from the device manager.
 * @return true for a valid platform device whose compatible list holds
 *         RP1_GEM_COMPATIBLE.
 */
__EXTERN bool
Rp1GemMatchesDevice(
    _In_ const Device_t* device);

/**
 * @brief Set up the GEM, its MDIO port and the PHY, open the DMA context and
 * publish the network adapter. The state must start out zeroed. If this fails, the partial state is kept so Rp1GemControllerDestroy
 * can clean it up, and the step that failed is logged.
 * @param controller State protected by the adapter lock.
 * @param device Platform device description. It must stay valid until the
 *               controller is destroyed.
 * @return OS_EOK, OS_EBUSY if the controller has already left
 *         RP1_GEM_STATE_NEW, OS_ENOTSUPPORTED if the device or its wiring is
 *         not supported, or the status of the setup step that failed.
 */
__EXTERN oserr_t
Rp1GemControllerCreate(
    _InOut_ Rp1GemController_t* controller,
    _In_    Device_t*           device);

/**
 * @brief Stop the GEM and release all resources. On failure the state is kept
 * so the call can be retried, and it then continues from the stage that failed.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK once the controller has reached RP1_GEM_STATE_DESTROYED,
 *         otherwise the error of the step that has to be tried again.
 */
__EXTERN oserr_t
Rp1GemControllerDestroy(
    _InOut_ Rp1GemController_t* controller);

#endif //!__RP1_GEM_H__
