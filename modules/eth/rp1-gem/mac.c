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
 * GEM identification, stop and setup. See mac.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <string.h>

#include "rp1-gem.h"

// Turns DCFG1.DBWDEF into the NCFGR.DBW value. Anything other than a 64-bit
// or 128-bit bus is treated as 32 bits, as in the Linux driver (macb_dbw).
static uint32_t
__BusWidth(
    _In_ uint32_t dcfg1)
{
    switch ((dcfg1 >> RP1_GEM_DCFG1_DBWDEF_SHIFT) & RP1_GEM_DCFG1_DBWDEF_MASK) {
        case RP1_GEM_DCFG1_DBWDEF_128:
            return RP1_GEM_DBW_128;
        case RP1_GEM_DCFG1_DBWDEF_64:
            return RP1_GEM_DBW_64;
        default:
            return RP1_GEM_DBW_32;
    }
}

oserr_t
Rp1GemMacIdentify(
    _InOut_ Rp1GemController_t* controller)
{
    Rp1GemHardware_t hardware = { 0 };
    uint32_t         idNumber;
    uint32_t         dcfg1;
    uint32_t         dcfg6;

    hardware.Mid = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_MID);
    idNumber = (hardware.Mid >> RP1_GEM_MID_IDNUM_SHIFT) & RP1_GEM_MID_IDNUM_MASK;
    if (idNumber < RP1_GEM_MID_IDNUM_GEM) {
        ERROR("RP1 GEM %u: MID 0x%08x names a MACB (ID %u), a GEM (ID %u or higher) is required",
            controller->Device->Id, hardware.Mid, idNumber, RP1_GEM_MID_IDNUM_GEM);
        return OS_ENOTSUPPORTED;
    }

    // RP1 sees host memory above 4 GiB, so 64-bit DMA addresses are required.
    dcfg6 = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_DCFG6);
    if (!(dcfg6 & RP1_GEM_DCFG6_DAW64)) {
        ERROR("RP1 GEM %u: DCFG6 0x%08x has no 64-bit DMA addressing", controller->Device->Id, dcfg6);
        return OS_ENOTSUPPORTED;
    }

    dcfg1 = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_DCFG1);
    hardware.QueueMask = 1U | (dcfg6 & RP1_GEM_DCFG6_QUEUE_MASK);
    hardware.BusWidth = __BusWidth(dcfg1);
    hardware.IsrClear = (dcfg1 & RP1_GEM_DCFG1_IRQCOR) ?
        RP1_GEM_ISR_CLEARED_BY_READ : RP1_GEM_ISR_CLEARED_BY_WRITE;
    hardware.State = RP1_GEM_HARDWARE_IDENTIFIED;

    ETHERNET_LOG("RP1 GEM hardware: MID=0x%08x DCFG1=0x%08x DCFG6=0x%08x queues=0x%x bus-width=%u isr-clear=%s",
        hardware.Mid, dcfg1, dcfg6, hardware.QueueMask, hardware.BusWidth,
        hardware.IsrClear == RP1_GEM_ISR_CLEARED_BY_READ ? "read" : "write");
    controller->Hardware = hardware;
    return OS_EOK;
}

/**
 * Disable every interrupt of every queue, then clear what is already pending.
 */
static oserr_t
__DisableInterrupts(
    _In_ Rp1GemController_t* controller)
{
    DeviceIo_t* registers = &controller->Registers;
    size_t      disable;
    size_t      status;
    oserr_t     result;

    for (uint32_t queue = 0; queue < RP1_GEM_MAX_QUEUES; queue++) {
        if (!(controller->Hardware.QueueMask & (1U << queue))) {
            continue;
        }

        disable = queue == 0 ? RP1_GEM_IDR : RP1_GEM_QUEUE_IDR(queue);
        status = queue == 0 ? RP1_GEM_ISR : RP1_GEM_QUEUE_ISR(queue);

        result = Rp1GemRegisterWrite(registers, disable, RP1_GEM_ALL_BITS);
        if (result != OS_EOK) {
            ERROR("RP1 GEM %u: disabling the interrupts of queue %u failed: %u",
                controller->Device->Id, queue, result);
            return result;
        }

        // The read clears ISR on a GEM built that way. Otherwise ones are
        // written to clear it.
        (void)Rp1GemRegisterRead(registers, status);
        if (controller->Hardware.IsrClear == RP1_GEM_ISR_CLEARED_BY_WRITE) {
            result = Rp1GemRegisterWrite(registers, status, RP1_GEM_ALL_BITS);
            if (result != OS_EOK) {
                ERROR("RP1 GEM %u: clearing the interrupt status of queue %u failed: %u",
                    controller->Device->Id, queue, result);
                return result;
            }
        }
    }
    return OS_EOK;
}

