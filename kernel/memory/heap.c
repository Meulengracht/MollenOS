/**
 * MollenOS
 *
 * Copyright 2019, Philip Meulengracht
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
 * System Memory Allocator (Based on SLAB design)
 * 
 */

#define __MODULE "HEAP"
//#define __TRACE

#include <arch/utils.h>
#include <arch/irqstate.h>
#include <assert.h>
#include <debug.h>
#include <ds/list.h>
#include <heap.h>
#include <mutex.h>
#include <memoryspace.h>
#include <machine.h>
#include <string.h>

#define MEMORY_OVERRUN_PATTERN                      0xA5A5A5A5U
#define MEMORY_SLAB_ONSITE_THRESHOLD                512
#define MEMORY_ATOMIC_CACHE(Cache, Core)            (MemoryAtomicCache_t*)((Cache)->AtomicCaches + ((Core) * (sizeof(MemoryAtomicCache_t) + ((Cache)->ObjectCount * sizeof(void*)))))
#define MEMORY_ATOMIC_ELEMENT(AtomicCache, Element) ((uintptr_t**)((uintptr_t)(AtomicCache) + sizeof(MemoryAtomicCache_t) + ((Element) * sizeof(void*))))
#define MEMORY_SLAB_ELEMENT(Cache, Slab, Element)   (void*)((uintptr_t)(Slab)->Address + ((Element) * ((Cache)->ObjectSize + (Cache)->ObjectPadding)))

// Slab size is equal to a page size, and memory layout of a slab is as below
// FreeBitmap | Object | Object | Object |
typedef struct MemorySlab {
    element_t  Header;
    int        NumberOfFreeObjects;
    uintptr_t* Address;  // Points to first object
    uint8_t*   FreeBitmap;
} MemorySlab_t;

// Memory Atomic Cache is followed directly by the buffer area for pointers
// MemoryAtomicCache_t | Pointer | Pointer | Pointer | Pointer | MemoryAtomicCache_t ...
typedef struct MemoryAtomicCache {
    _Atomic(int) Available;
    int          Limit;
} MemoryAtomicCache_t;

typedef struct MemoryCache {
    const char*      Name;
    Mutex_t          SyncObject;
    unsigned int     Flags;

    size_t           ObjectSize;
    size_t           ObjectAlignment;
    size_t           ObjectPadding;
    int              ObjectCount;      // Count per slab
    int              PageCount;
    int              NumberOfFreeObjects;
    void           (*ObjectConstructor)(struct MemoryCache*, void*);
    void           (*ObjectDestructor)(struct MemoryCache*, void*);

    int              SlabOnSite;
    size_t           SlabStructureSize;
    list_t           FreeSlabs;
    list_t           PartialSlabs;
    list_t           FullSlabs;

    uintptr_t        AtomicCaches;
} MemoryCache_t;

// Heap operations also run under IRQ spinlocks and in interrupt handlers.
// Keep the owner non-preemptible and never put a contending allocator to sleep.
// Retain recursive ownership for nested slab metadata allocation/free paths.
static irqstate_t
__CacheLock(MemoryCache_t* cache)
{
    irqstate_t state = ArchIrqStateDisable();
    while (MutexTryLock(&cache->SyncObject) != OS_EOK) {
        MemorySpaceSyncProcessPending();
    }
    return state;
}

static void
__CacheUnlock(MemoryCache_t* cache, irqstate_t state)
{
    MutexUnlock(&cache->SyncObject);
    ArchIrqStateRestore(state);
}

// All the standard caches DO not use contigious memory
static MemoryCache_t g_initialCache = { 0 };
static struct FixedCache {
    size_t         ObjectSize;
    const char*    Name;
    MemoryCache_t* Cache;
    unsigned int   InitializationFlags;
} g_defaultCaches[] = {
    { 32,     "size32_cache",     NULL, HEAP_CACHE_DEFAULT },
    { 64,     "size64_cache",     NULL, HEAP_CACHE_DEFAULT },
    { 128,    "size128_cache",    NULL, HEAP_CACHE_DEFAULT },
    { 256,    "size256_cache",    NULL, HEAP_CACHE_DEFAULT },
    { 512,    "size512_cache",    NULL, HEAP_CACHE_DEFAULT },
    { 1024,   "size1024_cache",   NULL, HEAP_CACHE_DEFAULT },
    { 2048,   "size2048_cache",   NULL, HEAP_CACHE_DEFAULT },
    { 4096,   "size4096_cache",   NULL, HEAP_CACHE_DEFAULT },
    { 8192,   "size8192_cache",   NULL, HEAP_CACHE_DEFAULT },
    { 16384,  "size16384_cache",  NULL, HEAP_CACHE_DEFAULT },
    { 32768,  "size32768_cache",  NULL, HEAP_CACHE_DEFAULT },
    { 65536,  "size65536_cache",  NULL, HEAP_CACHE_DEFAULT },
    { 131072, "size131072_cache", NULL, HEAP_CACHE_DEFAULT },
    { 262144, "size262144_cache", NULL, HEAP_CACHE_DEFAULT },
    { 0,      NULL,               NULL, 0 }
};

