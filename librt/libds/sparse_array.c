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
 *
 * Two-level sparse array
 *  - See ds/sparse_array.h for the layout and the rules for callers.
 *
 * Memory ordering:
 *  - A new leaf is zeroed first and then published with a compare-and-exchange
 *    using release ordering (acq_rel on success). The zeroing can therefore
 *    never become visible after the leaf address.
 *  - Lookups, and reserves that find a leaf, load the leaf address with
 *    acquire ordering. That pairs with the release above, so whoever sees the
 *    address also sees the zeroed leaf.
 *  - A failed compare-and-exchange uses acquire ordering, because the loser
 *    goes on to use the winner's leaf.
 */

#include <ds/ds.h>
#include <ds/sparse_array.h>
#include <assert.h>
#include <errno.h>
#include <string.h>

// Checks the sizes shared by both constructors and fills in array. Returns
// the number of leaves needed, or 0 for invalid arguments.
static size_t
__sparse_array_init(
    _In_ sparse_array_t* array,
    _In_ size_t          elementSize,
    _In_ size_t          leafElements,
    _In_ size_t          capacity)
{
    unsigned int shift = 0;
    size_t       leafCount;

    if (!array || elementSize == 0 || (elementSize % SPARSE_ARRAY_ALIGNMENT) != 0 ||
        leafElements == 0 || (leafElements & (leafElements - 1)) != 0 || capacity == 0) {
        return 0;
    }

    // One leaf must fit in size_t.
    if (leafElements > SIZE_MAX / elementSize) {
        return 0;
    }

    while ((leafElements >> shift) != 1) {
        shift++;
    }

    // Round up, so the last leaf may be only partly inside the capacity.
    leafCount = capacity >> shift;
    if ((capacity & (leafElements - 1)) != 0) {
        leafCount++;
    }

    // The top-level array must fit in size_t as well.
    if (leafCount > SIZE_MAX / sizeof(sparse_array_leaf_t)) {
        return 0;
    }

    array->element_size  = elementSize;
    array->leaf_elements = leafElements;
    array->leaf_shift    = shift;
    array->leaf_bytes    = leafElements * elementSize;
    array->capacity      = capacity;
    array->leaf_count    = leafCount;
    array->leaves        = NULL;
    array->storage       = SPARSE_ARRAY_STORAGE_ALLOCATED;
    return leafCount;
}

static void
__sparse_array_clear_leaves(
    _In_ sparse_array_t* array)
{
    for (size_t i = 0; i < array->leaf_count; i++) {
        atomic_init(&array->leaves[i], 0);
    }
}

int
sparse_array_construct(
    _In_ sparse_array_t* array,
    _In_ size_t          elementSize,
    _In_ size_t          leafElements,
    _In_ size_t          capacity)
{
    size_t leafCount;

    leafCount = __sparse_array_init(array, elementSize, leafElements, capacity);
    if (leafCount == 0) {
        errno = EINVAL;
        return -1;
    }

    array->leaves = dsalloc(leafCount * sizeof(sparse_array_leaf_t));
    if (!array->leaves) {
        errno = ENOMEM;
        return -1;
    }

    array->storage = SPARSE_ARRAY_STORAGE_ALLOCATED;
    __sparse_array_clear_leaves(array);
    return 0;
}

int
sparse_array_construct_static(
    _In_ sparse_array_t*      array,
    _In_ size_t               elementSize,
    _In_ size_t               leafElements,
    _In_ size_t               capacity,
    _In_ sparse_array_leaf_t* leaves,
    _In_ size_t               leafCount)
{
    size_t neededLeaves;

    neededLeaves = __sparse_array_init(array, elementSize, leafElements, capacity);
    if (neededLeaves == 0 || !leaves || leafCount < neededLeaves) {
        errno = EINVAL;
        return -1;
    }

    array->leaves  = leaves;
    array->storage = SPARSE_ARRAY_STORAGE_EXTERNAL;
    __sparse_array_clear_leaves(array);
    return 0;
}

void
sparse_array_destroy(
    _In_ sparse_array_t* array)
{
    uintptr_t leaf;

    if (!array || !array->leaves) {
        return;
    }

    for (size_t i = 0; i < array->leaf_count; i++) {
        leaf = atomic_load_explicit(&array->leaves[i], memory_order_acquire);
        if (leaf != 0 && (leaf & SPARSE_ARRAY_LEAF_EXTERNAL) == 0) {
            dsfree((void*)leaf);
        }
    }

    if (array->storage == SPARSE_ARRAY_STORAGE_ALLOCATED) {
        dsfree(array->leaves);
    }
    array->leaves     = NULL;
    array->leaf_count = 0;
    array->capacity   = 0;
}

