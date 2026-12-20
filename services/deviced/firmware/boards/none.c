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
 * Empty PCI and platform board hooks for builds without Raspberry Pi board
 * decoders.
 */

#include <firmware/bindings/pci.h>
#include <firmware/bindings/platform.h>

static int
__NoBoardHostType(
    _In_  const struct FdtNode* node,
    _Out_ enum FdtPciHostType*  type)
{
    _CRT_UNUSED(node);
    _CRT_UNUSED(type);
    return 0;
}

static oserr_t
__NoBoardHostSettings(
    _In_    const struct FdtNode* node,
    _InOut_ struct FdtPciHost*    host)
{
    _CRT_UNUSED(node);
    _CRT_UNUSED(host);
    return OS_EOK;
}

static int
__NoBoardIsMsiController(
    _In_ const struct FdtNode* node)
{
    _CRT_UNUSED(node);
    return 0;
}

static oserr_t
__NoBoardMsiController(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* controller,
    _InOut_ struct FdtPciMsi*          msi)
{
    _CRT_UNUSED(tree);
    _CRT_UNUSED(controller);
    _CRT_UNUSED(msi);
    return OS_ENOTSUPPORTED;
}

const struct FdtPciBoardHooks g_fdtPciBoardHooks = {
    .HostType = __NoBoardHostType,
    .HostSettings = __NoBoardHostSettings,
    .IsMsiController = __NoBoardIsMsiController,
    .MsiController = __NoBoardMsiController
};

static uint64_t
__NoBoardMinimumRangeLength(
    _In_ const struct FdtNode* node,
    _In_ const char*           rangeName)
{
    _CRT_UNUSED(node);
    _CRT_UNUSED(rangeName);
    return 0;
}

static int
__NoBoardClocksAreDependencies(
    _In_ const struct FdtNode* node)
{
    _CRT_UNUSED(node);
    return 1;
}

const struct FdtPlatformBoardHooks g_fdtPlatformBoardHooks = {
    .MinimumRangeLength = __NoBoardMinimumRangeLength,
    .ClocksAreDependencies = __NoBoardClocksAreDependencies
};