static uintptr_t
__AllocateVirtualPages(
    _In_ int          pageCount,
    _In_ unsigned int flags)
{
    size_t       pageSize    = GetMemorySpacePageSize();
    unsigned int memoryFlags = MAPPING_COMMIT | MAPPING_DOMAIN;
    uintptr_t    pages[pageCount];
    uintptr_t    address;
    oserr_t      status;

    if (flags & HEAP_CACHE_USERSPACE) {
        memoryFlags |= MAPPING_USERSPACE;
    }

    status = MemorySpaceMap(
            GetCurrentMemorySpace(),
            &(struct MemorySpaceMapOptions) {
                .Pages = &pages[0],
                .Length = pageSize * pageCount,
                .Mask = __MASK,
                .Flags = memoryFlags,
                .PlacementFlags = MAPPING_VIRTUAL_GLOBAL
            },
            &address
    );
    if (status != OS_EOK) {
        ERROR("__AllocateVirtualPages Ran out of memory for allocation in the heap");
        return 0;
    }
    return address;
}

static void
__FreeVirtualPages(
    _In_ uintptr_t Address, 
    _In_ int       PageCount)
{
    size_t     PageSize = GetMemorySpacePageSize();
    oserr_t Status   = MemorySpaceUnmap(
        GetCurrentMemorySpace(), Address, PageSize * PageCount);
    if (Status != OS_EOK) {
        ERROR("Failed to free allocation 0x%" PRIxIN " of size 0x%" PRIxIN "", Address, PageSize * PageCount);
    }
}

static inline struct FixedCache*
__CacheFindFixedSize(
    _In_ size_t size)
{
    struct FixedCache* selected = NULL;
    int                i = 0;

    // Find a cache to do the allocation in
    while (g_defaultCaches[i].ObjectSize != 0) {
        if (size <= g_defaultCaches[i].ObjectSize) {
            selected = &g_defaultCaches[i];
            break;
        }
        i++;
    }
    return selected;
}

static int
__SlabAllocateIndex(
    _In_ MemoryCache_t* Cache,
    _In_ MemorySlab_t*  Slab)
{
    int i;
    
    assert(Slab->NumberOfFreeObjects <= Cache->ObjectCount);
    for (i = 0; i < (int)Cache->ObjectCount; i++) {
        unsigned Block  = i / 8;
        unsigned Offset = i % 8;
        uint8_t  Bit    = (1u << Offset);
        if (!(Slab->FreeBitmap[Block] & Bit)) {
            Slab->FreeBitmap[Block] |= Bit;
            Slab->NumberOfFreeObjects--;
            return i;
        }
    }
    return -1;
}

static void
__SlabFreeIndex(
    _In_ MemoryCache_t* Cache,
    _In_ MemorySlab_t*  Slab,
    _In_ int            Index)
{
    unsigned Block  = Index / 8;
    unsigned Offset = Index % 8;
    uint8_t  Bit    = (1u << Offset);
    assert(Slab->NumberOfFreeObjects < Cache->ObjectCount);
    if (Index < (int)Cache->ObjectCount) {
        Slab->FreeBitmap[Block] &= ~(Bit);
        Slab->NumberOfFreeObjects++;
    }
}

static int
__SlabContainsAddress(
    _In_ MemoryCache_t* Cache,
    _In_ MemorySlab_t*  Slab,
    _In_ uintptr_t      Address)
{
    size_t    ObjectSize = Cache->ObjectSize + Cache->ObjectPadding;
    uintptr_t Base       = (uintptr_t)Slab->Address;
    uintptr_t End        = Base + (Cache->ObjectCount * ObjectSize);
    int       Index      = -1;
    if (Address >= Base && Address < End) {
        Index = (int)((Address - Base) / ObjectSize);
        assert(Index >= 0);
        assert(Index < Cache->ObjectCount);
    }
    return Index;
}

static void
__SlabInitalizeObjects(MemoryCache_t* Cache, MemorySlab_t* Slab)
{
    uintptr_t Address = (uintptr_t)Slab->Address;
    int       i;

    for (i = 0; i < Cache->ObjectCount; i++) {
        if (Cache->ObjectConstructor) {
            Cache->ObjectConstructor(Cache, (void*)Address);
        }

        Address += Cache->ObjectSize;
        if (Cache->Flags & HEAP_DEBUG_OVERRUN) {
            *((uint32_t*)Address) = MEMORY_OVERRUN_PATTERN;
        }
        Address += Cache->ObjectPadding;
    }
}

