/**
 * Copyright 2022, Philip Meulengracht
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
 * Process Flow:
 *  - Startup:          __crt_tls_create(main_thread)
 *  - Cleanup (Normal)  __cxa_exithandlers, tss_cleanup(thread/process), tls_destroy
 *  - Cleanup (Quick)   __cxa_exithandlers, tss_cleanup_quick(thread/process), tls_destroy
 *
 * Thread Flow:
 *  - Startup:          __crt_tls_create(new_thread), __cxa_threadinitialize
 *  - Cleanup:          tss_cleanup(thread), tls_destroy, __cxa_threadfinalize
 */

#ifndef LIBC_KERNEL
#include <assert.h>
#include <ds/hashtable.h>
#include <ds/list.h>
#include <internal/_utils.h>
#include <internal/_tls.h>
#include <os/services/process.h>
#include <os/syslog.h>
#include <os/threads.h>
#include <signal.h>
#include <stdlib.h>
#include "../threads/tss.h"

/**
 * Causes normal program termination to occur.
 * Several cleanup steps are performed:
 *  - functions passed to atexit are called, in reverse order of registration all C streams are flushed and closed
 *  - files created by tmpfile are removed
 *  - control is returned to the host environment. If exit_code is zero or EXIT_SUCCESS, 
 *    an implementation-defined status, indicating successful termination is returned. 
 *    If exit_code is EXIT_FAILURE, an implementation-defined status, indicating unsuccessful 
 *    termination is returned. In other cases implementation-defined status value is returned.
 */
extern void  __cxa_exithandlers(void);
extern int   __cxa_at_quick_exit(void (*fn)(void*), void* dsoHandle);
extern int   __cxa_atexit(void (*fn)(void*), void* argument, void* dsoHandle);
extern void  __cxa_threadfinalize(void);
extern void  __cxa_threadfinalize_quick(void);
extern void* __dso_handle;

struct atexit_handler_entry {
    element_t header;
    void* argument;
    union {
        void     (*atexit_fn)(void*, int);
        tss_dtor_t atexit_dctor;
    } callback;
};

struct atexit_dso_entry {
    void*  dso_handle;
    list_t values;
};

static uint64_t atexit_dso_hash(const void* element);
static int      atexit_dso_cmp(const void* element1, const void* element2);

struct atexit_thread_entry {
    uuid_t      thread_id;
    hashtable_t values;
};

static uint64_t atexit_thread_hash(const void* element);
static int      atexit_thread_cmp(const void* element1, const void* element2);

struct at_exit_manager {
    int        initialized;
    int        ran;
    spinlock_t lock;

    // Contains a hashtable of hashtables, key = thread, value = hashtable
    hashtable_t handlers;
};

static struct at_exit_manager g_at_exit       = { 0, 0, _SPN_INITIALIZER_NP, { 0 } };
static struct at_exit_manager g_at_quick_exit = { 0, 0, _SPN_INITIALIZER_NP, { 0 } };
static int         g_exit_in_progress   = 0;
static int         g_exit_code          = 0;
static spinlock_t  g_exit_lock          = _SPN_INITIALIZER_NP;

static void __initialize_handlers_level_3(
        _In_ struct atexit_dso_entry* entry,
        _In_ void*                    dsoHandle)
{
    entry->dso_handle = dsoHandle;
    list_construct(&entry->values);
}

static int __initialize_handlers_level_2(
        _In_ struct atexit_thread_entry* entry,
        _In_ uuid_t                      threadID)
{
    entry->thread_id = threadID;
    return hashtable_construct(
            &entry->values,
            0,
            sizeof(struct atexit_dso_entry),
            atexit_dso_hash,
            atexit_dso_cmp
    );
}

static int __initialize_handlers_level_1(
        _In_ struct at_exit_manager* manager)
{
    return hashtable_construct(
            &manager->handlers,
            0,
            sizeof(struct atexit_thread_entry),
            atexit_thread_hash,
            atexit_thread_cmp
    );
}

