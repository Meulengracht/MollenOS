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
 * Ethernet driver for the Intel PCI Express gigabit controllers that Linux
 * drives with e1000e. See docs/e1000e-driver-design.md.
 *
 * The driver sets up the card and its PHY, registers a network adapter, and moves
 * frames between the card and the packet slots of the client. The card fills in
 * and checks TCP and UDP checksums. An interrupt tells the driver about finished
 * frames and link changes. Without the interrupt it falls back to polling.
 *
 * Each part of the driver has its own header, and this file ties them
 * together:
 *
 * - diagnostics.h  Extra logging for test images.
 * - family.h       What differs between the chips: one record per chip family.
 * - family-pch-phy.h
 *                  Access to the PHY of the I217, I218 and I219, for their family.
 * - interrupt.h    The interrupt and its fast handler.
 * - link.h         PHY setup, link reads and link changes.
 * - mac.h          The reset, the MAC address and the link settings of the MAC.
 * - mdio.h         Register access to the PHY over the management bus.
 * - process.h      Regular work: link reads, emptying the rings, interrupt
 *                  wake-ups and teardown retries.
 * - queues.h       The rings: setup, start and stop.
 * - registers.h    Register map, descriptor layouts and register access.
 * - transfer.h     Moving frames through the running rings.
 */

#ifndef __E1000E_H__
#define __E1000E_H__

#include <ddk/devices/bus.h>
#include <ds/list.h>

#include "../common/netadapter.h"
#include "diagnostics.h"
#include "family.h"
#include "interrupt.h"
#include "link.h"
#include "mac.h"
#include "mdio.h"
#include "process.h"
#include "queues.h"
#include "registers.h"
#include "transfer.h"

/**
 * Controller lifetime, protected by the adapter lock. Creation advances from
 * E1000E_STATE_NEW through E1000E_STATE_PREPARED and E1000E_STATE_MAPPED to
 * E1000E_STATE_READY. Failed creation leaves the last completed stage for
 * E1000eControllerDestroy. Registers stay mapped from E1000E_STATE_MAPPED
 * through E1000E_STATE_UNMAPPING, including a failed unmap.
 * E1000E_STATE_DESTROYED and E1000E_STATE_ABANDONED are final.
 */
enum E1000eState {
    // Zeroed storage.
    E1000E_STATE_NEW,
    // The PCI device is prepared. Registers are not mapped yet.
    E1000E_STATE_PREPARED,
    // Registers are mapped. Reset, PHY, DMA, interrupt or adapter setup may be
    // partial.
    E1000E_STATE_MAPPED,
    // The adapter is published and can carry frames.
    E1000E_STATE_READY,
    // The adapter is unpublished. The card must be reset before anything is
    // released.
    E1000E_STATE_STOPPING,
    // The card is reset. Remaining resource releases may be retried.
    E1000E_STATE_STOPPED,
    // The PCI device has stopped. Only the register mapping remains.
    E1000E_STATE_UNMAPPING,
    E1000E_STATE_DESTROYED,
    // The card stopped answering before a reset could be confirmed. Bus
    // mastering was turned off. The rings, the packet slots, the interrupt and
    // the register mapping are kept for good, in case the card can still reach
    // memory.
    E1000E_STATE_ABANDONED
};

/**
 * @brief State of one controller. The adapter lock serializes access.
 * Header links the controller into the list of main.c. Adapter is the handle
 * the common adapter code works with, and its Controller field points back at
 * this structure. Device is the PCI device description, which the module frees
 * after the controller is destroyed. Family is the record of the chip, set at
 * the start of creation. Registers is the mapped BAR0 window. Mac is the
 * station address read from the card. State is the controller lifetime.
 * Hardware says whether the card answers register reads. Bus gives the common
 * PHY code access to the management bus, and Phy is the PHY it found there.
 * PhyState says whether a family that has to bring up its PHY has done so.
 * Link is what the last link read found. Dma is the context the ring storage is
 * allocated from. The common code also maps the client slots through it
 * (EthernetDevice.Dma). Interrupt is the interrupt of the card, or its state
 * NONE while the driver polls. Queues holds the rings. Teardown holds the retry
 * schedule once a teardown attempt has failed. Diagnostics holds the totals of
 * a diagnostic build.
 */
struct E1000eController {
    element_t                Header;
    EthernetDevice_t         Adapter;
    BusDevice_t*             Device;
    const E1000eFamily_t*    Family;
    DeviceIo_t               Registers;
    uint8_t                  Mac[E1000E_MAC_ADDRESS_SIZE];
    enum E1000eState         State;
    enum E1000eHardwareState Hardware;
    MdioBus_t                Bus;
    PhyDevice_t              Phy;
    enum E1000ePhyState      PhyState;
    E1000eLink_t             Link;
    struct DMAContext*       Dma;
    E1000eInterrupt_t        Interrupt;
    E1000eQueues_t           Queues;
    E1000eTeardownRetry_t    Teardown;
    E1000eDiagnostics_t      Diagnostics;
};

/**
 * @brief Reset the card, read its MAC address, set up its PHY, open the DMA
 * context, set up the interrupt and publish the network adapter. The state must start out zeroed. If
 * this fails, the partial state is kept so E1000eControllerDestroy can clean it
 * up, and the step that failed is logged.
 * @param controller State protected by the adapter lock.
 * @param device PCI device description. It must stay valid until the
 *               controller is destroyed.
 * @return OS_EOK, OS_EBUSY if the controller has already left
 *         E1000E_STATE_NEW, OS_ENOTSUPPORTED if the chip or its BAR0 is not
 *         supported, or the status of the setup step that failed.
 */
__EXTERN oserr_t
E1000eControllerCreate(
    _InOut_ E1000eController_t* controller,
    _In_    BusDevice_t*        device);

/**
 * @brief Reset the card and release all resources. On failure the state is
 * kept so the call can be retried, and it then continues from the stage that
 * failed. A card that is gone cannot confirm the reset. It is given up in
 * E1000E_STATE_ABANDONED, and calling this again changes nothing.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK once the controller has reached E1000E_STATE_DESTROYED,
 *         OS_EDEVFAULT in E1000E_STATE_ABANDONED, otherwise the error of the
 *         step that has to be tried again.
 */
__EXTERN oserr_t
E1000eControllerDestroy(
    _InOut_ E1000eController_t* controller);

#endif //!__E1000E_H__