static void 
__SlabDestroyObjects(
    _In_ MemoryCache_t* Cache,
    _In_ MemorySlab_t*  Slab)
{
    uintptr_t Address = (uintptr_t)Slab->Address;
    int       i;

    for (i = 0; i < Cache->ObjectCount; i++) {
        if (Cache->ObjectDestructor) {
            Cache->ObjectDestructor(Cache, (void*)Address);
        }
        Address += Cache->ObjectSize + Cache->ObjectPadding;
    }
}

static MemorySlab_t* 
__SlabCreate(
    _In_ MemoryCache_t* cache)
{
    MemorySlab_t* slab;
    uintptr_t     objectAddress;
    uintptr_t     dataAddress = __AllocateVirtualPages(cache->PageCount, cache->Flags);
    
    if (!dataAddress) {
        ERROR("[heap] [__SlabCreate] failed to allocate virtual memory for slab");
        return NULL;
    }

    if (cache->SlabOnSite) {
        slab          = (MemorySlab_t*)dataAddress;
        objectAddress = dataAddress + cache->SlabStructureSize;
        if (cache->ObjectAlignment != 0 && (objectAddress % cache->ObjectAlignment)) {
            objectAddress += cache->ObjectAlignment - (objectAddress % cache->ObjectAlignment);
        }
    }
    else {
        // Protect against recursive allocations here, if we are default cache
        // make sure we don't allocate from the same size as us
        if (cache->Flags & HEAP_CACHE_DEFAULT) {
            struct FixedCache* Fixed = __CacheFindFixedSize(cache->SlabStructureSize);
            if (Fixed->ObjectSize == cache->ObjectSize) {
                FATAL(FATAL_SCOPE_KERNEL, "Recursive allocation %u for default cache %u",
                      cache->SlabStructureSize, cache->ObjectSize);
            }
        }

        slab = (MemorySlab_t*)kmalloc(cache->SlabStructureSize);
        if (!slab) {
            ERROR("[heap] [__SlabCreate] failed to allocate a new slab structure");
            return NULL;
        }

        objectAddress = dataAddress;
    }
    TRACE("[heap] [__SlabCreate] objects at 0x%" PRIxIN "", objectAddress);
    
    // Handle debug flags
    if (cache->Flags & HEAP_DEBUG_USE_AFTER_FREE) {
        memset((void*)dataAddress, MEMORY_OVERRUN_PATTERN & 0xFF, (cache->PageCount * GetMemorySpacePageSize()));
    }
    memset(slab, 0, cache->SlabStructureSize);

    ELEMENT_INIT(&slab->Header, 0, slab);
    slab->NumberOfFreeObjects = cache->ObjectCount;
    slab->FreeBitmap          = (uint8_t*)((uintptr_t)slab + sizeof(MemorySlab_t));
    slab->Address             = (uintptr_t*)objectAddress;
    __SlabInitalizeObjects(cache, slab);
    return slab;
}

static void
__SlabDestroy(
    _In_ MemoryCache_t* Cache,
    _In_ MemorySlab_t*  Slab)
{
    __SlabDestroyObjects(Cache, Slab);
    if (!Cache->SlabOnSite) {
        __FreeVirtualPages((uintptr_t) Slab->Address, Cache->PageCount);
        kfree(Slab);
    }
    else {
        __FreeVirtualPages((uintptr_t) Slab, Cache->PageCount);
    }
}

static void
__SlabDumpInformation(
    _In_ MemoryCache_t* cache,
    _In_ MemorySlab_t*  slab)
{
    uintptr_t StartAddress = (uintptr_t)slab->Address;
    uintptr_t EndAddress   = StartAddress + (cache->ObjectCount * (cache->ObjectSize + cache->ObjectPadding));
    
    // Write slab information
    DEBUG(" -- slab: 0x%" PRIxIN " => 0x%" PRIxIN ", FreeObjects %" PRIuIN "", StartAddress, EndAddress, slab->NumberOfFreeObjects);
}

static void
__CacheDumpInformation(
    _In_ MemoryCache_t* cache)
{
    element_t* i;
    
    // Write cache information
    DEBUG("%s: Object Size %" PRIuIN ", Alignment %" PRIuIN ", Padding %" PRIuIN ", Count %" PRIuIN ", FreeObjects %" PRIuIN "",
          cache->Name, cache->ObjectSize, cache->ObjectAlignment, cache->ObjectPadding,
          cache->ObjectCount, cache->NumberOfFreeObjects);
        
    // Dump slabs
    DEBUG("* full slabs");
    _foreach(i, &cache->FullSlabs) {
        __SlabDumpInformation(cache, i->value);
    }
    
    DEBUG("* partial slabs");
    _foreach(i, &cache->PartialSlabs) {
        __SlabDumpInformation(cache, i->value);
    }
    
    DEBUG("* free slabs");
    _foreach(i, &cache->FreeSlabs) {
        __SlabDumpInformation(cache, i->value);
    }
    DEBUG("");
}

