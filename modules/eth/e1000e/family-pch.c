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
 * The I217, I218 and I219, the Ethernet of Intel mainboards from 2013 on. See
 * family.h. The PHY is in family-pch-phy.h. This file holds the reset, the chip
 * fixes, the steps after a link change and the family records.
 *
 * Linux functions named in this file are in ich8lan.c of its e1000e driver
 * (6.12), unless another file is named. The driver has not run on one of these
 * chips yet, so each step names the function it was taken from.
 */

#include <ddk/utils.h>

#include "e1000e.h"
#include "family-pch-phy.h"

// Registers of the multicast filter (e1000_init_mac_params_ich8lan). These chips
// have fewer than the 82574L.
#define E1000E_PCH_MULTICAST_COUNT 32U

// Time without any register read after the reset bit was written
// (e1000_reset_hw_ich8lan).
#define E1000E_PCH_RESET_WAIT_US 20000U

// Word in the configuration space that says whether a reset is safe for the I219
// (PCICFG_DESC_RING_STATUS and FLUSH_DESC_REQUIRED in e1000.h). With the bit set,
// descriptors are left in a ring and must be emptied first.
#define E1000E_PCH_CONFIG_RING_STATUS          0xE4U
#define E1000E_PCH_CONFIG_RING_STATUS_LEFTOVER (1U << 8)

// Bytes of the dummy frame that empties the TX ring, and the time the card gets
// for it (e1000_flush_tx_ring in netdev.c).
#define E1000E_PCH_FLUSH_LENGTH      512U
#define E1000E_PCH_FLUSH_TX_WAIT_US  200U
// Time after each switch of the receiver while the RX ring is emptied
// (e1000_flush_rx_ring in netdev.c).
#define E1000E_PCH_FLUSH_RX_WAIT_US  100U

// Gap between two frames for each kind of link, in byte times
// (e1000_check_for_copper_link_ich8lan).
#define E1000E_PCH_GAP_10_HALF 0xFFU
#define E1000E_PCH_GAP_FULL    0x0CU
#define E1000E_PCH_GAP_DEFAULT 0x08U

// Values of the PHY's receive setting (E1000E_PCH_PHY_EMI_RECEIVE). FAST lowers
// the delay for 10 Mbit/s at half duplex.
#define E1000E_PCH_RECEIVE_FAST    0U
#define E1000E_PCH_RECEIVE_DEFAULT 1U

// Time before a clock of the PHY is turned off, at 10 and 100 Mbit/s and at
// 1000 Mbit/s.
#define E1000E_PCH_CLOCK_GATE_SLOW 0x3E8U
#define E1000E_PCH_CLOCK_GATE_FAST 0xFAU

// Smallest pointer gap of the I219's transmit buffer at 1000 Mbit/s, and the
// whole register for the lower speeds.
#define E1000E_PCH_TX_GAP_MIN  0x18U
#define E1000E_PCH_TX_GAP_SLOW 0xC023U

// The K1 setting among the registers of the link between MAC and PHY, and the
// time a change of it needs (e1000_k1_workaround_lpt_lp).
#define E1000E_PCH_K1_CONFIG        7U
#define E1000E_PCH_K1_CONFIG_ENABLE 0x0002U
#define E1000E_PCH_K1_WAIT_US       10U
// Time an access to these registers takes (__e1000_read_kmrn_reg in phy.c).
#define E1000E_PCH_KMRN_WAIT_US     2U
// PHY revisions above this one do not need the timeout below.
#define E1000E_PCH_K1_LAST_REVISION 5U
// Time after which the PHY repeats a status message at 100 Mbit/s half duplex and
// at 10 Mbit/s, in steps of 10 us.
#define E1000E_PCH_INBAND_TIMEOUT_100 5U
#define E1000E_PCH_INBAND_TIMEOUT_10  50U

// Linux turns the power saving of the PCIe link off for other chips only. The
// board records of these chips do not have FLAG2_DISABLE_ASPM_L0S or
// FLAG2_DISABLE_ASPM_L1.
static void
__DisableLinkPowerSaving(
    _In_ E1000eController_t* controller)
{
    (void)controller;
}

static bool
__IsGone(
    _In_ E1000eController_t* controller)
{
    return E1000eRegisterRead(&controller->Registers, E1000E_STATUS) == E1000E_ALL_BITS;
}

