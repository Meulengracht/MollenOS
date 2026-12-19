/**
 * Copyright 2023, Philip Meulengracht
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
 */

#include <stddef.h>
#include <setjmp.h>
#include <stdarg.h>
#include <cmocka.h>
#include "private.h"
#include <string.h>

static struct __TestContext {
    int                  MSContextAddAllocationCalls;
    int                  MutexLockCalls;
    int                  MutexUnlockCalls;
    struct MSAllocation* Expected;
    struct MSContext     MSContext;
} g_testContext;

void*
LookupGlobalHandle(
    _In_ uuid_t       globalHandleID,
    _In_ HandleType_t type)
{
    assert_int_equal(globalHandleID, 1);
    assert_int_equal(type, HandleTypeMSContext);
    return &g_testContext.MSContext;
}

int Setup(void** state) {
    (void)state;
    return 0;
}

int Teardown(void** state) {
    (void)state;
    return 0;
}

int SetupTest(void** state) {
    (void)state;
    memset(&g_testContext, 0, sizeof(struct __TestContext));
    list_construct(&g_testContext.MSContext.Allocations);
    return 0;
}

static void __CleanupAllocation(element_t* element, void* context) {
    (void)context;
    struct MSAllocation* allocation = (struct MSAllocation*)element;
    test_free(allocation->Pages.data);
    test_free(allocation);
}

void TestMSAllocationCreate_Happy(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    oserr_t oserr;

    (void)state;

    // Setup expected element
    g_testContext.Expected = &(struct MSAllocation) {
        .MemorySpace = &memorySpace,
        .SHMTag = UUID_INVALID,
        .Address = 0x1000,
        .Length = 0x1000,
        .Flags = 0,
        .References = 1,
        .CloneSource = { .ContextID = UUID_INVALID }
    };

    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MSContextAddAllocationCalls, 1);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);

    // cleanup allocations made
    list_clear(&g_testContext.MSContext.Allocations, __CleanupAllocation, NULL);
}

void TestMSAllocationCreate_NonPageAlignedLengthHappy(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    oserr_t oserr;

    (void)state;

    // Setup expected element
    g_testContext.Expected = &(struct MSAllocation) {
            .MemorySpace = &memorySpace,
            .SHMTag = UUID_INVALID,
            .Address = 0x1000,
            .Length = 0x2000,
            .Flags = 0,
            .References = 1,
            .CloneSource = { .ContextID = UUID_INVALID }
    };

    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1345,
            0
    );
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MSContextAddAllocationCalls, 1);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);

    // cleanup allocations made
    list_clear(&g_testContext.MSContext.Allocations, __CleanupAllocation, NULL);
}

void TestMSAllocationCreate_MissingContext(void** state)
{
    (void)state;
    oserr_t oserr = MSAllocationCreate(
            &(struct MemorySpace) { .GroupGlobalHandleID = UUID_INVALID },
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_ENOTSUPPORTED);
    assert_int_equal(g_testContext.MSContextAddAllocationCalls, 0);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationCreate_InvalidMemorySpace(void** state)
{
    (void)state;
    oserr_t oserr = MSAllocationCreate(
            NULL,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MSContextAddAllocationCalls, 0);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationCreate_NotPageAlignedAddress(void** state)
{
    (void)state;
    oserr_t oserr = MSAllocationCreate(
            &(struct MemorySpace) { .GroupGlobalHandleID = 1 },
            UUID_INVALID,
            0x1345,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
}

void TestMSAllocationLookup_Happy(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSAllocation* allocation;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // should return the allocation when providing the base address
    allocation = MSAllocationLookup(__MSContextGet(&memorySpace), 0x1000);
    assert_non_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);

    // should return if in range
    allocation = MSAllocationLookup(__MSContextGet(&memorySpace), 0x1400);
    assert_non_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 2);
    assert_int_equal(g_testContext.MutexUnlockCalls, 2);

    // should NOT return if out of range
    allocation = MSAllocationLookup(__MSContextGet(&memorySpace), 0x2000);
    assert_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 3);
    assert_int_equal(g_testContext.MutexUnlockCalls, 3);

    // cleanup allocations made
    list_clear(&g_testContext.MSContext.Allocations, __CleanupAllocation, NULL);
}

