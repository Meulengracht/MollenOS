/**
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
 */

#include <ctype.h>
#include <ds/hashtable.h>
#include <errno.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <os/once.h>
#include "os/services/sharedobject.h"
#include <strings.h>

#include <os/services/lookup.h>
#include <os/mollenos.h>
#include <gracht/link/vali.h>
#include <sys_library_service_client.h>

struct library_element {
    const char* path;
    atomic_int* references;
    Handle_t    handle;
    uintptr_t   entryAddress;
};

static uint64_t so_hash(const void* element);
static int      so_cmp(const void* element1, const void* element2);
static void     so_enumerate(int index, const void* element, void* userContext);

typedef void (*SOInitializer_t)(int);

static hashtable_t g_libraries;
static Mutex_t     g_librariesLock = MUTEX_INIT(MUTEX_PLAIN);
static OnceFlag_t  g_initCalled    = ONCE_FLAG_INIT;
static bool        g_initialized   = false;

static void __InitializeSO(void)
{
    hashtable_construct(
            &g_libraries,
            0,
            sizeof(struct library_element),
            so_hash, so_cmp
    );
    g_initialized = true;
}

// Asks the process service to load a library into this process. The outputs are
// only written when it returns OS_EOK.
static oserr_t
__RequestLibraryLoad(
    _In_  const char* path,
    _Out_ Handle_t*   handleOut,
    _Out_ uintptr_t*  entryAddressOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetProcess());
    uintptr_t                handle;
    uintptr_t                entryAddress;
    oserr_t                  oserr;
    int                      status;

    status = sys_library_load(GetGrachtClient(), &msg.base, __crt_process_id(), path);
    if (status != 0) {
        return OS_EUNKNOWN;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_library_load_result(GetGrachtClient(), &msg.base, &oserr, &handle, &entryAddress);
    if (status != 0) {
        return OS_EPROTOCOL;
    }

    // A reply without a handle is a failed load too, whatever its status says.
    if (oserr == OS_EOK && (Handle_t)handle == HANDLE_INVALID) {
        return OS_EUNKNOWN;
    }

    if (oserr == OS_EOK) {
        *handleOut       = (Handle_t)handle;
        *entryAddressOut = entryAddress;
    }
    return oserr;
}

Handle_t 
OSLibraryLoad(
	_In_ const char* SharedObject)
{
    SOInitializer_t          Initializer;
    struct library_element*  library;
    struct library_element   element;
    Handle_t                 handle = HANDLE_INVALID;
    oserr_t                  oserr;
    uintptr_t                entryAddress = 0;

    // Special case. An empty path means the program's own image as well. The
    // process service would answer the program's entry point for it, which
    // must never run as a library initializer.
    if (SharedObject == NULL || SharedObject[0] == '\0') {
        return HANDLE_GLOBAL;
    }

    assert(__crt_is_phoenix() == 0);

    // Make sure the SO system is initialized. We do this on the first call to load
    // as there is no reason to this before.
    if (!g_initialized) {
        CallOnce(&g_initCalled, __InitializeSO);
    }

    MutexLock(&g_librariesLock);
    library = hashtable_get(&g_libraries, &(struct library_element) { .path = SharedObject });
    if (library) {
        atomic_fetch_add(library->references, 1);
        handle = library->handle;
        MutexUnlock(&g_librariesLock);
        return handle;
    }

    // Allocate the table entry before the library is loaded. If memory runs
    // out here, the process service has nothing loaded that we would have
    // to unload again.
    element.references = (atomic_int*)malloc(sizeof(atomic_int));
    if (!element.references) {
        MutexUnlock(&g_librariesLock);
        _set_errno(ENOMEM);
        return HANDLE_INVALID;
    }

    element.path = strdup(SharedObject);
    if (!element.path) {
        free(element.references);
        MutexUnlock(&g_librariesLock);
        _set_errno(ENOMEM);
        return HANDLE_INVALID;
    }

    oserr = __RequestLibraryLoad(SharedObject, &handle, &entryAddress);
    if (oserr != OS_EOK) {
        MutexUnlock(&g_librariesLock);
        free((void*)element.path);
        free(element.references);
        OsErrToErrNo(oserr);
        return HANDLE_INVALID;
    }

    element.handle = handle;
    element.entryAddress = entryAddress;
    atomic_store(element.references, 1);
    hashtable_set(&g_libraries, &element);
    MutexUnlock(&g_librariesLock);

    // run initializer. TLS must be registered first: this module was not
    // part of the base library set, so DLL_ACTION_TLSREGISTER never ran
    // for it - it also prepares this (loading) thread's TLS block for it.
    Initializer = (SOInitializer_t)(void*)entryAddress;
    if (Initializer != NULL) {
        Initializer(DLL_ACTION_TLSREGISTER);
        Initializer(DLL_ACTION_INITIALIZE);
    }

    OsErrToErrNo(oserr);
    return handle;
}