/**
 * Read whether the card has descriptors left that must be emptied before a reset.
 * If the read fails, a reset without this step is still better than a card that
 * goes on, so the answer is then no. The failed read is logged.
 */
static bool
__HasLeftovers(
    _In_ E1000eController_t* controller)
{
    uint32_t value;
    oserr_t  status;

    status = E1000eConfigRead(controller, E1000E_PCH_CONFIG_RING_STATUS, sizeof(uint16_t), &value);
    return status == OS_EOK && (value & E1000E_PCH_CONFIG_RING_STATUS_LEFTOVER);
}

/**
 * Empty the TX ring by handing the card one more descriptor. It points at the
 * ring itself, as only the read of a descriptor matters. It does not mark the end
 * of a frame and asks for no report (e1000_flush_tx_ring in netdev.c).
 */
static oserr_t
__FlushTransmit(
    _In_ E1000eController_t* controller)
{
    E1000eTransmitDescriptor_t* descriptor;
    uint32_t                    tail;
    oserr_t                     status;

    // The tail register is the first descriptor the card was not given. Slots of a
    // batch that never ended can be in the ring from there on. They are forgotten
    // after the reset, so their descriptors may be overwritten.
    tail = E1000eRegisterRead(&controller->Registers, E1000E_TDT);
    if (tail >= E1000E_TX_COUNT) {
        ERROR("e1000e %u: the TX ring cannot be emptied before the reset, TDT=0x%08x",
            controller->Device->Base.Id, tail);
        return OS_EDEVFAULT;
    }

    status = E1000eMacModify(controller, E1000E_TCTL, 0, E1000E_TCTL_EN);
    if (status != OS_EOK) {
        return status;
    }

    descriptor = E1000eQueuesTransmitDescriptor(controller, tail);
    descriptor->Address = controller->Queues.Storage.Address + E1000E_TX_RING_OFFSET;
    descriptor->Command = E1000E_PCH_FLUSH_LENGTH | E1000E_TX_IFCS;
    descriptor->Status = 0;

    // The register write has a memory barrier in front of it, so the card finds the
    // descriptor complete.
    status = E1000eMacWrite(controller, E1000E_TDT, (tail + 1) % E1000E_TX_COUNT);
    if (status != OS_EOK) {
        return status;
    }
    return E1000eWaitUs(E1000E_PCH_FLUSH_TX_WAIT_US);
}

/**
 * Empty the RX ring: change the thresholds of the ring, and turn the receiver on
 * for a moment so that they take effect (e1000_flush_rx_ring in netdev.c).
 */
