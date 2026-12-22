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
 * The dependency plan that every device keeps.
 *
 * The plan of a device is decoded from the firmware tree once, when the bus
 * collects its devices. The tree never changes, so the stored plan stays
 * right for the life of the device, and the index of an entry always names
 * the same dependency. Waiting, preparation, and the supply and clock
 * requests of a driver all read the stored plan.
 *
 * That first decode is quiet. Most devices whose plan does not decode have no
 * driver at all, and an error line for each of them at every boot would hide
 * the lines that matter. The decoding error is kept in PlanStatus, and the
 * reason is logged when a driver first needs the plan.
 */

#include <ddk/utils.h>
#include <firmware/tree/decode-log.h>
#include <stdlib.h>
#include <string.h>

#include <dependency/consumer/consumer.h>

// Decodes the plan of a device from the nodes its PlanScope names.
static oserr_t
__PlanDecode(
    _In_  const struct DmDependencyConsumer* consumer,
    _Out_ struct FdtPlatformDependencies*    plan)
{
    if (consumer->PlanScope == DmConsumerPlanOwnNode) {
        return FdtPlatformLocalDependencies(consumer->Tree, consumer->Node, plan);
    }
    return FdtPlatformDependencies(consumer->Tree, consumer->Node, plan);
}

oserr_t
DmConsumerPlanCollect(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    struct FdtPlatformDependencies plan;
    oserr_t                        status;

    FdtDecodeQuietBegin();
    status = __PlanDecode(consumer, &plan);
    FdtDecodeQuietEnd();

    consumer->Plan = NULL;
    consumer->PlanCount = 0;
    consumer->PlanStatus = status;

    // Walking the nodes below the device for its GPIO lines takes memory. A
    // failed allocation says nothing about the firmware tree, so it fails
    // the collection the way a failed store of the entries does.
    if (status == OS_EOOM) {
        ERROR("DmConsumerPlanCollect: node %u plan could not be decoded for lack of memory (%u)",
              consumer->Node, status);
        return OS_EOOM;
    }

    if (status != OS_EOK) {
        TRACE("DmConsumerPlanCollect: node %u has a plan that does not decode (%u)",
              consumer->Node, status);
        return OS_EOK;
    }

    // Most devices name no dependency at all, and need no storage.
    if (plan.Count == 0) {
        return OS_EOK;
    }

    // Keep only the entries in use. A full plan structure for every device
    // would take about 1.5 KiB each.
    consumer->Plan = malloc(plan.Count * sizeof(struct FdtPlatformDependency));
    if (consumer->Plan == NULL) {
        ERROR("DmConsumerPlanCollect: node %u could not store its %u plan entries (%u)",
              consumer->Node, plan.Count, OS_EOOM);
        consumer->PlanStatus = OS_EOOM;
        return OS_EOOM;
    }

    memcpy(
        consumer->Plan,
        &plan.Entries[0],
        plan.Count * sizeof(struct FdtPlatformDependency)
    );
    consumer->PlanCount = plan.Count;
    return OS_EOK;
}

void
DmConsumerPlanFree(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    free(consumer->Plan);
    consumer->Plan = NULL;
    consumer->PlanCount = 0;
    consumer->PlanStatus = OS_EOK;
}

oserr_t
DmConsumerPlanRequire(
    _In_ const struct DmDependencyConsumer* consumer)
{
    struct FdtPlatformDependencies discarded;
    oserr_t                        status;

    if (consumer->PlanStatus == OS_EOK) {
        return OS_EOK;
    }

    // The first decode was quiet, so nothing has said yet why the plan did
    // not decode. Decode it once more for the error lines. The tree does not
    // change, so the result is the one that was stored.
    status = __PlanDecode(consumer, &discarded);
    if (status != consumer->PlanStatus) {
        ERROR("DmConsumerPlanRequire: node %u plan decoded with %u now, and with %u when it was collected",
              consumer->Node, status, consumer->PlanStatus);
    }
    return consumer->PlanStatus;
}

oserr_t
DmConsumerPlanFindOwn(
    _In_  const struct DmDependencyConsumer* consumer,
    _In_  DmConsumerPlanMatchFn              match,
    _In_  void*                              context,
    _Out_ uint32_t*                          index)
{
    oserr_t status;

    status = DmConsumerPlanRequire(consumer);
    if (status != OS_EOK) {
        ERROR("DmConsumerPlanFindOwn: node %u dependency plan did not decode (%u)",
              consumer->Node, status);
        return status;
    }

    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        if (consumer->Plan[i].Consumer != consumer->Node) {
            continue;
        }

        if (match(&consumer->Plan[i], context)) {
            *index = i;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}