static struct atexit_thread_entry* __get_or_insert_thread(
        _In_ struct at_exit_manager* manager,
        _In_ uuid_t                  threadID)
{
    struct atexit_thread_entry* entry;
    do {
        entry = hashtable_get(&manager->handlers, &(struct atexit_thread_entry) {
                .thread_id = threadID
        });
        if (entry == NULL) {
            struct atexit_thread_entry e;
            __initialize_handlers_level_2(&e, threadID);
            hashtable_set(&manager->handlers, &e);
        }
    } while (entry == NULL);
    return entry;
}

static struct atexit_dso_entry* __get_or_insert_dso(
        _In_ struct atexit_thread_entry* threadEntry,
        _In_ void*                       dsoHandle)
{
    struct atexit_dso_entry* entry;

    do {
        entry = hashtable_get(&threadEntry->values, &(struct atexit_dso_entry) {
                .dso_handle = dsoHandle
        });
        if (entry == NULL) {
            struct atexit_dso_entry e;
            __initialize_handlers_level_3(&e, dsoHandle);
            hashtable_set(&threadEntry->values, &e);
        }
    } while (entry == NULL);
    return entry;
}

static int __register_handler(
        _In_ struct at_exit_manager* manager,
        _In_ uuid_t                  threadID,
        _In_ void                    (*atExitFn)(void*),
        _In_ void*                   argument,
        _In_ void*                   dsoHandle)
{
    struct atexit_thread_entry*  threadEntry;
    struct atexit_dso_entry*     dsoEntry;
    struct atexit_handler_entry* handlerEntry;

    threadEntry = __get_or_insert_thread(manager, threadID);
    if (threadEntry == NULL) {
        return -1;
    }

    dsoEntry = __get_or_insert_dso(threadEntry, dsoHandle);
    if (dsoEntry == NULL) {
        return -1;
    }

    handlerEntry = malloc(sizeof(struct atexit_handler_entry));
    if (handlerEntry == NULL) {
        return -1;
    }

    ELEMENT_INIT(&handlerEntry->header, 0, 0);
    handlerEntry->argument = argument;
    if (threadID != UUID_INVALID) {
        handlerEntry->callback.atexit_dctor = atExitFn;
    } else {
        handlerEntry->callback.atexit_fn = (void(*)(void*, int))atExitFn;
    }
    return list_append(&dsoEntry->values, &handlerEntry->header);
}

int __at_exit_impl(
        _In_ uuid_t threadID,
        _In_ void   (*atExitFn)(void*),
        _In_ void*  argument,
        _In_ void*  dsoHandle)
{
    int status;

    spinlock_acquire(&g_at_exit.lock);
    // Do not register any handlers once we've run primary cleanup
    // to avoid any expectations.
    if (g_at_exit.ran) {
        spinlock_release(&g_at_exit.lock);
        return -1;
    }

    if (!g_at_exit.initialized) {
        status = __initialize_handlers_level_1(&g_at_exit);
        if (status) {
            spinlock_release(&g_at_exit.lock);
            return status;
        }
        g_at_exit.initialized = 1;
    }

    status = __register_handler(&g_at_exit, threadID, atExitFn, argument, dsoHandle);
    spinlock_release(&g_at_exit.lock);
    return status;
}

int __at_quick_exit_impl(
        _In_ uuid_t threadID,
        _In_ void   (*atExitFn)(void*),
        _In_ void*  argument,
        _In_ void*  dsoHandle)
{
    int status;

    spinlock_acquire(&g_at_quick_exit.lock);

    // Do not register any handlers once we've run primary cleanup
    // to avoid any expectations.
    if (g_at_quick_exit.ran) {
        spinlock_release(&g_at_quick_exit.lock);
        return -1;
    }

    if (!g_at_quick_exit.initialized) {
        status = __initialize_handlers_level_1(&g_at_quick_exit);
        if (status) {
            spinlock_release(&g_at_quick_exit.lock);
            return status;
        }
        g_at_quick_exit.initialized = 1;
    }

    status = __register_handler(&g_at_quick_exit, threadID, atExitFn, argument, dsoHandle);
    spinlock_release(&g_at_quick_exit.lock);
    return status;
}

struct __dso_iterate_context {
    uuid_t thread_id;
    int    exit_code;
};

