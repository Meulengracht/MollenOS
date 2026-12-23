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
 * Chip families. Controllers of one family are reset, fixed up and
 * reach their PHY in the same way. The rest of the driver only uses the family
 * record of a controller, and has no code for single chips.
 *
 * There are two groups. The 82574L and 82583V are cards of their own with the
 * PHY inside the chip. The I217, I218 and I219 are the Ethernet of Intel
 * mainboards. Their MAC is part of the chipset, which Intel calls the PCH, and
 * the PHY is a separate chip. The firmware of the chipset, the Intel Management
 * Engine (ME), can use the same PHY.
 */

#ifndef __E1000E_FAMILY_H__
#define __E1000E_FAMILY_H__

#include <os/osdefs.h>
#include <stdint.h>

#include "../common/phy.h"

DECL_STRUCT(E1000eController);

// PCI vendor ID of Intel.
#define E1000E_VENDOR_INTEL 0x8086U

/**
 * Chip generations, from old to new. The ones after the 82574L are chipsets, in
 * the order of the MAC types in Linux (enum e1000_mac_type). A chip fix often
 * applies from one generation on, so generations are compared with < and >=.
 */
enum E1000eGeneration {
    E1000E_GENERATION_82574,
    // Lynx Point: the I217, and the I218 with the device IDs 0x15A0 and 0x15A1.
    E1000E_GENERATION_LPT,
    // The other I218. Linux gives it the MAC type of Lynx Point and tells it apart
    // by device ID. Its PHY has an ultra low power state, and it needs a fix after
    // each link change.
    E1000E_GENERATION_LPT_LP,
    // Sunrise Point and later: I219.
    E1000E_GENERATION_SPT,
    // Cannon Point.
    E1000E_GENERATION_CNP,
    // Tiger Point.
    E1000E_GENERATION_TGP,
    // Alder Point.
    E1000E_GENERATION_ADP,
    // Meteor Point and later.
    E1000E_GENERATION_MTP
};

/**
 * State of the PHY of a family that has to bring it up (PreparePhy).
 */
enum E1000ePhyState {
    // PreparePhy has not succeeded. A reset of the card must leave the PHY alone,
    // as the ME may be using it.
    E1000E_PHY_UNPREPARED,
    // The PHY answers, and every reset of the card includes it.
    E1000E_PHY_PREPARED
};

/**
 * @brief What the driver has to know about one chip family.
 * Name is the family name for the log. Generation tells the chips of the PCH
 * family apart. PhyAddress is the MDIO address of the PHY. PhyId is the
 * identifier it is expected to have, in the bits of PhyIdMask. PhyOperations
 * reads and writes the PHY for the common PHY code. PhyResetMode says whether
 * that code resets the PHY first. It must not when ResetChip includes the PHY, as
 * StartPhy then writes settings that a second reset would undo. MulticastCount is
 * the number of registers of the multicast filter. ExtraCauses are the interrupt
 * causes that only this family has. They are enabled together with the common
 * ones.
 *
 * All functions are required, and are called with the adapter lock held and
 * mapped registers. Each one logs its own failures. None of them runs in the
 * fast handler.
 */
typedef struct E1000eFamily {
    const char*                  Name;
    enum E1000eGeneration        Generation;
    uint32_t                     PhyAddress;
    uint32_t                     PhyId;
    uint32_t                     PhyIdMask;
    const struct MdioOperations* PhyOperations;
    enum PhyResetMode            PhyResetMode;
    uint32_t                     MulticastCount;
    uint32_t                     ExtraCauses;

    // Turns the power saving of the PCIe link off where the chip has trouble
    // with it. Must run before an interrupt is allocated, as deviced refuses
    // writes to the configuration space after that. A failure is not fatal.
    void    (*DisableLinkPowerSaving)(E1000eController_t* controller);
    // Brings the PHY into a state in which it answers. Runs once, before the
    // first reset. If it fails, the card cannot be used.
    oserr_t (*PreparePhy)(E1000eController_t* controller);
    // Does what the chip needs before a reset. The receiver and the transmitter
    // are off, and the card may still do DMA.
    oserr_t (*PrepareReset)(E1000eController_t* controller);
    // Resets the chip and waits until it has loaded its settings again. The
    // steps around it are the same for every family (E1000eMacReset).
    oserr_t (*ResetChip)(E1000eController_t* controller);
    // Sets the register bits that work around chip faults. Runs after every
    // reset, as a reset undoes them.
    oserr_t (*ApplyFixes)(E1000eController_t* controller);
    // Tells the card's firmware that a driver runs the card, and that it no
    // longer does. A reset undoes the first, so it runs again after a reset.
    oserr_t (*TakeControl)(E1000eController_t* controller);
    oserr_t (*ReleaseControl)(E1000eController_t* controller);
    // Reserves the PHY for the driver, and gives it back. Every PHY access
    // happens between these two calls. A failed LockPhy needs no UnlockPhy.
    oserr_t (*LockPhy)(E1000eController_t* controller);
    oserr_t (*UnlockPhy)(E1000eController_t* controller);
    // Sets up the PHY and starts the negotiation of a link. Runs once, after the
    // first reset.
    oserr_t (*StartPhy)(E1000eController_t* controller);
    // Repeats StartPhy after a later reset, if the reset undid it.
    oserr_t (*RestartPhy)(E1000eController_t* controller);
    // Does what the chip needs after its link has changed.
    oserr_t (*LinkChanged)(E1000eController_t* controller, const struct PhyLink* link);
    // Looks for ExtraCauses among the causes that happened. An error means that
    // the card has to be reset before it can go on.
    oserr_t (*CheckCauses)(E1000eController_t* controller, uint32_t causes);
} E1000eFamily_t;

// The 82574L and 82583V (family-82574.c).
extern const E1000eFamily_t g_e1000eFamily82574;

// The I217, I218 and I219, one record for each generation (family-pch.c).
extern const E1000eFamily_t g_e1000eFamilyLpt;
extern const E1000eFamily_t g_e1000eFamilyLptLp;
extern const E1000eFamily_t g_e1000eFamilySpt;
extern const E1000eFamily_t g_e1000eFamilyCnp;
extern const E1000eFamily_t g_e1000eFamilyTgp;
extern const E1000eFamily_t g_e1000eFamilyAdp;
extern const E1000eFamily_t g_e1000eFamilyMtp;

/**
 * @brief Find the family record of a PCI device.
 * @param vendorId PCI vendor ID.
 * @param productId PCI device ID.
 * @return The record, or NULL when the driver does not support the device.
 */
__EXTERN const E1000eFamily_t*
E1000eFamilyFind(
    _In_ uint32_t vendorId,
    _In_ uint32_t productId);

#endif //!__E1000E_FAMILY_H__
