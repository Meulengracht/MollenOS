/**
 * Copyright, Philip Meulengracht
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
 *
 * IP output, the engine object: creating it, setting the functions of each
 * address family, the query for a choice, quiesce and the counters.
 * output-send.c sends the packets.
 */

#include "output-private.h"
#include <ddk/utils.h>
#include <stdlib.h>

/**
 * Creating, setting up and destroying the engine.
 */

oserr_t
NetOutputCreate(
    _In_  NetInterfaceTable_t*     interfaces,
    _In_  NetRouteTable_t*         routes,
    _In_  NetAddressTable_t*       addresses,
    _In_  NetPacketContext_t*      packets,
    _In_  const NetOutputConfig_t* config,
    _Out_ NetOutput_t**            outputOut)
{
    NetOutput_t* output;

    if (interfaces == NULL || routes == NULL || addresses == NULL || packets == NULL ||
        config == NULL || outputOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (config->BeginFrame == NULL || config->CommitPacket == NULL || config->AbortFrame == NULL) {
        return OS_EINVALPARAMS;
    }

    output = calloc(1, sizeof(NetOutput_t));
    if (output == NULL) {
        ERROR("NET-OUTPUT: failed to allocate the output engine");
        return OS_EOOM;
    }
    output->Interfaces = interfaces;
    output->Routes = routes;
    output->Addresses = addresses;
    output->Packets = packets;
    output->Config = *config;
    output->State = NET_OUTPUT_ENGINE_ACCEPTING;
    *outputOut = output;
    return OS_EOK;
}

// The first step of the three setters below. Finds the functions of an address
// family, so that a setter can put its function there. Returns NULL for a
// missing engine and for a family that cannot have functions. A setter reports
// both as OS_EINVALPARAMS.
static NetOutputFamilyFunctions_t*
__FunctionsToSet(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family)
{
    if (output == NULL) {
        return NULL;
    }
    return NetOutputGetFamilyFunctions(output, family);
}

oserr_t
NetOutputSetNeighbors(
    _In_ NetOutput_t*             output,
    _In_ enum NetAddressFamily    family,
    _In_ struct NetNeighborCache* neighbors)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || neighbors == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->Neighbors != NULL) {
        return OS_EEXISTS;
    }
    functions->Neighbors = neighbors;
    return OS_EOK;
}

oserr_t
NetOutputSetBuilder(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputBuild_t      build,
    _In_ void*                 context)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || build == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->Build != NULL) {
        return OS_EEXISTS;
    }
    functions->Build = build;
    functions->BuildContext = context;
    return OS_EOK;
}

oserr_t
NetOutputSetPathMtu(
    _In_ NetOutput_t*          output,
    _In_ enum NetAddressFamily family,
    _In_ NetOutputPathMtu_t    pathMtu,
    _In_ void*                 context)
{
    NetOutputFamilyFunctions_t* functions = __FunctionsToSet(output, family);

    if (functions == NULL || pathMtu == NULL) {
        return OS_EINVALPARAMS;
    }
    if (functions->PathMtu != NULL) {
        return OS_EEXISTS;
    }
    functions->PathMtu = pathMtu;
    functions->PathMtuContext = context;
    return OS_EOK;
}

void
NetOutputDestroy(
    _In_ NetOutput_t* output)
{
    free(output);
}

/**
 * Choosing without sending.
 */

oserr_t
NetOutputQueryChoice(
    _In_  NetOutput_t*             output,
    _In_  const NetOutputTarget_t* target,
    _In_  uint64_t                 now,
    _Out_ NetOutputChoice_t*       choiceOut)
{
    NetOutputTarget_t resolved;
    oserr_t           oserr;

    if (output == NULL || target == NULL || choiceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    
    resolved = *target;
    oserr = NetOutputResolveTarget(output->Interfaces, &resolved);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetOutputSelectChoiceWithMtu(output, &resolved, now, choiceOut);
}

/**
 * Shutdown and statistics.
 */

void
NetOutputQuiesce(
    _In_ NetOutput_t* output)
{
    output->State = NET_OUTPUT_ENGINE_QUIESCED;
}

void
NetOutputGetStats(
    _In_  NetOutput_t*      output,
    _Out_ NetOutputStats_t* statsOut)
{
    *statsOut = output->Stats;
}