// Returns the address of element index inside the leaf stored as leaf.
static inline void*
__sparse_array_element(
    _In_ sparse_array_t* array,
    _In_ uintptr_t       leaf,
    _In_ size_t          index)
{
    uint8_t* storage = (uint8_t*)(leaf & ~SPARSE_ARRAY_LEAF_EXTERNAL);

    return storage + (index & (array->leaf_elements - 1)) * array->element_size;
}

void*
sparse_array_lookup(
    _In_ sparse_array_t* array,
    _In_ size_t          index)
{
    uintptr_t leaf;

    if (!array || index >= array->capacity) {
        return NULL;
    }

    leaf = atomic_load_explicit(&array->leaves[index >> array->leaf_shift], memory_order_acquire);
    if (leaf == 0) {
        return NULL;
    }
    return __sparse_array_element(array, leaf, index);
}

int
sparse_array_reserve(
    _In_  sparse_array_t* array,
    _In_  size_t          index,
    _Out_ void**          elementOut)
{
    sparse_array_leaf_t* entry;
    uintptr_t            leaf;
    uintptr_t            expected;
    void*                storage;

    if (!array || !elementOut || !array->leaves) {
        errno = EINVAL;
        return -1;
    }

    if (index >= array->capacity) {
        errno = ERANGE;
        return -1;
    }

    entry = &array->leaves[index >> array->leaf_shift];
    leaf  = atomic_load_explicit(entry, memory_order_acquire);
    if (leaf == 0) {
        storage = dsalloc(array->leaf_bytes);
        if (!storage) {
            errno = ENOMEM;
            return -1;
        }

        // dsalloc returns memory aligned for any standard type, and the
        // element size is a multiple of SPARSE_ARRAY_ALIGNMENT, so every
        // element is 8-byte aligned and bit 0 of the address is free.
        assert(((uintptr_t)storage % SPARSE_ARRAY_ALIGNMENT) == 0);
        memset(storage, 0, array->leaf_bytes);

        // Publish the zeroed leaf. If another caller published first, free
        // this leaf and use theirs. expected then holds their address.
        expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                entry,
                &expected,
                (uintptr_t)storage,
                memory_order_acq_rel,
                memory_order_acquire)) {
            leaf = (uintptr_t)storage;
        } else {
            dsfree(storage);
            leaf = expected;
        }
    }

    *elementOut = __sparse_array_element(array, leaf, index);
    return 0;
}

int
sparse_array_set(
    _In_ sparse_array_t* array,
    _In_ size_t          leafIndex,
    _In_ void*           storage)
{
    uintptr_t expected = 0;

    if (!array || !storage || !array->leaves || ((uintptr_t)storage % SPARSE_ARRAY_ALIGNMENT) != 0) {
        errno = EINVAL;
        return -1;
    }

    if (leafIndex >= array->leaf_count) {
        errno = ERANGE;
        return -1;
    }

    // The caller zeroed storage, so release ordering is enough to make that
    // visible to any reader that sees the address.
    if (!atomic_compare_exchange_strong_explicit(
            &array->leaves[leafIndex],
            &expected,
            (uintptr_t)storage | SPARSE_ARRAY_LEAF_EXTERNAL,
            memory_order_acq_rel,
            memory_order_acquire)) {
        errno = EEXIST;
        return -1;
    }
    return 0;
}

void
sparse_array_enumerate(
    _In_ sparse_array_t*     array,
    _In_ sparse_array_enumfn enumFunction,
    _In_ void*               context)
{
    uintptr_t leaf;
    size_t    first;
    size_t    last;

    if (!array || !enumFunction || !array->leaves) {
        return;
    }

    for (size_t i = 0; i < array->leaf_count; i++) {
        leaf = atomic_load_explicit(&array->leaves[i], memory_order_acquire);
        if (leaf == 0) {
            continue;
        }

        // The last leaf may extend past the capacity. Stop at the capacity.
        // Counting from first avoids an overflow of first + leaf_elements.
        first = i << array->leaf_shift;
        last  = array->capacity - first;
        if (last > array->leaf_elements) {
            last = array->leaf_elements;
        }
        last += first;

        for (size_t index = first; index < last; index++) {
            if (enumFunction(index, __sparse_array_element(array, leaf, index), context) != 0) {
                return;
            }
        }
    }
}