struct FindSlabContext {
    MemoryCache_t* Cache;
    uintptr_t      Address;
    int            Found;
};

static int
SlabContainsAddress(
    _In_ int        Unused,
    _In_ element_t* element,
    _In_ void*      contextPointer)
{
    struct FindSlabContext* Context = contextPointer;
    int                     Index   = __SlabContainsAddress(
            Context->Cache, element->value, Context->Address);
    
    if (Index == -1) {
        return LIST_ENUMERATE_CONTINUE;
    }
    
    Context->Found = 1;
    return LIST_ENUMERATE_STOP;
}

static int
__CacheContainsAddress(
    _In_ MemoryCache_t* cache,
    _In_ uintptr_t      address)
{
    irqstate_t             irqState;
    struct FindSlabContext context = {
        .Cache   = cache,
        .Address = address,
        .Found   = 0
    };
    
    TRACE("__CacheContainsAddress(%s, 0x%" PRIxIN ")", cache->Name, address);

    // Check partials first, we have to lock the cache as slabs can 
    // get rearranged as we go, which is not ideal
    irqState = __CacheLock(cache);
    list_enumerate(&cache->PartialSlabs, SlabContainsAddress, &context);
    if (!context.Found) {
        list_enumerate(&cache->FullSlabs, SlabContainsAddress, &context);
    }
    __CacheUnlock(cache, irqState);
    return context.Found;
}

static inline size_t
__CacheCalculateSlabStructureSize(
    _In_ size_t objectsPerSlab)
{
    size_t slabStructure = sizeof(MemorySlab_t);
    // Calculate how many bytes the slab metadata will need
    slabStructure += (objectsPerSlab / 8);
    if (objectsPerSlab % 8) {
        slabStructure++;
    }
    return slabStructure;
}

static size_t
__CacheCalculateAtomicCache(
    _In_ MemoryCache_t* cache)
{
    // number of cpu * cpu_cache_objects + number of cpu * objects per slab * pointer size
    size_t bytesRequired = 0;
    int    numberOfCores = atomic_load(&GetMachine()->NumberOfCores);
    
    if (numberOfCores > 1) {
        bytesRequired = (numberOfCores *
                         (sizeof(MemoryAtomicCache_t) + (cache->ObjectCount * sizeof(void*))));
        if (__CacheFindFixedSize(bytesRequired) == NULL) {
            bytesRequired = 0;
        }
    }
    return bytesRequired;
}

static void
__CacheInitializeAtomicCache(
    _In_ MemoryCache_t* cache)
{
    size_t atomicCacheSize = __CacheCalculateAtomicCache(cache);
    int    numberOfCores   = atomic_load(&GetMachine()->NumberOfCores);
    int    i;
    if (atomicCacheSize) {
        cache->AtomicCaches = (uintptr_t)kmalloc(atomicCacheSize);
        if (!cache->AtomicCaches) {
            return;
        }
        
        memset((void*)cache->AtomicCaches, 0, atomicCacheSize);
        for (i = 0; i < numberOfCores; i++) {
            MemoryAtomicCache_t* AtomicCache = MEMORY_ATOMIC_CACHE(cache, i);
            AtomicCache->Available           = 0;
            AtomicCache->Limit               = cache->ObjectCount;
        }
    }
}

static void
__CacheDrainAtomicCache(
    _In_ MemoryCache_t* Cache)
{
    // Send out IPI to all cores to empty their caches and put them into the gloal
    // cache, this should be done when attempting to free up memory.
    // @todo
}