/**
 * Ask the transmitter to halt and wait until it reports that it has stopped.
 * The halt lets the frame it is sending finish.
 */
static oserr_t
__HaltTransmitter(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            control)
{
    DeviceIo_t* registers = &controller->Registers;
    uint32_t    waited = 0;
    uint32_t    tsr;
    oserr_t     status;

    status = Rp1GemRegisterWrite(registers, RP1_GEM_NCR, control | RP1_GEM_NCR_THALT);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: requesting the transmitter halt failed: %u", controller->Device->Id, status);
        return status;
    }

    while (1) {
        tsr = Rp1GemRegisterRead(registers, RP1_GEM_TSR);
        if (!(tsr & RP1_GEM_TSR_TGO)) {
            return OS_EOK;
        }

        if (waited >= RP1_GEM_TX_HALT_TIMEOUT_US) {
            ERROR("RP1 GEM %u: the transmitter still runs %u us after the halt request, TSR=0x%08x",
                controller->Device->Id, waited, tsr);
            return OS_ETIMEOUT;
        }

        status = DDKStallUs(RP1_GEM_TX_HALT_STEP_US);
        if (status != OS_EOK) {
            ERROR("RP1 GEM %u: waiting for the transmitter halt failed: %u", controller->Device->Id, status);
            return status;
        }
        waited += RP1_GEM_TX_HALT_STEP_US;
    }
}

