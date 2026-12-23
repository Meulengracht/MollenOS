/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 * Console Initialization procedure. Contains entry point and environmental
 * setup sequence for all programs with a main function.
 */

#include <errno.h>
#include <gracht/client.h>
#include <internal/_tls.h>
#include <internal/_utils.h>
#include <ioset.h>
#include <os/syslog.h>
#include <os/threads.h>
#include <os/usched/job.h>
#include <os/usched/xunit.h>
#include <stddef.h>
#include <stdlib.h>

extern int    main(int argc, char **argv, char **envp);
extern void   __crt_initialize(thread_storage_t* threadStorage, int isPhoenix);
extern char** __crt_argv(int* argcOut);
extern void   __crt_client_read_message(void);

// Reads the messages of the runtime's client for as long as the program runs.
// Without this job a call that waits for another job to read its answer, like
// fopen, never returns. The program cannot work then, so it ends when the job
// cannot be set up.
static void
__ClientReaderMain(
        _In_ void* argument,
        _In_ void* cancellationToken)
{
    // The set holds one descriptor. The second entry lets ioset_wait take the
    // queued event of a message together with the unread message itself.
    struct ioset_event events[2];
    int                setDescriptor;
    int                clientDescriptor = gracht_client_iod(GetGrachtClient());
    int                numEvents;

    _CRT_UNUSED(argument);

    setDescriptor = ioset(0);
    if (setDescriptor < 0) {
        ERROR("__ClientReaderMain failed to create the event set: errno %i", errno);
        exit(-1);
    }

    if (ioset_ctrl(
            setDescriptor, IOSET_ADD,
            clientDescriptor,
            &(struct ioset_event) {
                .data.iod = clientDescriptor,
                .events   = IOSETIN | IOSETCTL | IOSETLVT
            }
    ) != 0) {
        ERROR("__ClientReaderMain failed to listen to client %i: errno %i", clientDescriptor, errno);
        exit(-1);
    }

    while (usched_is_cancelled(cancellationToken) == false) {
        numEvents = ioset_wait(setDescriptor, &events[0], 2, NULL);
        if (numEvents < 0) {
            // exit() closes the set while this job still waits in it. The wait
            // then fails with one of these two, and nothing is left to read.
            if (errno != EBADF && errno != ENOENT) {
                ERROR("__ClientReaderMain failed to wait for messages: errno %i", errno);
            }
            break;
        }

        for (int i = 0; i < numEvents; i++) {
            __crt_client_read_message();
        }
    }
}

static void
__ProgramMain(void* argument, void* cancellationToken)
{
    char** argv;
    char** envp;
    int    argc;
    int    exitCode;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    argv = __crt_argv(&argc);
    envp = (char**)__tls_current()->env_block;
    exitCode = main(argc, argv, envp);
    free(argv);
    exit(exitCode);
}

void
__CrtConsoleEntry(void)
{
    struct thread_storage tls;
	__crt_initialize(&tls, 0);

    // Queue the reader before main, so that it listens to the client before main
    // sends its first request.
    if (usched_job_queue(__ClientReaderMain, NULL) == UUID_INVALID) {
        ERROR("__CrtConsoleEntry failed to queue the client reader");
        ThreadsFastExit(-ENOMEM);
    }
    usched_xunit_main_loop(__ProgramMain, NULL);
}