// Object size is the size of the actual object.
// Object alignment is the required alignment before an object starts
// Object padding is a combined size of extra data after each object including alingment
static void
__CacheCalculateSlabSize(
    _In_ MemoryCache_t* cache,
    _In_ size_t         objectSize,
    _In_ size_t         objectAlignment,
    _In_ size_t         objectPadding,
    _In_ int            objectMinCount)
{
    // We only ever accept 1/8th of a page of wasted bytes
    size_t pageSize        = GetMemorySpacePageSize();
    size_t acceptedWastage = (pageSize >> 4U);
    size_t reservedSpace   = 0;
    int    slabOnSite      = 0;
    size_t pageCount       = 1;
    int    i               = 0;
    size_t objectsPerSlab;
    size_t wastage;

    TRACE("__CacheCalculateSlabSize(%s, %" PRIuIN ", %" PRIuIN ", %" PRIuIN ")",
          (cache == NULL ? "null" : cache->Name), objectSize, objectAlignment, objectPadding);

    if ((objectSize + objectPadding) < MEMORY_SLAB_ONSITE_THRESHOLD) {
        objectsPerSlab = pageSize / (objectSize + objectPadding);
        slabOnSite     = 1;
        reservedSpace  = __CacheCalculateSlabStructureSize(objectsPerSlab) + objectAlignment;
    }
    objectsPerSlab = (pageSize - reservedSpace) / (objectSize + objectPadding);
    wastage        = (pageSize - (objectsPerSlab * (objectSize + objectPadding))) - reservedSpace;
    TRACE(" * %" PRIuIN " Objects (%" PRIiIN "), On %" PRIuIN " Pages, %" PRIuIN " Bytes of Waste (%" PRIuIN " Bytes Reserved)",
          objectsPerSlab, slabOnSite, pageCount, wastage, reservedSpace);
    
    // Make sure we always have atleast 1 element
    while (objectsPerSlab == 0 || wastage > acceptedWastage || objectsPerSlab < (size_t)objectMinCount) {
        assert(i != 9); // 8 = 256 pages, allow for no more
        i++;
        pageCount      = (1 << i);
        objectsPerSlab = (pageSize * pageCount) / (objectSize + objectPadding);
        if (slabOnSite) {
            reservedSpace = __CacheCalculateSlabStructureSize(objectsPerSlab) + objectAlignment;
        }
        objectsPerSlab = ((pageSize * pageCount) - reservedSpace) / (objectSize + objectPadding);
        wastage        = ((pageSize * pageCount) - (objectsPerSlab * (objectSize + objectPadding)) - reservedSpace);
    }

    // We do, detect if there is enough room for us to keep the slab on site
    // and still provide proper alignment
    if (!slabOnSite && (wastage >= (__CacheCalculateSlabStructureSize(objectsPerSlab) + objectAlignment))) {
        slabOnSite = 1;
    }

    // We have two special case, as this is an operating system memory allocator, and we use
    // 4096/8192 pretty frequently, we don't want just 1 page per slab, we instead increase this
    // to 16
    if (objectSize == 4096) {
        objectsPerSlab = 16;
        pageCount      = 16;
        slabOnSite     = 0;
        reservedSpace = 0;
    }
    else if (objectSize == 8192) {
        objectsPerSlab = 8;
        pageCount      = 16;
        slabOnSite     = 0;
        reservedSpace = 0;
    }

    // Make sure we calculate the size of the slab in the case it's not allocated on site
    if (reservedSpace == 0) {
        reservedSpace = __CacheCalculateSlabStructureSize(objectsPerSlab);
    }

    if (cache) {
        cache->ObjectCount       = (int)objectsPerSlab;
        cache->SlabOnSite        = slabOnSite;
        cache->SlabStructureSize = reservedSpace;
        cache->PageCount         = (int)pageCount;
    }
    TRACE(" => %" PRIuIN " Objects (%" PRIiIN "), On %" PRIuIN " Pages", objectsPerSlab, slabOnSite, pageCount);
}

void
MemoryCacheConstruct(
    _In_ MemoryCache_t* Cache,
    _In_ const char*    Name,
    _In_ size_t         ObjectSize,
    _In_ size_t         ObjectAlignment,
    _In_ int            ObjectMinCount,
    _In_ unsigned int   Flags,
    _In_ void(*ObjectConstructor)(struct MemoryCache*, void*),
    _In_ void(*ObjectDestructor)(struct MemoryCache*, void*))
{
    size_t ObjectPadding = 0;
    
    TRACE("[cache_construct] [%s] %u", Name, Flags);

    // Calculate padding
    if (Flags & HEAP_DEBUG_OVERRUN) {
        ObjectPadding += 4;
    }

    if (ObjectAlignment != 0 && ((ObjectSize + ObjectPadding) % ObjectAlignment)) {
        ObjectPadding += ObjectAlignment - ((ObjectSize + ObjectPadding) % ObjectAlignment);
    }

    MutexConstruct(&Cache->SyncObject, MUTEX_FLAG_RECURSIVE);
    Cache->Name                = Name;
    Cache->Flags               = Flags;
    Cache->ObjectSize          = ObjectSize;
    Cache->ObjectAlignment     = ObjectAlignment;
    Cache->ObjectPadding       = ObjectPadding;
    Cache->ObjectConstructor   = ObjectConstructor;
    Cache->ObjectDestructor    = ObjectDestructor;
    Cache->AtomicCaches        = 0;
    Cache->NumberOfFreeObjects = 0;
    
    list_construct(&Cache->FreeSlabs);
    list_construct(&Cache->PartialSlabs);
    list_construct(&Cache->FullSlabs);

    __CacheCalculateSlabSize(Cache, ObjectSize, ObjectAlignment, ObjectPadding, ObjectMinCount);
    
    // We only perform this if it has been requested and is not a default cache
    if (!(Cache->Flags & (HEAP_CACHE_DEFAULT | HEAP_SLAB_NO_ATOMIC_CACHE))) {
        __CacheInitializeAtomicCache(Cache);
    }
    
    // Should we create the initial slab?
    if (Flags & HEAP_INITIAL_SLAB) {
        MemorySlab_t* Slab = __SlabCreate(Cache);
        assert(Slab != NULL);
        Cache->NumberOfFreeObjects = Cache->ObjectCount;
        list_append(&Cache->FreeSlabs, &Slab->Header);
    }
    
    TRACE("[cache_construct] [%s] number of objects %i/%i", 
        Cache->Name, Cache->NumberOfFreeObjects, Cache->ObjectCount);
}

