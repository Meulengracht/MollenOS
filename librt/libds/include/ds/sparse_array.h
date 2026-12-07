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
 *  - A fixed number of fixed-size elements, addressed by index. Elements are
 *    stored in leaves, and each leaf holds a power-of-two number of elements.
 *    The top level is one pointer per leaf. A leaf is allocated and zeroed
 *    the first time one of its elements is reserved, so a missing leaf means
 *    all of its elements are zero.
 *  - Leaves are never moved or freed before sparse_array_destroy, so an
 *    element pointer stays valid until then.
 *  - sparse_array_lookup takes no lock and never allocates, so it can run in
 *    an interrupt handler. A lookup that races with a reserve of the same
 *    leaf sees either NULL or the fully zeroed leaf.
 *  - The array only guards its own leaf pointers. It does not protect the
 *    contents of elements: every user keeps its own synchronization for them.
 *
 * Memory layout:
 *  leaves[i] holds the address of leaf i, or 0 while leaf i is missing.
 *  Element n is at leaves[n >> leaf_shift] + (n & (leaf_elements - 1)) * element_size.
 *  Bit 0 of a leaf address marks storage given with sparse_array_set
 *  (SPARSE_ARRAY_LEAF_EXTERNAL). Destroy does not free such a leaf.
 */

#ifndef __LIBDS_SPARSE_ARRAY_H__
#define __LIBDS_SPARSE_ARRAY_H__

#include <ds/dsdefs.h>
#include <stdatomic.h>

// Element sizes, leaf storage and caller leaf storage must all be multiples
// of 8 bytes. This keeps every element 8-byte aligned, so elements can hold
// 64-bit fields and atomic pointers. It also leaves bit 0 of a leaf address
// free for SPARSE_ARRAY_LEAF_EXTERNAL.
#define SPARSE_ARRAY_ALIGNMENT 8U

// Set in a leaves[] entry when the leaf storage came from sparse_array_set.
#define SPARSE_ARRAY_LEAF_EXTERNAL ((uintptr_t)1)

// One top-level entry: the address of a leaf, or 0 while the leaf is missing.
typedef _Atomic(uintptr_t) sparse_array_leaf_t;

// Who frees the top-level leaves[] array.
enum sparse_array_storage {
    SPARSE_ARRAY_STORAGE_ALLOCATED, // sparse_array_construct allocated it, destroy frees it.
    SPARSE_ARRAY_STORAGE_EXTERNAL   // The caller gave it to sparse_array_construct_static and keeps it.
};

/**
 * Describes one sparse array. Every field except the contents of leaves[] is
 * written only by construct and destroy. Readers may use the array once the
 * construct call has happened before them (for example, before the interrupt
 * or thread that reads it was started).
 */
typedef struct sparse_array {
    size_t                    element_size;
    size_t                    leaf_elements;
    unsigned int              leaf_shift;
    size_t                    leaf_bytes;
    size_t                    capacity;
    size_t                    leaf_count;
    sparse_array_leaf_t*      leaves;
    enum sparse_array_storage storage;
} sparse_array_t;

// Called by sparse_array_enumerate for one element. Return 0 to continue, or
// any other value to stop the enumeration after this element.
typedef int (*sparse_array_enumfn)(size_t index, void* element, void* context);

_CODE_BEGIN

/**
 * Constructs a sparse array and allocates its top-level leaves[] array with
 * dsalloc. No leaf is allocated. sparse_array_destroy frees leaves[].
 * @param array        The sparse array to initialize.
 * @param elementSize  Size of one element in bytes. Must be a non-zero multiple of SPARSE_ARRAY_ALIGNMENT.
 * @param leafElements Elements per leaf. Must be a power of two.
 * @param capacity     Number of valid indices (0 to capacity - 1). Must be non-zero.
 *                     It does not have to be a multiple of leafElements.
 * @return             0 on success. -1 with errno set to EINVAL for invalid arguments
 *                     or sizes that do not fit in size_t, or ENOMEM if allocation fails.
 */
DSDECL(int, sparse_array_construct(
    _In_ sparse_array_t* array,
    _In_ size_t          elementSize,
    _In_ size_t          leafElements,
    _In_ size_t          capacity));