static void
__run_and_clean(
        _In_ element_t* header,
        _In_ void*      userContext)
{
    struct atexit_handler_entry*  handler = (struct atexit_handler_entry*)header;
    struct __dso_iterate_context* context = userContext;
    if (context->thread_id == UUID_INVALID) {
        handler->callback.atexit_fn(handler->argument, context->exit_code);
    } else {
        handler->callback.atexit_dctor(handler->argument);
    }
}

static void
__run_dso_handlers(
        _In_ int         index,
        _In_ const void* element,
        _In_ void*       userContext)
{
    const struct atexit_dso_entry* dsoEntry = element;
    _CRT_UNUSED(index);
    list_clear((list_t*)&dsoEntry->values, __run_and_clean, userContext);
}

void __at_exit_run(
        _In_ struct at_exit_manager* manager,
        _In_ uuid_t                  threadID,
        _In_ void*                   dsoHandle,
        _In_ int                     exitCode)
{
    struct atexit_thread_entry*  threadEntry;
    struct __dso_iterate_context context;

    // ensure that the CRT initialization has gone far enough for the
    // exit manger to have been initialized. Otherwise, there is no reason
    // to look for atexit handlers.
    if (!manager->initialized) {
        return;
    }

    spinlock_acquire(&manager->lock);
    if (threadID == UUID_INVALID && dsoHandle == NULL) {
        manager->ran = 1;
    }

    threadEntry = hashtable_get(&manager->handlers, &(struct atexit_thread_entry) {
        .thread_id = threadID
    });
    if (threadEntry == NULL) {
        goto done;
    }

    context.thread_id = threadID;
    context.exit_code = exitCode;

    // If dsoHandle is NULL, we run all of them
    if (dsoHandle == NULL) {
        hashtable_enumerate(
                &threadEntry->values,
                __run_dso_handlers,
                &context
        );
    } else {
        struct atexit_dso_entry* dsoEntry;
        
        dsoEntry = hashtable_get(
            &threadEntry->values,
            &(struct atexit_dso_entry) {
                .dso_handle = dsoHandle
            }
        );
        if (dsoEntry != NULL) {
            list_clear((list_t*)&dsoEntry->values, __run_and_clean, &context);
        }
    }

done:
    spinlock_release(&manager->lock);
}


void __cxa_at_exit_run(
        _In_ uuid_t threadID,
        _In_ void*  dsoHandle,
        _In_ int    exitCode)
{
    __at_exit_run(&g_at_exit, threadID, dsoHandle, exitCode);
}

int at_quick_exit(void(*fn)(void)) {
    return __cxa_at_quick_exit((void (*)(void*))fn, __dso_handle);
}

int atexit(void (*fn)(void)) {
    return __cxa_atexit((void (*)(void*))fn, NULL, __dso_handle);
}

// Tells processd the exit code. The process ends whatever the answer is, so a
// failure is only logged. The log line needs no service and no memory, but it must
// be written before the C library is cleaned up.
static void
__report_exit_code(
        _In_ int exitCode)
{
    oserr_t oserr = OSProcessTerminate(exitCode);
    if (oserr != OS_EOK) {
        ERROR("exit: processd was not told the exit code %i: %u", exitCode, oserr);
    }
}

void exit(int exitCode)
{
    int ec = exitCode;

    spinlock_acquire(&g_exit_lock);
    if (g_exit_in_progress) {
        // Exit is already in progress, two cases can happen here, either
        // it's the primary thread, which needs to do the primary cleanup, or
        // it's another child thread crowing our exit
        if (ThreadsCurrentId() != __crt_primary_thread()) {
            spinlock_release(&g_exit_lock);
            ThreadsExit(g_exit_code);
        }
        ec = g_exit_code;
    } else {
        g_exit_in_progress = 1;
        g_exit_code        = exitCode;
    }
    spinlock_release(&g_exit_lock);

    // Are we not the primary thread? Then run cleanup for this thread, and interrupt
    // the primary thread, telling it to quit its job :-)
    if (ThreadsCurrentId() != __crt_primary_thread()) {
        ThreadsSignal(__crt_primary_thread(), SIGEXIT);
        ThreadsExit(EXIT_SUCCESS);
    }

    // important here that we use the gracht client BEFORE cleaning up the entire C runtime
    __report_exit_code(exitCode);

    // Otherwise, we are the main thread, which means we will go ahead and do primary
    // program cleanup, the moment we get killed, the rest of threads will be aborted
    // Thread-local objects must die before objects with static storage, while
    // all module TLS blocks are still available to their destructors.
    __tls_run_destructors(NULL);
    tss_cleanup();
    __tls_run_destructors(NULL);
    __at_exit_run(&g_at_exit, UUID_INVALID, NULL, ec);
    __cxa_exithandlers();

    // Exit the primary thread
    ThreadsFastExit(ec);
}

