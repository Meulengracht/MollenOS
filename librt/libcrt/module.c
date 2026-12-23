/**
 * Copyright 2017, Philip Meulengracht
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

#define __TRACE

#include <os/services/lookup.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <gracht/server.h>
#include <internal/_tls.h>
#include <internal/_utils.h>
#include <os/usched/xunit.h>
#include <os/usched/job.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <ioset.h>

#include <sys_device_service_client.h>

struct __ModuleOptions {
    uuid_t ID;
};

/**
 * Where the module is in its life. A module runs until it is stopped, which
 * runs its OnUnload. Two paths stop it: the driver contract's stop request
 * during a system shutdown (module-stop.c), and exit(), through atexit and
 * at_quick_exit. Only the first of them runs OnUnload.
 */
enum __ModuleState {
    // OnLoad has run, or is running. Requests and events are handled.
    __MODULE_RUNNING = 0,
    // OnUnload is running. Requests and events are still handled, as the
    // teardown of a driver may need its interrupts and the answers to its
    // own requests.
    __MODULE_STOPPING,
    // OnUnload has finished. The event loop ends at its next event, so no
    // request and no event reaches the driver any more.
    __MODULE_STOPPED
};

// Module Interface
extern oserr_t OnLoad(void);
extern void    OnUnload(void);
extern oserr_t OnEvent(struct ioset_event* event);

static gracht_server_t*         g_server        = NULL;
static struct gracht_link_vali* g_serverLink    = NULL;
static _Atomic(int)             g_moduleState   = __MODULE_RUNNING;

extern void   __crt_initialize(thread_storage_t* threadStorage, int isPhoenix);
extern char** __crt_argv(int* argcOut);
extern void   __crt_client_read_message(void);
extern int    __crt_server_wait(int setDescriptor, int serverDescriptor,
                                struct ioset_event* events, int maxEvents);
extern void   __crt_server_handle_event(gracht_server_t* server, int setDescriptor, int serverDescriptor,
                                        const struct ioset_event* event);

int __crt_get_server_iod(void)
{
    return gracht_link_get_handle((struct gracht_link*)g_serverLink);
}

gracht_server_t* __crt_get_module_server(void)
{
    return g_server;
}

/** 
 * Some modules that operate in a high-volume or high traffic, or even
 * latency-sensitive environment may need to configure a send timeout for
 * their IPC links to avoid stalling on a full client inbox.
 */
void __crt_module_set_send_timeout(uint32_t milliseconds)
{
    gracht_link_vali_set_send_timeout(g_serverLink, milliseconds);
}

/**
 * Stops the module by running OnUnload, unless that has run already. The
 * state is moved from running to stopping with one atomic step, so OnUnload
 * runs at most once, whichever path calls this first. Returns OS_EOK when
 * this call ran OnUnload or it had finished before, and OS_EBUSY while
 * another call is running it.
 */
oserr_t __crt_module_stop(void)
{
    int expected = __MODULE_RUNNING;

    if (!atomic_compare_exchange_strong(&g_moduleState, &expected, __MODULE_STOPPING)) {
        if (expected == __MODULE_STOPPING) {
            TRACE("__crt_module_stop the module is stopping already");
            return OS_EBUSY;
        }
        TRACE("__crt_module_stop the module was stopped before");
        return OS_EOK;
    }

    OnUnload();
    atomic_store(&g_moduleState, __MODULE_STOPPED);
    return OS_EOK;
}

// atexit and at_quick_exit take a function without a result.
static void
__ModuleUnloadAtExit(void)
{
    (void)__crt_module_stop();
}

// The event loop checks this before it hands an event to the driver.
static bool
__ModuleStopped(void)
{
    return atomic_load(&g_moduleState) == __MODULE_STOPPED;
}

static void
__ParseModuleOptions(
        _In_ char**                  argv,
        _In_ int                     argc,
        _In_ struct __ModuleOptions* options)
{
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--id") && (i + 1) < argc) {
            long moduleId = strtol(argv[i + 1], NULL, 10);
            if (moduleId != 0) {
                options->ID = (uuid_t)moduleId;
            }
        }
    }
}