/**
 * Constructs a sparse array on top-level storage given by the caller, for
 * example a static array used before the heap is ready. Never allocates. The
 * storage is cleared here and must stay valid until sparse_array_destroy,
 * which does not free it.
 * @param array        The sparse array to initialize.
 * @param elementSize  As for sparse_array_construct.
 * @param leafElements As for sparse_array_construct.
 * @param capacity     As for sparse_array_construct.
 * @param leaves       Top-level storage of leafCount entries.
 * @param leafCount    Number of entries in leaves. Must be at least
 *                     capacity / leafElements, rounded up.
 * @return             0 on success, or -1 with errno set to EINVAL.
 */
DSDECL(int, sparse_array_construct_static(
    _In_ sparse_array_t*      array,
    _In_ size_t               elementSize,
    _In_ size_t               leafElements,
    _In_ size_t               capacity,
    _In_ sparse_array_leaf_t* leaves,
    _In_ size_t               leafCount));

/**
 * Frees every leaf that sparse_array_reserve allocated, and leaves[] when
 * sparse_array_construct allocated it. Leaves given with sparse_array_set and
 * top-level storage given to sparse_array_construct_static are not freed.
 * Only call this when no other thread or interrupt handler can still be inside
 * a call on this array or use an element pointer from it.
 * @param array The sparse array to destroy. The structure itself is not freed.
 */
DSDECL(void, sparse_array_destroy(
    _In_ sparse_array_t* array));

/**
 * Returns the element at index without locking or allocating. Safe to call
 * from an interrupt handler while other code reserves or sets leaves.
 * @param array The sparse array to read.
 * @param index Index of the element.
 * @return      A pointer to the element, or NULL if index is at or above the
 *              capacity or the element's leaf does not exist yet.
 */
DSDECL(void*, sparse_array_lookup(
    _In_ sparse_array_t* array,
    _In_ size_t          index));

/**
 * Returns the element at index, allocating and zeroing its leaf first when
 * the leaf is missing. Several threads may reserve at the same time. They all
 * get the same element address. A caller whose new leaf lost the race frees
 * it again. Calls dsalloc, so do not call this while holding a spinlock or
 * with interrupts disabled.
 * @param array      The sparse array to update.
 * @param index      Index of the element.
 * @param elementOut Receives the element pointer. Unchanged on failure.
 * @return           0 on success. -1 with errno set to EINVAL for a missing
 *                   argument, ERANGE if index is at or above the capacity, or
 *                   ENOMEM if the leaf could not be allocated. The array is
 *                   unchanged on failure.
 */
DSDECL(int, sparse_array_reserve(
    _In_  sparse_array_t* array,
    _In_  size_t          index,
    _Out_ void**          elementOut));

/**
 * Installs caller storage as leaf leafIndex, for memory that must exist before
 * the heap does. Never allocates. The caller guarantees that storage holds
 * leaf_elements * element_size bytes, is zero-filled and stays valid until
 * sparse_array_destroy, which does not free it.
 * @param array     The sparse array to update.
 * @param leafIndex Index of the leaf (element index >> leaf_shift).
 * @param storage   Leaf storage. Must be aligned to SPARSE_ARRAY_ALIGNMENT.
 * @return          0 on success. -1 with errno set to EINVAL for a missing or
 *                  misaligned argument, ERANGE if leafIndex is at or above
 *                  leaf_count, or EEXIST if the leaf is already present.
 */
DSDECL(int, sparse_array_set(
    _In_ sparse_array_t* array,
    _In_ size_t          leafIndex,
    _In_ void*           storage));

/**
 * Calls enumFunction for every element of every leaf that exists, in index
 * order, including elements that are still zero. Missing leaves are skipped,
 * and indices at or above the capacity are never visited. The callback
 * decides which elements are in use. A leaf that is reserved while this runs
 * may or may not be visited.
 * @param array        The sparse array to walk.
 * @param enumFunction Called with the index, the element and context. A
 *                     non-zero return value stops the walk.
 * @param context      Passed to enumFunction unchanged.
 */
DSDECL(void, sparse_array_enumerate(
    _In_ sparse_array_t*     array,
    _In_ sparse_array_enumfn enumFunction,
    _In_ void*               context));

_CODE_END

#endif //!__LIBDS_SPARSE_ARRAY_H__