static oserr_t
__FlushReceive(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = E1000eMacModify(controller, E1000E_RCTL, E1000E_RCTL_EN, 0);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    status = E1000eWaitUs(E1000E_PCH_FLUSH_RX_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacModify(controller, E1000E_RXDCTL, E1000E_RXDCTL_LOW_BITS, E1000E_RXDCTL_FLUSH);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eMacModify(controller, E1000E_RCTL, 0, E1000E_RCTL_EN);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    return E1000eWaitUs(E1000E_PCH_FLUSH_RX_WAIT_US);
}

/**
 * Turn the receiver and the transmitter off again after the rings were emptied,
 * and give them the same time as before.
 */
static oserr_t
__StopEngines(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = E1000eMacModify(controller, E1000E_RCTL, E1000E_RCTL_EN, 0);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eMacModify(controller, E1000E_TCTL, E1000E_TCTL_EN, 0);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    return E1000eWaitUs(E1000E_ENGINE_STOP_WAIT_US);
}

/**
 * Empty both rings if the card says that a reset would hang it. The RX ring is
 * only emptied when the TX ring was not the reason (e1000_flush_desc_rings in
 * netdev.c).
 * @return OS_EOK once the card can be reset, also if the rings could not be
 *         emptied. Otherwise the error that kept an engine on.
 */
static oserr_t
__FlushRings(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    // Without a ring there is nothing to empty.
    if (E1000eRegisterRead(&controller->Registers, E1000E_TDLEN) == 0 || !__HasLeftovers(controller)) {
        return OS_EOK;
    }

    // The rings that the machine's firmware left behind are not in memory of this
    // driver, and the card may not do DMA yet. The first reset of Linux does not
    // empty them either.
    if (controller->Queues.Storage.Buffer == NULL) {
        WARNING("e1000e %u: the firmware left descriptors in the rings of the card, resetting anyway",
            controller->Device->Base.Id);
        return OS_EOK;
    }

    NOTICE("e1000e %u: emptying the rings before the reset", controller->Device->Base.Id);
    status = __FlushTransmit(controller);
    if (status == OS_EOK && __HasLeftovers(controller)) {
        status = __FlushReceive(controller);
    }

    // A card whose rings could not be emptied is reset anyway. The reset is what
    // stops it, and E1000eMacReset checks whether it did.
    if (status != OS_EOK) {
        WARNING("e1000e %u: emptying the rings before the reset failed (%u), resetting anyway",
            controller->Device->Base.Id, status);
    }
    return __StopEngines(controller);
}

/**
 * Split the packet memory as Linux does (e1000e_reset in netdev.c, with the pba
 * value of the board records), and empty the rings of an I219.
 */
static oserr_t
__PrepareReset(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    // E1000eMacReset finds out that the card is gone. Until then every register
    // reads as all ones, and none of the steps would make sense.
    if (__IsGone(controller)) {
        return OS_EOK;
    }

    status = E1000eMacWrite(controller, E1000E_PBA, E1000E_PBA_RX_26);
    if (status != OS_EOK || controller->Family->Generation < E1000E_GENERATION_SPT) {
        return status;
    }

    status = E1000eMacModify(controller, E1000E_FEXTNVM11, 0, E1000E_FEXTNVM11_DISABLE_MULR_FIX);
    if (status != OS_EOK) {
        return status;
    }
    return __FlushRings(controller);
}

/**
 * Reset the MAC, and the PHY together with it if the driver has brought up the PHY
 * and the ME allows it (e1000_reset_hw_ich8lan). A reset of the MAC alone still
 * stops the card.
 */
static oserr_t
__ResetChip(
    _In_ E1000eController_t* controller)
{
    // The flag is only asked for below, for a PHY the driver has brought up.
    oserr_t  lockStatus = OS_ENOTSUPPORTED;
    uint32_t reset = E1000E_CTRL_RST;
    oserr_t  status;

    if (__IsGone(controller)) {
        return OS_EOK;
    }

    // A PHY that was never brought up is left to the ME, which may be the reason
    // why the setup failed. That was logged then.
    if (controller->PhyState == E1000E_PHY_PREPARED) {
        status = E1000ePchPhyCheckReset(controller);
        if (status == OS_EOK) {
            reset |= E1000E_CTRL_PHY_RST;
        } else if (status == OS_EBUSY) {
            WARNING("e1000e %u: the management engine forbids a reset of the PHY, resetting the MAC alone",
                controller->Device->Base.Id);
        } else {
            return status;
        }

        // The flag keeps the ME from the PHY during the reset. A reset without
        // it is still better than no reset, and Linux goes on as well.
        lockStatus = E1000ePchPhyLock(controller);
        if (lockStatus != OS_EOK) {
            WARNING("e1000e %u: resetting without the PHY access flag (%u)", controller->Device->Base.Id, lockStatus);
        }
    }

    // No register may be read until the reset is over, as that hangs the chip. The
    // reset also clears the PHY access flag, so there is no unlock.
    status = E1000eMacModify(controller, E1000E_CTRL, 0, reset);
    if (status != OS_EOK) {
        // There was no reset, so the flag is still set.
        return lockStatus == OS_EOK ? E1000ePchPhyUnlockAfter(controller, status) : status;
    }
    status = E1000eWaitUs(E1000E_PCH_RESET_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }

    // The link settings are gone now, and the PHY negotiates again.
    E1000eLinkForget(controller);
    if (reset & E1000E_CTRL_PHY_RST) {
        // The card has stopped either way, so a failure here does not fail the
        // reset. Linux ignores it too (e1000e_reset in netdev.c). A PHY that
        // cannot be used fails RestartPhy.
        status = E1000ePchPhyFinishReset(controller);
        if (status != OS_EOK) {
            WARNING("e1000e %u: writing the PHY settings after the reset failed: %u",
                controller->Device->Base.Id, status);
        }
    }
    return E1000eMacModify(controller, E1000E_KABGTXD, 0, E1000E_KABGTXD_BIAS);
}

// The fixes Linux applies to all of these chips (e1000_initialize_hw_bits_ich8lan,
// e1000_init_hw_ich8lan). Intel does not document what most of the bits do. The
// TXDCTL values are the same for both queues, although the driver uses only one.
// Linux writes ones to all bits of GCR above the "no snoop" bits
// (e1000e_set_pcie_no_snoop in mac.c). EXTEN is clear after a reset. It is
// cleared here too, as the driver needs the legacy receive descriptors.
static const E1000eRegisterFix_t g_fixes[] = {
    { E1000E_CTRL_EXT, 0, E1000E_CTRL_EXT_BIT22 | E1000E_CTRL_EXT_PHYPDEN | E1000E_CTRL_EXT_RO_DIS },
    { E1000E_TXDCTL,   E1000E_TXDCTL_WTHRESH_MASK | E1000E_TXDCTL_PTHRESH_MASK,
        E1000E_TXDCTL_COUNT_DESC | E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_PREFETCH_31 },
    { E1000E_TXDCTL1,  E1000E_TXDCTL_WTHRESH_MASK | E1000E_TXDCTL_PTHRESH_MASK,
        E1000E_TXDCTL_COUNT_DESC | E1000E_TXDCTL_ONE_BY_ONE | E1000E_TXDCTL_PREFETCH_31 },
    { E1000E_TARC0,    0, (1U << 23) | (1U << 24) | (1U << 26) | (1U << 27) },
    { E1000E_RFCTL,    E1000E_RFCTL_EXTEN, E1000E_RFCTL_NFSW_DIS | E1000E_RFCTL_NFSR_DIS },
    { E1000E_PBECCSTS, 0, E1000E_PBECCSTS_ENABLE },
    { E1000E_CTRL,     0, E1000E_CTRL_MEHE },
    { E1000E_GCR,      E1000E_GCR_NO_SNOOP_MASK, ~E1000E_GCR_NO_SNOOP_MASK }
};

// Two more for the first I219: against corrupted data, and against a hang that
// comes from three open DMA requests for sending, so the card gets two
// (e1000_configure_tx in netdev.c).
static const E1000eRegisterFix_t g_sptFixes[] = {
    { E1000E_IOSFPC, 0,         E1000E_IOSFPC_BIT16 },
    { E1000E_TARC0,  3U << 28,  2U << 28 }
};

// With an INTx interrupt every I219 needs two clocks kept on (e1000e_reset in
// netdev.c).
static const E1000eRegisterFix_t g_lineFixes[] = {
    { E1000E_FEXTNVM7, 0, E1000E_FEXTNVM7_SIDE_CLK_UNGATE },
    { E1000E_FEXTNVM9, 0, E1000E_FEXTNVM9_CLKGATE_DIS | E1000E_FEXTNVM9_CLKREQ_DIS }
};

// Against lost frames from Tiger Point on (e1000_init_hw_ich8lan).
static const E1000eRegisterFix_t g_tgpFixes[] = {
    { E1000E_FFLT_DBG, 0, E1000E_FFLT_DBG_DMA_CLOCK_ON }
};

/**
 * Set up the arbitration of transmit queue 1, which depends on whether the card
 * may have several DMA requests open (e1000_initialize_hw_bits_ich8lan).
 */
static oserr_t
__SetupArbitration(
    _In_ E1000eController_t* controller)
{
    uint32_t transmit = E1000eRegisterRead(&controller->Registers, E1000E_TCTL);
    uint32_t set = (1U << 24) | (1U << 26) | (1U << 30);

    if (!(transmit & E1000E_TCTL_MULR)) {
        set |= 1U << 28;
    }
    return E1000eMacModify(controller, E1000E_TARC1, 1U << 28, set);
}

static bool
__UsesInterruptLine(
    _In_ const E1000eController_t* controller)
{
    return controller->Interrupt.State == E1000E_INTERRUPT_ENABLED &&
           controller->Interrupt.Shared.Mode == INTERRUPT_STRATEGY_INTx;
}

static oserr_t
__ApplyFixes(
    _In_ E1000eController_t* controller)
{
    enum E1000eGeneration generation = controller->Family->Generation;
    oserr_t               status;

    status = E1000eMacApplyFixes(controller, g_fixes, sizeof(g_fixes) / sizeof(g_fixes[0]));
    if (status != OS_EOK) {
        return status;
    }

    status = __SetupArbitration(controller);
    if (status != OS_EOK) {
        return status;
    }

    if (generation == E1000E_GENERATION_SPT) {
        status = E1000eMacApplyFixes(controller, g_sptFixes, sizeof(g_sptFixes) / sizeof(g_sptFixes[0]));
        if (status != OS_EOK) {
            return status;
        }
    }

    if (generation >= E1000E_GENERATION_TGP) {
        status = E1000eMacApplyFixes(controller, g_tgpFixes, sizeof(g_tgpFixes) / sizeof(g_tgpFixes[0]));
        if (status != OS_EOK) {
            return status;
        }
    }

    // The interrupt is set up after the first reset. Every start resets the card
    // again and comes through here with the interrupt in place.
    if (generation >= E1000E_GENERATION_SPT && __UsesInterruptLine(controller)) {
        return E1000eMacApplyFixes(controller, g_lineFixes, sizeof(g_lineFixes) / sizeof(g_lineFixes[0]));
    }
    return OS_EOK;
}

/**
 * Write the K1 setting of the link between MAC and PHY. The PHY must be reserved
 * (__e1000_write_kmrn_reg in phy.c).
 */
static oserr_t
__WriteK1(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            value)
{
    oserr_t status;

    status = E1000eMacWrite(controller, E1000E_KMRNCTRLSTA,
        (E1000E_PCH_K1_CONFIG << E1000E_KMRNCTRLSTA_NUMBER_SHIFT) | value);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    return E1000eWaitUs(E1000E_PCH_KMRN_WAIT_US);
}

/**
 * Read the K1 setting of the link between MAC and PHY. The PHY must be reserved
 * (__e1000_read_kmrn_reg in phy.c).
 */
static oserr_t
__ReadK1(
    _In_  E1000eController_t* controller,
    _Out_ uint32_t*           valueOut)
{
    oserr_t status;

    status = __WriteK1(controller, E1000E_KMRNCTRLSTA_READ);
    if (status != OS_EOK) {
        return status;
    }
    *valueOut = E1000eRegisterRead(&controller->Registers, E1000E_KMRNCTRLSTA) & E1000E_KMRNCTRLSTA_DATA_MASK;
    return OS_EOK;
}

/**
 * At 1000 Mbit/s: keep the PLL clock on. K1 has to be off while that changes. The
 * PHY must be reserved.
 */
static oserr_t
__KeepClockOn(
    _In_ E1000eController_t* controller)
{
    uint32_t value;
    oserr_t  status;

    status = __ReadK1(controller, &value);
    if (status != OS_EOK) {
        return status;
    }
    status = __WriteK1(controller, value & ~E1000E_PCH_K1_CONFIG_ENABLE);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_K1_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eMacModify(controller, E1000E_FEXTNVM6, 0, E1000E_FEXTNVM6_REQ_PLL_CLK);
    if (status != OS_EOK) {
        return status;
    }
    return __WriteK1(controller, value);
}

/**
 * The I218 can miss the end of DMA requests when K1 is on at 1000 Mbit/s, and
 * then receives nothing more. At 10 Mbit/s and at 100 Mbit/s half duplex, timeouts
 * have to change so that sending does not hang (e1000_k1_workaround_lpt_lp).
 */
static oserr_t
__FixK1(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    uint32_t revision = controller->Phy.Id & E1000E_PCH_PHY_REVISION_MASK;
    uint32_t clear = E1000E_FEXTNVM6_REQ_PLL_CLK;
    uint32_t set = 0;
    uint32_t timeout;
    oserr_t  status;

    if (link->Carrier && link->Speed == 1000) {
        status = E1000ePchPhyLock(controller);
        if (status != OS_EOK) {
            return status;
        }
        return E1000ePchPhyUnlockAfter(controller, __KeepClockOn(controller));
    }

    if (link->Carrier && revision <= E1000E_PCH_K1_LAST_REVISION &&
        !(link->Speed == 100 && link->FullDuplex)) {
        if (link->Speed == 100) {
            timeout = E1000E_PCH_INBAND_TIMEOUT_100;
            clear |= E1000E_FEXTNVM6_K1_ENTRY;
        } else {
            timeout = E1000E_PCH_INBAND_TIMEOUT_10;
            set = E1000E_FEXTNVM6_K1_ENTRY;
        }

        status = E1000ePchPhyLock(controller);
        if (status != OS_EOK) {
            return status;
        }
        status = E1000ePchPhyUnlockAfter(controller, E1000ePchPhyModify(
            controller,
            E1000E_PCH_PHY_INBAND,
            E1000E_PCH_PHY_INBAND_TIMEOUT_MASK,
            (uint16_t)(timeout << E1000E_PCH_PHY_INBAND_TIMEOUT_SHIFT)
        ));
        if (status != OS_EOK) {
            return status;
        }
    }
    return E1000eMacModify(controller, E1000E_FEXTNVM6, clear, set);
}

/**
 * Write the transmit buffer gap of an I219. The PHY must be reserved.
 */
static oserr_t
__SetupTransmitGap(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    uint16_t value;
    oserr_t  status;

    if (link->Speed != 1000) {
        return E1000ePchPhyWrite(controller, E1000E_PCH_PHY_TX_GAP, E1000E_PCH_TX_GAP_SLOW);
    }

    status = E1000ePchPhyRead(controller, E1000E_PCH_PHY_TX_GAP, &value);
    if (status != OS_EOK) {
        return status;
    }
    if ((value & E1000E_PCH_PHY_TX_GAP_MASK) >> E1000E_PCH_PHY_TX_GAP_SHIFT >= E1000E_PCH_TX_GAP_MIN) {
        return OS_EOK;
    }
    value &= (uint16_t)~E1000E_PCH_PHY_TX_GAP_MASK;
    value |= E1000E_PCH_TX_GAP_MIN << E1000E_PCH_PHY_TX_GAP_SHIFT;
    return E1000ePchPhyWrite(controller, E1000E_PCH_PHY_TX_GAP, value);
}

/**
 * Write the PHY settings that depend on the speed of a new link. The PHY must be
 * reserved.
 */
static oserr_t
__SetupPhyForLink(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    bool     slowest = link->Speed == 10 && !link->FullDuplex;
    uint16_t gate = link->Speed == 1000 ? E1000E_PCH_CLOCK_GATE_FAST : E1000E_PCH_CLOCK_GATE_SLOW;
    oserr_t  status;

    // The receive setting is behind the number and data registers
    // (e1000_write_emi_reg_locked).
    status = E1000ePchPhyWrite(controller, E1000E_PCH_PHY_EMI_NUMBER, E1000E_PCH_PHY_EMI_RECEIVE);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000ePchPhyWrite(controller, E1000E_PCH_PHY_EMI_DATA,
        slowest ? E1000E_PCH_RECEIVE_FAST : E1000E_PCH_RECEIVE_DEFAULT);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_CLOCK_GATE, E1000E_PCH_PHY_CLOCK_GATE_MASK, gate);
    if (status != OS_EOK) {
        return status;
    }

    if (link->Speed == 1000) {
        status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_LINK_POWER, 0,
            E1000E_PCH_PHY_LINK_POWER_CLOCK_REQUEST);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (controller->Family->Generation >= E1000E_GENERATION_SPT) {
        return __SetupTransmitGap(controller, link);
    }
    return OS_EOK;
}

