/**
 * Copyright, Philip Meulengracht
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

// Copies between kernel memory and the memory of a program. Only the instructions in this
// file may touch a program's page on purpose, as the page fault handler looks at the address
// of the instruction (usercopy.c):
// - A fault between NameBegin and NameEnd is one of a copy. When the page cannot be used, the
//   handler continues at NameExit, which ends the copy with an error.
// - The name says whether the handler may fill a missing page. Filling can sleep.
//
// - LDTR and STTR access the program's memory with the rights of the program, so its page
//   permissions apply and PAN can be left as it is. The other loads and stores access the
//   kernel buffer.
// - Every access can be repeated: a fault leaves the registers as they are, and the same
//   instruction runs again. The pointer into the program moves in an instruction of its own.
// - Arguments are x0 = destination, x1 = source and x2 = length. Only x0 to x3 are used, so
//   the exit has nothing to give back. The result in w0 is 0, or 1 when a page could not be
//   used. What was copied until then stays.
.text

.macro user_copy name
.p2align 2
.globl Arm64CopyFromUser\name
Arm64CopyFromUser\name:
    cmp x2, #8
    b.hs .Lfrom_words\name
    b .Lfrom_tail\name

.globl Arm64CopyToUser\name
Arm64CopyToUser\name:
    cmp x2, #8
    b.hs .Lto_words\name
    b .Lto_tail\name

.globl Arm64Copy\name\()Begin
Arm64Copy\name\()Begin:
.Lfrom_words\name:
    ldtr x3, [x1]
    add x1, x1, #8
    str x3, [x0], #8
    sub x2, x2, #8
    cmp x2, #8
    b.hs .Lfrom_words\name

.Lfrom_tail\name:
    cbz x2, .Ldone\name

.Lfrom_byte\name:
    ldtrb w3, [x1]
    add x1, x1, #1
    strb w3, [x0], #1
    subs x2, x2, #1
    b.ne .Lfrom_byte\name
    b .Ldone\name

.Lto_words\name:
    ldr x3, [x1], #8
    sttr x3, [x0]
    add x0, x0, #8
    sub x2, x2, #8
    cmp x2, #8
    b.hs .Lto_words\name

.Lto_tail\name:
    cbz x2, .Ldone\name

.Lto_byte\name:
    ldrb w3, [x1], #1
    sttrb w3, [x0]
    add x0, x0, #1
    subs x2, x2, #1
    b.ne .Lto_byte\name
.globl Arm64Copy\name\()End
Arm64Copy\name\()End:

.Ldone\name:
    mov w0, wzr
    ret

.globl Arm64Copy\name\()Exit
Arm64Copy\name\()Exit:
    mov w0, #1
    ret
.endm

    user_copy MayFill
    user_copy MustNotFill
