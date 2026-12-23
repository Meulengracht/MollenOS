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
 */

#include <errno.h>
#include <internal/_io.h>
#include <internal/_file.h>
#include <stdio.h>
#include <string.h>

int ungetc(
    _In_ int   character,
    _In_ FILE* file)
{
    if (file == NULL || character == EOF) {
        errno = EINVAL;
        return EOF;
    }

    flockfile(file);
    if (!__FILE_CanRead(file)) {
        errno = EACCES;
        goto eof;
    }

    // When doing buffered operations we must always make sure there
    // is a valid buffer. Even for unbuffered streams, in the case of
    // ungetc
    io_buffer_ensure(file);

    // Going back one replaces the byte before the current one. When the buffer has
    // data that is not written yet, another character must not take the place of
    // that byte in the file. So the data is written first, which empties the buffer.
    if ((file->Flags & _IOMOD) && __FILE_BufferPosition(file) > 0 &&
        *(file->Current - 1) != (char)(character & 0xFF)) {
        if (fflush(file)) {
            goto eof;
        }
    }

    // We have a special case of being at the first byte of the
    // buffer, in this case we cannot just go back one. The bytes that
    // are not read yet move one up instead, and that needs room for one more.
    // The bytes of a modified buffer are written to the file from the start of
    // the buffer, so they must stay where they are.
    if (__FILE_BufferPosition(file) == 0) {
        if ((file->Flags & _IOMOD) || file->BytesValid >= file->BufferSize) {
            errno = ENOBUFS;
            goto eof;
        }
        memmove(file->Base + 1, file->Base, file->BytesValid);
        file->BytesValid++;
    } else {
        file->Current--;
    }
    *(file->Current) = (char)(character & 0xFF);
    file->Flags |= _IOUNGET;

    // The stream is not at the end any more. The error flag stays until clearerr.
    file->Flags &= ~(_IOEOF);
    funlockfile(file);
    return (unsigned char)character;

eof:
    funlockfile(file);
    return EOF;
}