oserr_t
Rp1GemMacStop(
    _InOut_ Rp1GemController_t* controller)
{
    DeviceIo_t* registers = &controller->Registers;
    uint32_t    control;
    oserr_t     status;

    // Mask first, so no cause fires while the engines stop.
    status = __DisableInterrupts(controller);
    if (status != OS_EOK) {
        return status;
    }

    control = Rp1GemRegisterRead(registers, RP1_GEM_NCR);
    if (control & RP1_GEM_NCR_TE) {
        status = __HaltTransmitter(controller, control);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The receiver gets a fixed wait to finish the frame it is writing. The
    // wait also runs when only the transmitter is still on. A stop that failed
    // after switching the receiver off leaves that state behind, and its retry
    // must not skip the wait.
    if (control & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)) {
        if (control & RP1_GEM_NCR_RE) {
            status = Rp1GemRegisterWrite(registers, RP1_GEM_NCR, control & ~RP1_GEM_NCR_RE);
            if (status != OS_EOK) {
                ERROR("RP1 GEM %u: switching the receiver off failed: %u", controller->Device->Id, status);
                return status;
            }
        }

        status = DDKStallUs(RP1_GEM_RX_STOP_WAIT_US);
        if (status != OS_EOK) {
            ERROR("RP1 GEM %u: waiting for the receiver to stop failed: %u", controller->Device->Id, status);
            return status;
        }
    }

    // Keep only the MDIO port. This switches the transmitter off and drops
    // the halt request along with it.
    control &= RP1_GEM_NCR_MPE;
    status = Rp1GemRegisterWrite(registers, RP1_GEM_NCR, control);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: switching the transmitter off failed: %u", controller->Device->Id, status);
        return status;
    }

    // The read back also makes sure the posted write has reached the GEM.
    control = Rp1GemRegisterRead(registers, RP1_GEM_NCR);
    if (control & (RP1_GEM_NCR_TE | RP1_GEM_NCR_RE)) {
        ERROR("RP1 GEM %u: NCR reads back as 0x%08x after the stop", controller->Device->Id, control);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

/**
 * Write a register and check that the bits in mask read back as written. The
 * read also makes sure the posted write has reached the GEM. Registers with
 * bits that the driver does not control are checked with a narrower mask.
 */
static oserr_t
__WriteAndVerify(
    _In_ Rp1GemController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            value,
    _In_ uint32_t            mask)
{
    uint32_t readback;
    oserr_t  status;

    status = Rp1GemRegisterWrite(&controller->Registers, offset, value);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: writing 0x%08x to register 0x%zx failed: %u",
            controller->Device->Id, value, offset, status);
        return status;
    }

    readback = Rp1GemRegisterRead(&controller->Registers, offset);
    if ((readback & mask) != (value & mask)) {
        ERROR("RP1 GEM %u: register 0x%zx reads back as 0x%08x after writing 0x%08x",
            controller->Device->Id, offset, readback, value);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

oserr_t
Rp1GemMacInitialize(
    _InOut_ Rp1GemController_t* controller)
{
    DeviceIo_t*    registers = &controller->Registers;
    const uint8_t* mac = controller->Mac;
    uint32_t       usrio;
    uint32_t       config;
    uint32_t       moderation;
    oserr_t        status;

    // Leave everything off and clear the statistics counters, as the Linux
    // driver does (macb_reset_hw). CLRSTAT does not stay set.
    status = Rp1GemRegisterWrite(registers, RP1_GEM_NCR, RP1_GEM_NCR_CLRSTAT);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: clearing the network control register failed: %u", controller->Device->Id, status);
        return status;
    }

    status = Rp1GemRegisterWrite(registers, RP1_GEM_TSR, RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: clearing the transmit status failed: %u", controller->Device->Id, status);
        return status;
    }

    status = Rp1GemRegisterWrite(registers, RP1_GEM_RSR, RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: clearing the receive status failed: %u", controller->Device->Id, status);
        return status;
    }

    status = __DisableInterrupts(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The PHY adds both RGMII clock delays (rgmii-id), so the MAC only has
    // to select the RGMII interface. Linux writes USRIO the same way and never
    // reads it back. RP1 has no other interface for the MAC, and on a Compute
    // Module 5 USRIO reads back 0 after this write, so a readback that differs
    // is only traced.
    status = Rp1GemRegisterWrite(registers, RP1_GEM_USRIO, RP1_GEM_USRIO_RGMII);
    if (status != OS_EOK) {
        ERROR("RP1 GEM %u: selecting the RGMII interface failed: %u", controller->Device->Id, status);
        return status;
    }
    
    usrio = Rp1GemRegisterRead(registers, RP1_GEM_USRIO);
    if ((usrio & RP1_GEM_USRIO_RGMII) == 0) {
        TRACE("RP1 GEM %u: USRIO reads back as 0x%08x, the RGMII bit is not kept",
            controller->Device->Id, usrio);
    }

    status = Rp1GemAxiApply(registers, &controller->Axi);
    if (status != OS_EOK) {
        return status;
    }

    // Let a burst of frames share one interrupt in each direction, with the
    // same wait as the Linux driver (gem_init_intmod).
    moderation = RP1_GEM_INTERRUPT_MODERATION_US * 1000U / RP1_GEM_INTMOD_STEP_NS;
    status = __WriteAndVerify(controller, RP1_GEM_INTMOD,
        moderation | moderation << RP1_GEM_INTMOD_TX_SHIFT, RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }

    // Speed and duplex bits stay clear until the PHY reports a link. Received
    // frames start RP1_GEM_RX_OFFSET bytes into their buffer and arrive
    // without their CRC. Broadcast frames are accepted, and other frames only
    // when they match the station address: copy-all, multicast hash and
    // unicast hash all stay off.
    config = (controller->MdcDivider << RP1_GEM_NCFGR_CLK_SHIFT) |
        (controller->Hardware.BusWidth << RP1_GEM_NCFGR_DBW_SHIFT) |
        (RP1_GEM_RX_OFFSET << RP1_GEM_NCFGR_RBOF_SHIFT) |
        RP1_GEM_NCFGR_DRFCS;
    status = __WriteAndVerify(controller, RP1_GEM_NCFGR, config, RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }
    memset(&controller->Link.Applied, 0, sizeof(controller->Link.Applied));

    // SA1B first. The address takes effect when SA1T is written.
    status = __WriteAndVerify(controller, RP1_GEM_SA1B,
        (uint32_t)mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24,
        RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteAndVerify(controller, RP1_GEM_SA1T, (uint32_t)mac[4] | (uint32_t)mac[5] << 8,
        RP1_GEM_ALL_BITS);
    if (status != OS_EOK) {
        return status;
    }

    // The MDC divider is in place, so the management port can go on.
    return __WriteAndVerify(controller, RP1_GEM_NCR, RP1_GEM_NCR_MPE,
        RP1_GEM_NCR_MPE | RP1_GEM_NCR_TE | RP1_GEM_NCR_RE);
}
