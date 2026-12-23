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
 * The table from PCI device ID to chip family. See family.h.
 */

#include <stddef.h>

#include "family.h"

// The IDs and their order are those of e1000_pci_tbl in netdev.c of Linux 6.12. The
// number in brackets is the one that Linux adds to the name. Linux gives each ID a
// board record, which decides the family here.
// Every device ID here must also be in e1000e.yaml, which deviced matches
// devices with. testing/ethernet/e1000e_test.c compares the two lists.
static const struct {
    uint32_t              ProductId;
    const E1000eFamily_t* Family;
} g_products[] = {
    { 0x10D3, &g_e1000eFamily82574 }, // 82574L
    { 0x10F6, &g_e1000eFamily82574 }, // 82574L (82574LA in Linux)
    { 0x150C, &g_e1000eFamily82574 }, // 82583V

    // Lynx Point.
    { 0x153A, &g_e1000eFamilyLpt },    // I217-LM
    { 0x153B, &g_e1000eFamilyLpt },    // I217-V
    { 0x15A0, &g_e1000eFamilyLpt },    // I218-LM (2)
    { 0x15A1, &g_e1000eFamilyLpt },    // I218-V (2)

    // Lynx Point LP and Wildcat Point.
    { 0x155A, &g_e1000eFamilyLptLp },  // I218-LM
    { 0x1559, &g_e1000eFamilyLptLp },  // I218-V
    { 0x15A2, &g_e1000eFamilyLptLp },  // I218-LM (3)
    { 0x15A3, &g_e1000eFamilyLptLp },  // I218-V (3)

    // Sunrise Point.
    { 0x156F, &g_e1000eFamilySpt },    // I219-LM
    { 0x1570, &g_e1000eFamilySpt },    // I219-V
    { 0x15B7, &g_e1000eFamilySpt },    // I219-LM (2)
    { 0x15B8, &g_e1000eFamilySpt },    // I219-V (2)
    { 0x15B9, &g_e1000eFamilySpt },    // I219-LM (3)
    { 0x15D7, &g_e1000eFamilySpt },    // I219-LM (4)
    { 0x15D8, &g_e1000eFamilySpt },    // I219-V (4)
    { 0x15E3, &g_e1000eFamilySpt },    // I219-LM (5)
    { 0x15D6, &g_e1000eFamilySpt },    // I219-V (5)
    { 0x0D53, &g_e1000eFamilySpt },    // I219-LM (12)
    { 0x0D55, &g_e1000eFamilySpt },    // I219-V (12)

    // Cannon Point, Ice Lake and Comet Lake.
    { 0x15BD, &g_e1000eFamilyCnp },    // I219-LM (6)
    { 0x15BE, &g_e1000eFamilyCnp },    // I219-V (6)
    { 0x15BB, &g_e1000eFamilyCnp },    // I219-LM (7)
    { 0x15BC, &g_e1000eFamilyCnp },    // I219-V (7)
    { 0x15DF, &g_e1000eFamilyCnp },    // I219-LM (8)
    { 0x15E0, &g_e1000eFamilyCnp },    // I219-V (8)
    { 0x15E1, &g_e1000eFamilyCnp },    // I219-LM (9)
    { 0x15E2, &g_e1000eFamilyCnp },    // I219-V (9)
    { 0x0D4E, &g_e1000eFamilyCnp },    // I219-LM (10)
    { 0x0D4F, &g_e1000eFamilyCnp },    // I219-V (10)
    { 0x0D4C, &g_e1000eFamilyCnp },    // I219-LM (11)
    { 0x0D4D, &g_e1000eFamilyCnp },    // I219-V (11)

    // Tiger Point.
    { 0x15FB, &g_e1000eFamilyTgp },    // I219-LM (13)
    { 0x15FC, &g_e1000eFamilyTgp },    // I219-V (13)
    { 0x15F9, &g_e1000eFamilyTgp },    // I219-LM (14)
    { 0x15FA, &g_e1000eFamilyTgp },    // I219-V (14)
    { 0x15F4, &g_e1000eFamilyTgp },    // I219-LM (15)
    { 0x15F5, &g_e1000eFamilyTgp },    // I219-V (15)

    // Alder Point and Raptor Lake.
    { 0x0DC5, &g_e1000eFamilyAdp },    // I219-LM (23)
    { 0x0DC6, &g_e1000eFamilyAdp },    // I219-V (23)
    { 0x1A1E, &g_e1000eFamilyAdp },    // I219-LM (16)
    { 0x1A1F, &g_e1000eFamilyAdp },    // I219-V (16)
    { 0x1A1C, &g_e1000eFamilyAdp },    // I219-LM (17)
    { 0x1A1D, &g_e1000eFamilyAdp },    // I219-V (17)
    { 0x0DC7, &g_e1000eFamilyAdp },    // I219-LM (22)
    { 0x0DC8, &g_e1000eFamilyAdp },    // I219-V (22)
    { 0x550C, &g_e1000eFamilyAdp },    // I219-LM (19)
    { 0x550D, &g_e1000eFamilyAdp },    // I219-V (19)

    // Meteor Point and later.
    { 0x550A, &g_e1000eFamilyMtp },    // I219-LM (18)
    { 0x550B, &g_e1000eFamilyMtp },    // I219-V (18)
    { 0x550E, &g_e1000eFamilyMtp },    // I219-LM (20)
    { 0x550F, &g_e1000eFamilyMtp },    // I219-V (20)
    { 0x5510, &g_e1000eFamilyMtp },    // I219-LM (21)
    { 0x5511, &g_e1000eFamilyMtp },    // I219-V (21)
    { 0x57A0, &g_e1000eFamilyMtp },    // I219-LM (24)
    { 0x57A1, &g_e1000eFamilyMtp },    // I219-V (24)
    { 0x57B3, &g_e1000eFamilyMtp },    // I219-LM (25)
    { 0x57B4, &g_e1000eFamilyMtp },    // I219-V (25)
    { 0x57B5, &g_e1000eFamilyMtp },    // I219-LM (26)
    { 0x57B6, &g_e1000eFamilyMtp },    // I219-V (26)
    { 0x57B7, &g_e1000eFamilyMtp },    // I219-LM (27)
    { 0x57B8, &g_e1000eFamilyMtp },    // I219-V (27)
    { 0x57B9, &g_e1000eFamilyMtp },    // I219-LM (29)
    { 0x57BA, &g_e1000eFamilyMtp }     // I219-V (29)
};

const E1000eFamily_t*
E1000eFamilyFind(
    _In_ uint32_t vendorId,
    _In_ uint32_t productId)
{
    if (vendorId != E1000E_VENDOR_INTEL) {
        return NULL;
    }

    for (size_t i = 0; i < sizeof(g_products) / sizeof(g_products[0]); i++) {
        if (g_products[i].ProductId == productId) {
            return g_products[i].Family;
        }
    }
    return NULL;
}