/**
 * Set up the MAC and the PHY for a link that came up.
 */
static oserr_t
__LinkUp(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    uint32_t gap = E1000E_PCH_GAP_DEFAULT;
    uint32_t state;
    oserr_t  status;

    // The ME can keep the card from DMA for a while after the link came up. Linux
    // waits up to a second and then resets the PHY (e1000_watchdog_task in
    // netdev.c). This driver only names the state, as a reason for a transmitter
    // that hangs.
    state = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    if ((state & E1000E_STATUS_PCIM_STATE) &&
        (E1000eRegisterRead(&controller->Registers, E1000E_FWSM) & E1000E_FWSM_FW_VALID)) {
        WARNING("e1000e %u: the management engine keeps the card from DMA while the link comes up, STATUS=0x%08x",
            controller->Device->Base.Id, state);
    }

    if (link->Speed == 10 && !link->FullDuplex) {
        gap = E1000E_PCH_GAP_10_HALF;
    } else if (controller->Family->Generation >= E1000E_GENERATION_SPT && link->FullDuplex && link->Speed != 1000) {
        gap = E1000E_PCH_GAP_FULL;
    }
    status = E1000eMacModify(controller, E1000E_TIPG, E1000E_TIPG_IPGT_MASK, gap);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyUnlockAfter(controller, __SetupPhyForLink(controller, link));
}