MemoryCache_t*
MemoryCacheCreate(
    _In_ const char* Name,
    _In_ size_t      ObjectSize,
    _In_ size_t      ObjectAlignment,
    _In_ int         ObjectMinCount,
    _In_ unsigned int     Flags,
    _In_ void(*ObjectConstructor)(struct MemoryCache*, void*),
    _In_ void(*ObjectDestructor)(struct MemoryCache*, void*))
{
    MemoryCache_t* Cache = (MemoryCache_t*)MemoryCacheAllocate(&g_initialCache);
    if (!Cache) {
        ERROR("[MemoryCacheCreate] failed to allocate a new cache object");
        return NULL;
    }
    
    // Verify the object alignement, the alignment must be atleast the width of the
    // platform pointer, and must end on a boundary of such. We allow zero to be
    // provided so callers don't have to know this already
    if (ObjectAlignment == 0) {
        ObjectAlignment = sizeof(void*);
    }
    
    // Automatically fixup this, but log a warning
    if ((ObjectAlignment % sizeof(void*)) != 0) {
        WARNING("[MemoryCacheCreate] invalid object alignment %" PRIuIN " provided, changing to nearest legal.",
            ObjectAlignment);
        ObjectAlignment += sizeof(void*) - (ObjectAlignment % sizeof(void*));
    }
    
    MemoryCacheConstruct(Cache, Name, ObjectSize, ObjectAlignment, ObjectMinCount, 
        Flags, ObjectConstructor, ObjectDestructor);
    return Cache;
}

static void
__CacheDestroyCallback(
    _In_ element_t* Element,
    _In_ void*      Context)
{
    MemoryCache_t* Cache = Context;
    MemorySlab_t*  Slab  = Element->value;
    __SlabDestroy(Cache, Slab);
}

static void
__CacheDestroyList(
    _In_ MemoryCache_t* Cache,
    _In_ list_t*        List)
{
    list_clear(List, __CacheDestroyCallback, Cache);
}

void
MemoryCacheDestroy(
    _In_ MemoryCache_t* Cache)
{
    // If there are any cpu caches, free them, there is no need to drain the cpu caches
    // here at this point as we assume that when destroying a cache we do it for good reason
    if (Cache->AtomicCaches != 0) {
        kfree((void*)Cache->AtomicCaches);
    }
    __CacheDestroyList(Cache, &Cache->FreeSlabs);
    __CacheDestroyList(Cache, &Cache->PartialSlabs);
    __CacheDestroyList(Cache, &Cache->FullSlabs);
    MemoryCacheFree(&g_initialCache, Cache);
}

