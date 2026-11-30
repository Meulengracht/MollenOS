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
 * SDHCI engine, the type name of the controller state. The structure itself
 * is in controller.h. The headers that controller.h includes declare
 * functions that take a controller, and controller.h needs their structures
 * in return. This header breaks that circle: each of those headers includes
 * this one and uses SDHCIController_t, without seeing the members.
 */

#ifndef __SDHCI_TYPES_H__
#define __SDHCI_TYPES_H__

typedef struct SDHCIController SDHCIController_t;

#endif //!__SDHCI_TYPES_H__