_Noreturn static void __thrd_quick_exit(
        _In_ int exitCode)
{
    __cxa_threadfinalize_quick();
    ThreadsFastExit(exitCode);
}

void quick_exit(int exitCode)
{
    int ec = exitCode;

    spinlock_acquire(&g_exit_lock);
    if (g_exit_in_progress) {
        // Exit is already in progress, two cases can happen here, either
        // it's the primary thread, which needs to do the primary cleanup, or
        // it's another child thread crowing our exit
        if (ThreadsCurrentId() != __crt_primary_thread()) {
            spinlock_release(&g_exit_lock);
            __thrd_quick_exit(g_exit_code);
        }
        ec = g_exit_code;
    } else {
        g_exit_in_progress = 1;
        g_exit_code        = exitCode;
    }
    spinlock_release(&g_exit_lock);

    // Are we not the primary thread? Then run cleanup for this thread, and interrupt
    // the primary thread, telling it to quit its job :-)
    if (ThreadsCurrentId() != __crt_primary_thread()) {
        ThreadsSignal(__crt_primary_thread(), SIGEXITQ);
        __thrd_quick_exit(EXIT_SUCCESS);
    }

    // important here that we use the gracht client 
    // BEFORE cleaning up the entire C runtime
    __report_exit_code(exitCode);

    // Only the at_quick_exit handlers are run, objects with thread, automatic
    // and static storage duration are intentionally not destroyed.
    __at_exit_run(&g_at_quick_exit, UUID_INVALID, NULL, ec);
    __cxa_threadfinalize_quick();

    // Use the fast exit which has no cleanup
    ThreadsFastExit(ec);
}

void _Exit(int exitCode)
{
    int ec = exitCode;

    spinlock_acquire(&g_exit_lock);
    if (g_exit_in_progress) {
        // Exit is already in progress, two cases can happen here, either
        // it's the primary thread, which needs to do the primary cleanup, or
        // it's another child thread crowing our exit
        if (ThreadsCurrentId() != __crt_primary_thread()) {
            spinlock_release(&g_exit_lock);
            ThreadsFastExit(g_exit_code);
        }
        ec = g_exit_code;
    } else {
        g_exit_in_progress = 1;
        g_exit_code        = exitCode;
    }
    spinlock_release(&g_exit_lock);

    // Are we not the primary thread? Then run cleanup for this thread, and interrupt
    // the primary thread, telling it to quit its job :-)
    if (ThreadsCurrentId() != __crt_primary_thread()) {
        ThreadsSignal(__crt_primary_thread(), SIGQUIT);
        ThreadsFastExit(ec);
    }

    __report_exit_code(exitCode);
    ThreadsFastExit(ec);
}

uint64_t atexit_dso_hash(const void* element)
{
    const struct atexit_dso_entry* entry = element;
    return (uint64_t)(uintptr_t)entry->dso_handle;
}

int atexit_dso_cmp(const void* element1, const void* element2)
{
    const struct atexit_dso_entry* entry1 = element1;
    const struct atexit_dso_entry* entry2 = element2;
    return entry1->dso_handle == entry2->dso_handle ? 0 : -1;
}

uint64_t atexit_thread_hash(const void* element)
{
    const struct atexit_thread_entry* entry = element;
    return (uint64_t)entry->thread_id;
}

int atexit_thread_cmp(const void* element1, const void* element2)
{
    const struct atexit_thread_entry* entry1 = element1;
    const struct atexit_thread_entry* entry2 = element2;
    return entry1->thread_id == entry2->thread_id ? 0 : -1;
}

#endif //!LIBC_KERNEL
