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

//#define __TRACE

#include <ddk/utils.h>
#include <ds/mstring.h>
#include <os/services/file.h>
#include <os/services/path.h>
#include <stdlib.h>
#include <string.h>
#include "process.h"
#include "private.h"

static mstring_t*
__TestRamdiskPath(
        _In_ const char* basePath,
        _In_ const char* path)
{
    oserr_t    osStatus;
    mstring_t* temporaryResult;
    TRACE("__TestRamdiskPath(basePath=%s, path=%s)", basePath, path);

    // create the full path for the ramdisk
    temporaryResult = mstr_fmt("%s/%s", basePath, path);
    if (temporaryResult == NULL) {
        return NULL;
    }

    // try to find the file in the ramdisk
    osStatus = PmBootstrapFindRamdiskFile(temporaryResult, NULL, NULL);
    if (osStatus == OS_EOK) {
        return temporaryResult;
    }
    mstr_delete(temporaryResult);
    return NULL;
}

static oserr_t
__ResolveRelativePath(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  const char*                path,
        _Out_ mstring_t**                fullPathOut)
{
    oserr_t            oserr;
    OSFileDescriptor_t fileDescriptor;
    char*              ldPathValue;
    bool               found = false;
    TRACE("__ResolveRelativePath(path=%s)", path);

    // The caller reads the full path only on OS_EOK. Clear it anyway, so a
    // caller that frees it after a failure frees nothing.
    *fullPathOut = NULL;

    // get the other side of LDPATH=
    ldPathValue = strchr(loadContext->Paths, '=');
    ldPathValue++;

    for (char* i = strtok(ldPathValue, ";"); i; i = strtok(NULL, ";")) {
        char* combined = OSPathJoin(i, path);
        TRACE("__ResolveRelativePath testing %s", combined);
        if (strstr(combined, "/initfs/") != NULL) {
            mstring_t* result = __TestRamdiskPath(i, path);
            if (result) {
                *fullPathOut = mstr_new_u8(combined);
                found = true;
                free(combined);
                break;
            }
        } else {
            oserr = GetFileInformationFromPath(
                    combined,
                    1,
                    &fileDescriptor
            );
            if (oserr == OS_EOK) {
                *fullPathOut = mstr_new_u8(combined);
                found = true;
                free(combined);
                break;
            }
        }
        free(combined);
    }

    // No load path holds the file. The full path was never set, so the
    // caller must not go on with it.
    if (!found) {
        return OS_ENOENT;
    }
    if (*fullPathOut == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

oserr_t
PEResolvePath(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  mstring_t*                 path,
        _Out_ mstring_t**                fullPathOut)
{
    oserr_t oserr = OS_EOK;
    char*   cpath;
    ENTRY("ResolveFilePath(path=%ms)", path);

    if (mstr_at(path, 0) != U'/') {
        cpath = mstr_u8(path);
        if (cpath == NULL) {
            return OS_EOOM;
        }

        // If we don't even have an environmental identifier present, we
        // have to get creative and guess away
        oserr = __ResolveRelativePath(loadContext, cpath, fullPathOut);
        free(cpath);
    } else {
        // Assume absolute path
        *fullPathOut = mstr_clone(path);
    }

    EXIT("ResolveFilePath");
    return oserr;
}