static void
__ModuleMain(
        _In_ void* argument,
        _In_ void* cancellationToken)
{
    struct __ModuleOptions moduleOptions = { UUID_INVALID };
    char**                 argv;
    int                    argc;
    TRACE("__ModuleMain()");

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    argv = __crt_argv(&argc);
    if (argv == NULL) {
        ERROR("__CrtModuleEntry failed to parse arguments");
        exit(-1);
    }

    // parse the options provided for this module
    __ParseModuleOptions(argv, argc, &moduleOptions);

    // Call the driver load function 
    // - This will be run once, before loop
    if (OnLoad() != OS_EOK) {
        exit(-2001);
    }
    if (atexit(__ModuleUnloadAtExit) != 0) {
        ERROR("__ModuleMain failed to register the unload for exit");
    }
    if (at_quick_exit(__ModuleUnloadAtExit) != 0) {
        ERROR("__ModuleMain failed to register the unload for quick_exit");
    }

    // Notify the devicemanager of our successful startup
    if (moduleOptions.ID != UUID_INVALID) {
        struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
        sys_device_notify(
                GetGrachtClient(),
                &msg.base,
                moduleOptions.ID,
                GetNativeHandle(__crt_get_server_iod())
        );
    }
}

static void
__StartGrachtServer(
        _In_ void* argument,
        _In_ void* cancellationToken)
{
    struct ioset_event            events[8];
    gracht_server_configuration_t config;
    IPCAddress_t                  addr = { .Type = IPC_ADDRESS_HANDLE };
    int                           status;
    TRACE("__StartGrachtServer()");
    _CRT_UNUSED(argument);

    // initialize the link
    status = gracht_link_vali_create(&g_serverLink);
    if (status) {
        exit(-2010);
    }
    gracht_link_vali_set_listen(g_serverLink, 1);
    gracht_link_vali_set_address(g_serverLink, &addr);

    // initialize configurations for server
    gracht_server_configuration_init(&config);
    gracht_server_configuration_set_aio_descriptor(&config, ioset(0));
    gracht_server_configuration_set_num_workers(&config, 2); // doesn't matter, should just be > 1

    status = gracht_server_create(&config, &g_server);
    if (status) {
        exit(-2010 - status);
    }

    // after initializing the server we need to add the links we want to listen on
    status = gracht_server_add_link(g_server, (struct gracht_link*)g_serverLink);
    if (status) {
        exit(-2020 - status);
    }

    // listen to client events as well
    ioset_ctrl(
            config.set_descriptor,
            IOSET_ADD,
            gracht_client_iod(GetGrachtClient()),
            &(struct ioset_event) {
                    .data.iod = gracht_client_iod(GetGrachtClient()),
                    .events   = IOSETIN | IOSETCTL | IOSETLVT
            }
    );

    while (usched_is_cancelled(cancellationToken) == false) {
        int num_events = __crt_server_wait(config.set_descriptor, __crt_get_server_iod(), &events[0], 8);
        for (int i = 0; i < num_events; i++) {
            // A stopped driver has released what its requests and events
            // use. The loop ends without reading the event. Events that keep
            // coming are then never read, as nothing waits for them, and the
            // module stays idle until the machine is turned off.
            if (__ModuleStopped()) {
                TRACE("__StartGrachtServer the module is stopped, the event loop ends");
                return;
            }

            if (events[i].data.iod == gracht_client_iod(GetGrachtClient())) {
                __crt_client_read_message();
            } else {
                // Check if the driver had any IRQs registered
                if (OnEvent(&events[i]) == OS_EOK) {
                    continue;
                }
                __crt_server_handle_event(g_server, config.set_descriptor, __crt_get_server_iod(), &events[i]);
            }
        }
    }
}

void __CrtModuleEntry(void)
{
    thread_storage_t threadStorage;
    __crt_initialize(&threadStorage, 0);

    // Queue the gracht job up to allow for server initialization first. This should be
    // queued before the main initializer, as that will most likely register gracht protocols,
    // and that needs gracht server and client to be setup
    usched_job_queue(__StartGrachtServer, NULL);

    // Enter the eternal program loop. This will execute jobs untill exit() is called.
    // We use ServiceInitialize as the programs main function, we expect it to return relatively quick
    // and should be only used to initialize service subsystems.
    usched_xunit_main_loop(__ModuleMain, NULL);
}