/**
 * Do what Linux does after a link change (e1000_check_for_copper_link_ich8lan).
 * Energy-efficient Ethernet, pause frames and the latency report to the platform
 * are left out.
 */
static oserr_t
__LinkChanged(
    _In_ E1000eController_t*   controller,
    _In_ const struct PhyLink* link)
{
    uint32_t analog;
    oserr_t  status;

    if (link->Carrier) {
        status = __LinkUp(controller, link);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Against lost frames on the I217. Linux sets it for all of these chips.
    status = E1000eMacModify(controller, E1000E_FEXTNVM4, E1000E_FEXTNVM4_BEACON_MASK, E1000E_FEXTNVM4_BEACON_8_US);
    if (status != OS_EOK) {
        return status;
    }

    if (controller->Family->Generation == E1000E_GENERATION_LPT_LP) {
        return __FixK1(controller, link);
    }

    // The first I219 takes the K1 off setting from another register.
    if (controller->Family->Generation == E1000E_GENERATION_SPT) {
        analog = E1000eRegisterRead(&controller->Registers, E1000E_PCIEANACFG);
        return E1000eMacModify(controller, E1000E_FEXTNVM6, E1000E_FEXTNVM6_K1_OFF, analog & E1000E_FEXTNVM6_K1_OFF);
    }
    return OS_EOK;
}

/**
 * A memory error that the card could not correct leaves nothing to trust in it.
 * Linux resets the card (e1000_intr and e1000_intr_msi in netdev.c).
 */
static oserr_t
__CheckCauses(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            causes)
{
    uint32_t errors;

    if (!(causes & E1000E_ICR_ECCER)) {
        return OS_EOK;
    }

    errors = E1000eRegisterRead(&controller->Registers, E1000E_PBECCSTS);
    ERROR("e1000e %u: the card found errors in its memory, %u corrected and %u not, it needs a reset",
        controller->Device->Base.Id, errors & E1000E_PBECCSTS_CORRECTED_MASK,
        (errors & E1000E_PBECCSTS_UNCORRECTED_MASK) >> E1000E_PBECCSTS_UNCORRECTED_SHIFT);
    return OS_EDEVFAULT;
}

// The records differ only in name and generation.
#define __PCH_FAMILY(name, generation)                    \
    {                                                     \
        .Name = (name),                                   \
        .Generation = (generation),                       \
        .PhyAddress = E1000E_PCH_PHY_ADDRESS,             \
        .PhyId = E1000E_PCH_PHY_ID,                       \
        .PhyIdMask = E1000E_PCH_PHY_ID_MASK,              \
        .PhyOperations = &g_e1000ePchMdioOperations,      \
        .PhyResetMode = PhyResetModeNone,                 \
        .MulticastCount = E1000E_PCH_MULTICAST_COUNT,     \
        .ExtraCauses = E1000E_ICR_ECCER,                  \
        .DisableLinkPowerSaving = __DisableLinkPowerSaving, \
        .PreparePhy = E1000ePchPhyPrepare,                \
        .PrepareReset = __PrepareReset,                   \
        .ResetChip = __ResetChip,                         \
        .ApplyFixes = __ApplyFixes,                       \
        .TakeControl = E1000eMacTakeControl,              \
        .ReleaseControl = E1000eMacReleaseControl,        \
        .LockPhy = E1000ePchPhyLock,                      \
        .UnlockPhy = E1000ePchPhyUnlock,                  \
        .StartPhy = E1000ePchPhyStart,                    \
        .RestartPhy = E1000ePchPhyStart,                  \
        .LinkChanged = __LinkChanged,                     \
        .CheckCauses = __CheckCauses                      \
    }

const E1000eFamily_t g_e1000eFamilyLpt = __PCH_FAMILY("I217 or I218 (Lynx Point)", E1000E_GENERATION_LPT);
const E1000eFamily_t g_e1000eFamilyLptLp = __PCH_FAMILY("I218 (Lynx Point LP)", E1000E_GENERATION_LPT_LP);
const E1000eFamily_t g_e1000eFamilySpt = __PCH_FAMILY("I219 (Sunrise Point)", E1000E_GENERATION_SPT);
const E1000eFamily_t g_e1000eFamilyCnp = __PCH_FAMILY("I219 (Cannon Point)", E1000E_GENERATION_CNP);
const E1000eFamily_t g_e1000eFamilyTgp = __PCH_FAMILY("I219 (Tiger Point)", E1000E_GENERATION_TGP);
const E1000eFamily_t g_e1000eFamilyAdp = __PCH_FAMILY("I219 (Alder Point)", E1000E_GENERATION_ADP);
const E1000eFamily_t g_e1000eFamilyMtp = __PCH_FAMILY("I219 (Meteor Point)", E1000E_GENERATION_MTP);