void*
MemoryCacheAllocate(
    _In_ MemoryCache_t* Cache)
{
    MemorySlab_t* Slab;
    void*         Allocated;
    int           Index;
    irqstate_t    irqState = ArchIrqStateDisable();
    TRACE("MemoryCacheAllocate(%s)", Cache->Name);

    // Can we allocate from cpu cache? No need to use explicit macros with memory
    // barriers here as there is no risc of other cpus changing the atomic caches
    if (Cache->AtomicCaches != 0) {
        MemoryAtomicCache_t* AtomicCache = MEMORY_ATOMIC_CACHE(Cache, ArchGetProcessorCoreId());
        int Available = atomic_load(&AtomicCache->Available);
        while (Available) {
            if (atomic_compare_exchange_weak(&AtomicCache->Available, &Available, Available - 1)) {
                Allocated = MEMORY_ATOMIC_ELEMENT(AtomicCache, (Available - 1))[0];
                TRACE("[heap] [%s] ATOMIC ALLOC 0x%" PRIxIN " (%u, %u, %u)", 
                    Cache->Name, Allocated, Cache->ObjectSize, Cache->ObjectPadding, Available);
                ArchIrqStateRestore(irqState);
                return Allocated;
            }
        }
    }

    (void)__CacheLock(Cache);
    if (Cache->NumberOfFreeObjects) {
        element_t* Element = list_front(&Cache->PartialSlabs);
        if (Element) {
            Slab = Element->value;
            assert(Slab->NumberOfFreeObjects != 0);
            if (Slab->NumberOfFreeObjects == 1) {
                list_remove(&Cache->PartialSlabs, Element);
            }
        } else {
            Element = list_front(&Cache->FreeSlabs);
            assert(Element != NULL);
            
            Slab = Element->value;
            list_remove(&Cache->FreeSlabs, Element);
            if (Slab->NumberOfFreeObjects > 1) {
                list_append(&Cache->PartialSlabs, Element);
            }
        }
        
        Index = __SlabAllocateIndex(Cache, Slab);
        assert(Index != -1);
        
        if (!Slab->NumberOfFreeObjects) {
            list_append(&Cache->FullSlabs, Element);
        }
        Cache->NumberOfFreeObjects--;
        
        Allocated = MEMORY_SLAB_ELEMENT(Cache, Slab, Index);
    } else if (!(Cache->Flags & HEAP_SINGLE_SLAB)) {
        Slab = __SlabCreate(Cache);
        if (!Slab) {
            __CacheUnlock(Cache, irqState);
            ERROR("[heap] [%s] __SlabCreate returned NULL", Cache->Name);
            return NULL;
        }
        
        Index = __SlabAllocateIndex(Cache, Slab);
        assert(Index != -1);
        
        if (!Slab->NumberOfFreeObjects) {
            list_append(&Cache->FullSlabs, &Slab->Header);
        } else {
            list_append(&Cache->PartialSlabs, &Slab->Header);
            Cache->NumberOfFreeObjects += (Cache->ObjectCount - 1);
        }
        
        Allocated = MEMORY_SLAB_ELEMENT(Cache, Slab, Index);
    } else {
        ERROR("[heap] [%s] ran out of objects %i/%i", Cache->Name,
            Cache->NumberOfFreeObjects, Cache->ObjectCount);
        Allocated = NULL;
        Index     = -1;
    }
    __CacheUnlock(Cache, irqState);

    TRACE(" => 0x%" PRIxIN " (%u [0x%x], %u, %i)", Allocated, Cache->ObjectSize, 
        LODWORD(&Cache->ObjectSize), Cache->ObjectPadding, Index);
    return Allocated;
}

struct FreeContext {
    MemoryCache_t* Cache;
    uintptr_t      Object;
    element_t*     Element;
    int            AddToFree;
};

static int
__FreeInSlab(
    _In_ int        Unused,
    _In_ element_t* Element,
    _In_ void*      ContextPointer)
{
    struct FreeContext* Context = ContextPointer;
    MemorySlab_t*       Slab    = Element->value;
    int                 Index   = __SlabContainsAddress(Context->Cache, Slab, Context->Object);
    int                 Result  = LIST_ENUMERATE_STOP;
    
    if (Index == -1) {
        return LIST_ENUMERATE_CONTINUE;
    }

    __SlabFreeIndex(Context->Cache, Slab, Index);
    if (Slab->NumberOfFreeObjects == Context->Cache->ObjectCount) {
        Context->AddToFree = 1;
        Result |= LIST_ENUMERATE_REMOVE;
    }
    
    Context->Element = Element;
    Context->Cache->NumberOfFreeObjects++;
    
    return Result;
}

