/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The events lock and the wake-up of the worker.
 *
 * Answers and events of the USB host controller driver reach this driver on
 * the job that runs the module's event loop. The shared Ethernet code holds
 * the adapter lock across every callback, and a callback may wait for an
 * answer from the controller driver. If the event loop job waited for the
 * adapter lock at that moment, the answer could never arrive and both jobs
 * would wait forever.
 *
 * So the event loop job never takes the adapter lock. It takes the events
 * lock, stores what an event brought and wakes the worker. The worker takes
 * the adapter lock and does the rest. The events lock is only held for a few
 * lines that neither wait nor make a request. It protects the list of
 * adapters, what a pipe expects and has received (see pipes.h) and the link
 * state of the interrupt endpoint (see notify.h).
 */

#ifndef __USB_CDC_EVENTS_H__
#define __USB_CDC_EVENTS_H__

#include <os/osdefs.h>

/**
 * @brief Takes the events lock. The caller must not wait or make a request
 * to another program while it holds the lock.
 */
__EXTERN void
UsbCdcEventsLock(void);

/**
 * @brief Releases the events lock.
 */
__EXTERN void
UsbCdcEventsUnlock(void);

/**
 * @brief Makes the worker run a pass over all adapters soon. The caller must
 * hold the events lock.
 */
__EXTERN void
UsbCdcEventsWakeWorker(void);

#endif //!__USB_CDC_EVENTS_H__