void TestMSAllocationLookup_InvalidContext(void** state)
{
    (void)state;
    struct MSAllocation* allocation;

    allocation = MSAllocationLookup(NULL, 0x1000);
    assert_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationAcquire_Happy(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSAllocation* allocation;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // must increase ref count on the allocation
    allocation = MSAllocationAcquire(__MSContextGet(&memorySpace), 0x1000);
    assert_non_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);
    assert_int_equal(allocation->References, 2);

    // cleanup allocations made
    list_clear(&g_testContext.MSContext.Allocations, __CleanupAllocation, NULL);
}

void TestMSAllocationAcquire_InvalidContext(void** state)
{
    (void)state;
    struct MSAllocation* allocation;

    allocation = MSAllocationAcquire(NULL, 0x1000);
    assert_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationFree_Simple(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSCloneSource cloneSource;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // Free the entire allocation. The test reports leaked memory
    // if the allocation is not freed.
    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1000,
            0x1000,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);
    assert_int_equal(cloneSource.ContextID, UUID_INVALID);
}

void TestMSAllocationFree_PartialFree(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSCloneSource cloneSource;
    struct MSAllocation* allocation;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x4000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // The free length is rounded up to page size, so 0x1000 bytes are freed.
    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x2000,
            0xA00,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EINCOMPLETE);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);
    assert_int_equal(cloneSource.ContextID, UUID_INVALID);

    // Only the freed page must be marked in the bitmap.
    allocation = (struct MSAllocation*)g_testContext.MSContext.Allocations.head;
    assert_int_equal(bitmap_bits_set(&allocation->Pages, 1, 1), 1);
    assert_int_equal(bitmap_bits_clear(&allocation->Pages, 0, 1), 1);
    assert_int_equal(bitmap_bits_clear(&allocation->Pages, 2, 2), 1);

    // Free the entire allocation
    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1000,
            0x4000,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MutexLockCalls, 2);
    assert_int_equal(g_testContext.MutexUnlockCalls, 2);
    assert_int_equal(cloneSource.ContextID, UUID_INVALID);
}

void TestMSAllocationFree_MultipleReferencesSimple(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSCloneSource cloneSource;
    struct MSAllocation* allocation;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x2000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // must increase ref count on the allocation
    allocation = MSAllocationAcquire(__MSContextGet(&memorySpace), 0x1000);
    assert_non_null(allocation);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);

    // Partial frees must fail while multiple references exist.
    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1000,
            0x800,
            &cloneSource
    );
    assert_int_equal(oserr, OS_ELINKS);
    assert_int_equal(g_testContext.MutexLockCalls, 2);
    assert_int_equal(g_testContext.MutexUnlockCalls, 2);

    // reduce references
    assert_int_equal(MSAllocationRelease(&g_testContext.MSContext, allocation), OS_EOK);

    // Free the allocation after releasing the extra reference.
    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1000,
            0x2000,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MutexLockCalls, 4);
    assert_int_equal(g_testContext.MutexUnlockCalls, 4);
}

void TestMSAllocationFree_InvalidParams(void** state)
{
    struct MSCloneSource cloneSource;
    oserr_t oserr;

    (void)state;

    oserr = MSAllocationFree(
            NULL,
            0,
            0,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);

    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0,
            0x1000,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);

    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x100,
            0,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);

    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1000,
            0x1000,
            NULL
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationFree_InvalidAddress(void** state)
{
    struct MSCloneSource cloneSource;
    oserr_t oserr;

    (void)state;

    oserr = MSAllocationFree(
            &g_testContext.MSContext,
            0x1234,
            0x1000,
            &cloneSource
    );
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationLink_Happy(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    struct MSCloneSource source = { .ContextID = 2, .Address = 0x5000 };
    struct MSAllocation* allocation;
    oserr_t oserr;

    (void)state;

    // Create the test allocation.
    oserr = MSAllocationCreate(
            &memorySpace,
            UUID_INVALID,
            0x1000,
            0x1000,
            0
    );
    assert_int_equal(oserr, OS_EOK);

    // The clone's allocation records where its source is.
    oserr = MSAllocationLink(__MSContextGet(&memorySpace), 0x1000, &source);
    assert_int_equal(oserr, OS_EOK);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);
    allocation = MSAllocationLookup(__MSContextGet(&memorySpace), 0x1000);
    assert_non_null(allocation);
    assert_int_equal(allocation->CloneSource.ContextID, 2);
    assert_int_equal(allocation->CloneSource.Address, 0x5000);

    // cleanup allocations made
    list_clear(&g_testContext.MSContext.Allocations, __CleanupAllocation, NULL);
}