void
MemoryCacheFree(
    _In_ MemoryCache_t* cache,
    _In_ void*          object)
{
    irqstate_t         irqState;
    struct FreeContext context = { 
        .Cache     = cache, 
        .Object    = (uintptr_t)object, 
        .Element   = NULL, 
        .AddToFree = 0
    };
    
    TRACE("MemoryCacheFree(%s, 0x%" PRIxIN ")", cache->Name, object);

    // Disable interrupts before manipulating the cache
    irqState = ArchIrqStateDisable();

    // Handle debug flags
    if (cache->Flags & HEAP_DEBUG_USE_AFTER_FREE) {
        memset(object, MEMORY_OVERRUN_PATTERN & 0xFF, cache->ObjectSize);
    }

    // Can we push to cpu cache?
    if (cache->AtomicCaches != 0) {
        TRACE("[heap] [%s] ATOMIC FREE 0x%" PRIxIN, cache->Name, object);
        MemoryAtomicCache_t* atomicCache = MEMORY_ATOMIC_CACHE(cache, ArchGetProcessorCoreId());
        int                  available = atomic_load(&atomicCache->Available);
        while (available < atomicCache->Limit) {
            if (atomic_compare_exchange_weak(&atomicCache->Available, &available, available + 1)) {
                MEMORY_ATOMIC_ELEMENT(atomicCache, available)[0] = object;
                ArchIrqStateRestore(irqState);
                return;
            }
        }
        
        // If the atomic cache is full then drain it
    }

    (void)__CacheLock(cache);
    list_enumerate(&cache->PartialSlabs, __FreeInSlab, &context);
    if (context.AddToFree) {
        list_append(&cache->FreeSlabs, context.Element);
    }
    
    // Element was not present in partial slabs, check the full slabs now
    if (!context.Element) {
        list_enumerate(&cache->FullSlabs, __FreeInSlab, &context);
        if (context.Element) {
            // AddToFree is set if the object was removed already
            if (!context.AddToFree) {
                list_remove(&cache->FullSlabs, context.Element);
            }
            
            // A slab can go directly from full to free if the count is 1
            if (cache->ObjectCount == 1) {
                list_append(&cache->FreeSlabs, context.Element);
            }
            else {
                list_append(&cache->PartialSlabs, context.Element);
            }
        }
    }
    __CacheUnlock(cache, irqState);
}

int MemoryCacheReap(void)
{
    // TODO: Iterate the caches in the system and drain their cpu caches
    // Then start looking at the entirely free slabs, and free them.
    return 0;
}

void* kmalloc(size_t Size)
{
    TRACE("kmalloc(%" PRIuIN ")", Size);
    struct FixedCache* Selected = __CacheFindFixedSize(Size);
    if (Selected == NULL) {
        ERROR("Could not find a cache for size %" PRIuIN "", Size);
        return NULL;
    }

    // If the cache does not exist, we must create it
    if (Selected->Cache == NULL) {
        Selected->Cache = MemoryCacheCreate(Selected->Name, Selected->ObjectSize,
            Selected->ObjectSize, 0, Selected->InitializationFlags, NULL, NULL);
    }
    return MemoryCacheAllocate(Selected->Cache);
}

void* kmalloc_p(size_t Size, uintptr_t* DmaOut)
{
    void* Allocation = kmalloc(Size);
    if (Allocation != NULL && DmaOut != NULL) {
        oserr_t Status = GetMemorySpaceMapping(GetCurrentMemorySpace(),
                                               (vaddr_t)Allocation, 1, DmaOut);
        if (Status != OS_EOK) {
            // ehm what?
            assert(0);
        }
    }
    return Allocation;
}

void kfree(void* Object)
{
    struct FixedCache* selected = NULL;
    int                i = 0;

    if (Object == NULL) {
        return;
    }

    // Find the cache that the allocation was done in
    while (g_defaultCaches[i].ObjectSize != 0) {
        if (g_defaultCaches[i].Cache != NULL) {
            if (__CacheContainsAddress(g_defaultCaches[i].Cache, (uintptr_t) Object)) {
                selected = &g_defaultCaches[i];
                break;
            }
        }
        i++;
    }

    if (selected) {
        MemoryCacheFree(selected->Cache, Object);
        return;
    }

    ERROR("Could not find a cache for object 0x%" PRIxIN "", Object);
    MemoryCacheDump(NULL);
    assert(0);
}

void
MemoryCacheDump(
    _In_ MemoryCache_t* Cache)
{
    size_t maxBlocks  = GetMachine()->NumberOfMemoryBlocks;
    size_t freeBlocks = GetMachine()->NumberOfFreeMemoryBlocks;
    int    i          = 0;
    
    if (Cache != NULL) {
        __CacheDumpInformation(Cache);
        return;
    }
    
    // Otherwise dump default caches
    while (g_defaultCaches[i].ObjectSize != 0) {
        if (g_defaultCaches[i].Cache != NULL) {
            __CacheDumpInformation(g_defaultCaches[i].Cache);
        }
        i++;
    }
    
    // Dump memory information
    DEBUG("\nMemory Stats: %" PRIuIN "/%" PRIuIN " Bytes, %" PRIuIN "/%" PRIuIN " Blocks",
              (maxBlocks - freeBlocks) * GetMemorySpacePageSize(),
              maxBlocks * GetMemorySpacePageSize(), maxBlocks - freeBlocks, maxBlocks);
}

void
MemoryCacheInitialize(void)
{
    // Initialize the default cache and disable atomics for this one
    MemoryCacheConstruct(&g_initialCache, "cache_cache", sizeof(MemoryCache_t),
                         16, 0, HEAP_SLAB_NO_ATOMIC_CACHE,
                         NULL, NULL);
}