// Asks the process service for the address of a function. The output is only
// written when it returns OS_EOK.
static oserr_t
__RequestFunctionAddress(
    _In_  Handle_t    handle,
    _In_  const char* function,
    _Out_ uintptr_t*  addressOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetProcess());
    uintptr_t                address;
    oserr_t                  oserr;
    int                      status;

    status = sys_library_get_function(GetGrachtClient(), &msg.base, __crt_process_id(), (uintptr_t)handle, function);
    if (status != 0) {
        return OS_EUNKNOWN;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_library_get_function_result(GetGrachtClient(), &msg.base, &oserr, &address);
    if (status != 0) {
        return OS_EPROTOCOL;
    }

    if (oserr == OS_EOK) {
        *addressOut = address;
    }
    return oserr;
}

void*
OSLibraryLookupFunction(
	_In_ Handle_t       handle,
	_In_ const char*    function)
{
    uintptr_t functionAddress;
    oserr_t   oserr;

    if (handle == HANDLE_INVALID || function == NULL) {
	    _set_errno(EINVAL);
		return NULL;
	}

    // Every other handle comes from OSLibraryLoad, so none can be valid before
    // the first library was loaded. HANDLE_GLOBAL names the program's own
    // image. The process service resolves it without the library table, so
    // it works before any library was loaded.
    if (handle != HANDLE_GLOBAL && !g_initialized) {
        errno = ENOSYS;
        return NULL;
    }

    assert(__crt_is_phoenix() == 0);

    oserr = __RequestFunctionAddress(handle, function, &functionAddress);
    OsErrToErrNo(oserr);
    if (oserr != OS_EOK) {
        return NULL;
    }
    return (void*)functionAddress;
}

struct so_enum_context {
    Handle_t                handle;
    struct library_element* library;
};

// Asks the process service to unload a library. Returns OS_EOK when an answer was
// read, and resultOut then holds what the service said. After any other return
// value it is not known whether the library is still loaded.
static oserr_t
__RequestLibraryUnload(
    _In_  Handle_t handle,
    _Out_ oserr_t* resultOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetProcess());
    oserr_t                  oserr;
    int                      status;

    status = sys_library_unload(GetGrachtClient(), &msg.base, __crt_process_id(), (uintptr_t)handle);
    if (status != 0) {
        return OS_EUNKNOWN;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = sys_library_unload_result(GetGrachtClient(), &msg.base, resultOut);
    if (status != 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
OSLibraryUnload(
	_In_ Handle_t handle)
{
    SOInitializer_t        initialize = NULL;
    struct so_enum_context enumContext;
    const char*            path;
    atomic_int*            referenceCount;
    int                    references;
    oserr_t                requestStatus;
    oserr_t                status = OS_EOK;

	if (handle == HANDLE_INVALID) {
	    _set_errno(EINVAL);
		return OS_EUNKNOWN;
	}
    
    if (handle == HANDLE_GLOBAL) {
        return OS_EOK;
    }

    if (!g_initialized) {
        errno = ENOSYS;
        return OS_ENOTSUPPORTED;
    }

    assert(__crt_is_phoenix() == 0);

    enumContext.handle  = handle;
    enumContext.library = NULL;

    MutexLock(&g_librariesLock);
    hashtable_enumerate(&g_libraries, so_enumerate, &enumContext);
    if (!enumContext.library) {
        MutexUnlock(&g_librariesLock);
        errno = ENOENT;
        return OS_ENOENT;
    }
    
    references = atomic_fetch_sub(enumContext.library->references, 1);
    if (references == 1) {
        // Run finalizer before unload
        initialize = (SOInitializer_t)(void*)enumContext.library->entryAddress;
        if (initialize != NULL) {
            initialize(DLL_ACTION_FINALIZE);
        }

        // The entry only stays when the process service refused, as the handle
        // is still good then. Otherwise the service has dropped the handle, or
        // may have done so when there was no answer. Remove the table entry as
        // well, so the next load of this path asks the process service again.
        // With the entry left in place it would answer the old handle.
        requestStatus = __RequestLibraryUnload(handle, &status);
        if (requestStatus != OS_EOK || status == OS_EOK) {
            path           = enumContext.library->path;
            referenceCount = enumContext.library->references;
            hashtable_remove(&g_libraries, &(struct library_element) { .path = path });
            free((void*)path);
            free(referenceCount);
        }

        if (requestStatus != OS_EOK) {
            status = requestStatus;
        }
        OsErrToErrNo(status);
    }
    MutexUnlock(&g_librariesLock);
    return status;
}

static void so_enumerate(int index, const void* element, void* userContext)
{
    const struct library_element* library     = element;
    struct so_enum_context*       enumContext = userContext;
    if (enumContext->handle == library->handle) {
        enumContext->library = (struct library_element*)library;
    }
}

static uint64_t so_hash(const void* element)
{
    const struct library_element* library = element;
	
    uint8_t* pointer = (uint8_t*)library->path;
	uint64_t hash    = 5381;
	int      character;
	if (!pointer) {
        return 0;
    }

	while ((character = tolower(*pointer)) != 0) {
        hash = ((hash << 5) + hash) + character; /* hash * 33 + c */
	    pointer++;
	}
	return hash;
}

static int so_cmp(const void* element1, const void* element2)
{
    const struct library_element* library1 = element1;
    const struct library_element* library2 = element2;
    return strcasecmp(library1->path, library2->path);
}