void TestMSAllocationLink_InvalidContext(void** state)
{
    oserr_t oserr;
    (void)state;

    // Reject a missing context.
    oserr = MSAllocationLink(NULL, 0x1000, NULL);
    assert_int_equal(oserr, OS_EINVALPARAMS);
    assert_int_equal(g_testContext.MutexLockCalls, 0);
    assert_int_equal(g_testContext.MutexUnlockCalls, 0);
}

void TestMSAllocationLink_InvalidAddress(void** state)
{
    MemorySpace_t memorySpace = {
            .GroupGlobalHandleID = 1
    };
    oserr_t oserr;
    (void)state;

    // The context has no allocation at this address.
    oserr = MSAllocationLink(
            __MSContextGet(&memorySpace),
            0x1000,
            &(struct MSCloneSource) { .ContextID = 2, .Address = 0x5000 }
    );
    assert_int_equal(oserr, OS_ENOENT);
    assert_int_equal(g_testContext.MutexLockCalls, 1);
    assert_int_equal(g_testContext.MutexUnlockCalls, 1);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
            cmocka_unit_test_setup(TestMSAllocationCreate_Happy, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationCreate_NonPageAlignedLengthHappy, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationCreate_MissingContext, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationCreate_InvalidMemorySpace, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationCreate_NotPageAlignedAddress, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationLookup_Happy, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationLookup_InvalidContext, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationAcquire_Happy, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationAcquire_InvalidContext, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationFree_Simple, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationFree_PartialFree, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationFree_MultipleReferencesSimple, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationFree_InvalidParams, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationFree_InvalidAddress, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationLink_Happy, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationLink_InvalidContext, SetupTest),
            cmocka_unit_test_setup(TestMSAllocationLink_InvalidAddress, SetupTest),
    };
    return cmocka_run_group_tests(tests, Setup, Teardown);
}

// Allocation-list mock used by MSAllocationCreate.
void MSContextAddAllocation(struct MSContext* context, struct MSAllocation* allocation) {
    assert_non_null(context);
    assert_non_null(allocation);

    g_testContext.MSContextAddAllocationCalls++;
    list_append(&context->Allocations, &allocation->Header);

    if (g_testContext.Expected != NULL) {
        assert_ptr_equal(allocation->MemorySpace, g_testContext.Expected->MemorySpace);
        assert_int_equal(allocation->SHMTag, g_testContext.Expected->SHMTag);
        assert_int_equal(allocation->Address, g_testContext.Expected->Address);
        assert_int_equal(allocation->Length, g_testContext.Expected->Length);
        assert_int_equal(allocation->Flags, g_testContext.Expected->Flags);
        assert_int_equal(allocation->References, g_testContext.Expected->References);
        assert_int_equal(allocation->CloneSource.ContextID, g_testContext.Expected->CloneSource.ContextID);
    }
}

void MutexLock(Mutex_t* mutex) {
    assert_non_null(mutex);
    g_testContext.MutexLockCalls++;
}

void MutexUnlock(Mutex_t* mutex) {
    assert_non_null(mutex);
    g_testContext.MutexUnlockCalls++;
}

void* kmalloc(size_t size) {
    return test_malloc(size);
}

void kfree(void* memp) {
    return test_free(memp);
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    // Clone sources are given back with the real handle table in
    // shm_restricted_test.c. These tests never give one back.
    (void)handleId;
    (void)handleType;
    (void)resourceOut;
    fail_msg("Unexpected clone source release");
    return OS_EUNKNOWN;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    // These tests cover ordinary allocations. Restricted references are tested
    // with the real table in shm_restricted_test.c.
    (void)handle;
    fail_msg("Unexpected restricted mapping reference");
    return OS_EUNKNOWN;
}

size_t GetMemorySpacePageSize(void) {
    return 0x1000;
}
