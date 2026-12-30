/**
 * Copyright 2020, Philip Meulengracht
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
 * Device Manager - Bootstrapper
 * Reads driver configurations from the ramdisk's /modules directory and
 * registers the drivers for matching with devices.
 */

//#define __TRACE

#include <ddk/system/initrd.h>
#include <os/syslog.h>
#include <ds/mstring.h>
#include <core/configparser.h>
#include <core/initrd.h>
#include <errno.h>
#include <os/memory.h>
#include <stdlib.h>
#include <string.h>
#include <vafs/vafs.h>
#include <vafs/reader.h>

#include "drivers-private.h"

static int
__EndsWith(
    _In_ const char* str,
    _In_ const char* suffix)
{
    size_t lenstr;
    size_t lensuffix;

    if (!str || !suffix) {
        return 0;
    }

    lenstr = strlen(str);
    lensuffix = strlen(suffix);
    if (lensuffix > lenstr) {
        return 0;
    }

    return strncmp(str + lenstr - lensuffix, suffix, lensuffix) == 0;
}

static oserr_t
__ReadFile(
    _In_      struct VaFsDirectoryReader* directoryHandle,
    _In_      const char*                 filename,
    _Out_Opt_ void**                      bufferOut,
    _Out_Opt_ size_t*                     lengthOut)
{
    struct VaFsObjectReader* fileHandle;
    struct VaFsMetadata      metadata;
    uint64_t                 bytesRead;
    size_t                   fileSize;
    void*                    fileBuffer;
    int                      status;
    uint64_t                 length;
    TRACE("__ReadFile(filename=%s)", filename);

    status = vafs_directory_reader_open_object_in(directoryHandle, filename, &fileHandle);
    if (status) {
        WARNING("__ReadFile: opening file %s failed: %i (errno %i)", filename, status, errno);
        return OS_ENOENT;
    }

    // Object readers can also represent directories and symlinks. These
    // bootstrap callers require a regular file that fits in addressable memory.
    length = vafs_object_reader_length(fileHandle);
    status = vafs_object_reader_stat(fileHandle, &metadata);
    if (status) {
        ERROR("__ReadFile: stat for file %s failed: %i (errno %i)", filename, status, errno);
        vafs_object_reader_close(fileHandle);
        return OS_EUNKNOWN;
    }

    if (metadata.Type != VaFsEntryType_File && metadata.Type != VaFsEntryType_Hardlink) {
        ERROR("__ReadFile file %s is not a regular file", filename);
        vafs_object_reader_close(fileHandle);
        return OS_EINVALPARAMS;
    }

    if (length > SIZE_MAX) {
        ERROR("__ReadFile file %s is too large", filename);
        vafs_object_reader_close(fileHandle);
        return OS_EINVALPARAMS;
    }

    fileSize = (size_t)length;
    TRACE("__ReadFile: file %s has %zu bytes", filename, fileSize);

    if (bufferOut == NULL) {
        if (lengthOut != NULL) {
            *lengthOut = fileSize;
        }
        vafs_object_reader_close(fileHandle);
        return OS_EOK;
    }

    // Empty files still return an allocated buffer that the caller can free.
    fileBuffer = malloc(fileSize ? fileSize : 1);
    if (!fileBuffer) {
        ERROR("__ReadFile: failed to allocate %zu bytes for file %s", fileSize, filename);
        vafs_object_reader_close(fileHandle);
        return OS_EOOM;
    }

    bytesRead = vafs_object_reader_read(fileHandle, fileBuffer, fileSize);
    if (bytesRead != fileSize) {
        ERROR("__ReadFile: file %s read returned %llu of %zu bytes",
              filename, (unsigned long long)bytesRead, fileSize);
        vafs_object_reader_close(fileHandle);
        free(fileBuffer);
        return OS_EUNKNOWN;
    }
    vafs_object_reader_close(fileHandle);

    *bufferOut = fileBuffer;
    if (lengthOut != NULL) {
        *lengthOut = fileSize;
    }
    return OS_EOK;
}

static oserr_t
__ParseModuleConfiguration(
    _In_ struct VaFsDirectoryReader* directoryHandle,
    _In_ const char*                 name)
{
    struct DriverConfiguration* driverConfig;
    mstring_t*                  path;
    mstring_t*                  yamlPath;
    char*                       yamlPathu8;
    oserr_t                     oserr;
    void*                       buffer;
    size_t                      length;
    TRACE("__ParseModuleConfiguration(name=%s)", name);

    path = mstr_new_u8(name);
    if (!path) {
        ERROR("__ParseModuleConfiguration: failed to allocate path for %s", name);
        return OS_EOOM;
    }

    // The caller selects .dll entries. Each module's configuration uses .yaml.
    yamlPath = mstr_replace_u8(path, ".dll", ".yaml");
    if (yamlPath == NULL) {
        ERROR("__ParseModuleConfiguration: failed to build configuration path for %s", name);
        mstr_delete(path);
        return OS_EOOM;
    }

    yamlPathu8 = mstr_u8(yamlPath);
    if (yamlPathu8 == NULL) {
        ERROR("__ParseModuleConfiguration: failed to encode configuration path for %s", name);
        mstr_delete(yamlPath);
        mstr_delete(path);
        return OS_EOOM;
    }

    oserr = __ReadFile(directoryHandle, yamlPathu8, &buffer, &length);
    if (oserr != OS_EOK) {
        WARNING("__ParseModuleConfiguration: reading configuration for %s failed: %u", name, oserr);
        mstr_delete(yamlPath);
        free(yamlPathu8);
        mstr_delete(path);
        return oserr;
    }
    mstr_delete(yamlPath);
    free(yamlPathu8);

    driverConfig = malloc(sizeof(struct DriverConfiguration));
    if (!driverConfig) {
        ERROR("__ParseModuleConfiguration: failed to allocate configuration for %s", name);
        mstr_delete(path);
        free(buffer);
        return OS_EOOM;
    }

    oserr = DmDriverConfigParseYaml(buffer, length, driverConfig);
    if (oserr != OS_EOK) {
        ERROR("__ParseModuleConfiguration: parsing configuration for %s failed: %u", name, oserr);
        free(buffer);
        mstr_delete(path);
        free(driverConfig);
        return oserr;
    }
    free(buffer);
    mstr_delete(path);

    // The loader accesses the module through the mounted initfs filesystem.
    path = mstr_fmt("/initfs/modules/%s", name);
    if (path == NULL) {
        ERROR("__ParseModuleConfiguration: failed to allocate executable path for %s", name);
        DmDriverConfigDestroy(driverConfig);
        return OS_EOOM;
    }

    // DmDriverAdd keeps driverConfig only on success.
    oserr = DmDriverAdd(path, driverConfig);
    if (oserr != OS_EOK) {
        WARNING("__ParseModuleConfiguration: registering driver %s failed: %u", name, oserr);
        DmDriverConfigDestroy(driverConfig);
    }
    mstr_delete(path);
    return oserr;
}

static oserr_t
__ParseRamdisk(
    _In_ void*  ramdiskBuffer,
    _In_ size_t ramdiskSize)
{
    struct VaFs*                   vafs;
    struct VaFsDirectoryReader*    directoryHandle;
    struct VaFsEntry               entry;
    struct VaFsReaderConfiguration configuration;
    int                            status;
    oserr_t                        moduleStatus;
    unsigned int                   skippedModules = 0;
    TRACE("__ParseRamdisk(size=%zu)", ramdiskSize);

    InitrdConfigureVafsReader(&configuration);
    status = vafs_reader_open_memory(ramdiskBuffer, ramdiskSize, &configuration, &vafs);
    if (status) {
        ERROR("__ParseRamdisk: opening ramdisk reader failed: %i (errno %i)", status, errno);
        return OS_EUNKNOWN;
    }

    status = vafs_directory_reader_open(vafs, "/modules", VaFsLookup_None, &directoryHandle);
    if (status) {
        WARNING("__ParseRamdisk: opening /modules failed: %i (errno %i)", status, errno);
        status = vafs_reader_close(vafs);
        if (status != 0) {
            WARNING("__ParseRamdisk: closing reader after directory-open failure failed: %i", status);
        }
        return OS_ENOTSUPPORTED;
    }

    for (;;) {
        status = vafs_directory_reader_next(directoryHandle, &entry);
        if (status != 0) {
            if (errno != ENOENT) {
                WARNING("__ParseRamdisk: enumerating /modules failed: %i (errno %i)", status, errno);
            } else {
                TRACE("__ParseRamdisk: reached end of /modules");
            }
            break;
        }
        if (entry.Type != VaFsEntryType_File && entry.Type != VaFsEntryType_Hardlink) {
            continue;
        }

        // A module with a missing or bad configuration is skipped. The other
        // modules are independent of it and are still registered.
        if (__EndsWith(entry.Name, ".dll")) {
            moduleStatus = __ParseModuleConfiguration(directoryHandle, entry.Name);
            if (moduleStatus != OS_EOK) {
                WARNING("__ParseRamdisk: skipped module %s: %u", entry.Name, moduleStatus);
                skippedModules++;
            }
        }
    }

    if (skippedModules != 0) {
        WARNING("__ParseRamdisk: %u modules in /modules were skipped", skippedModules);
    }

    // Close the directory reader before the filesystem reader it depends on.
    status = vafs_directory_reader_close(directoryHandle);
    if (status != 0) {
        WARNING("__ParseRamdisk: closing /modules reader failed: %i", status);
    }

    status = vafs_reader_close(vafs);
    if (status != 0) {
        WARNING("__ParseRamdisk: closing ramdisk reader failed: %i", status);
    }
    return OS_EOK;
}

void
DmRamdiskDiscover(void)
{
    oserr_t oserr;
    oserr_t status;
    void*   ramdisk;
    size_t  ramdiskSize;
    TRACE("DmRamdiskDiscover()");

    // The VaFs memory reader requires the ramdisk to stay mapped during discovery.
    oserr = InitrdMap(&ramdisk, &ramdiskSize);
    if (oserr != OS_EOK) {
        ERROR("DmRamdiskDiscover: failed to map ramdisk into address space: %u", oserr);
        return;
    }

    oserr = __ParseRamdisk(ramdisk, ramdiskSize);
    if (oserr != OS_EOK) {
        ERROR("DmRamdiskDiscover: failed to parse ramdisk: %u", oserr);
        // The readers are closed, so the mapping is no longer used.
        status = MemoryFree(ramdisk, ramdiskSize);
        if (status != OS_EOK) {
            WARNING("DmRamdiskDiscover: failed to free %zu bytes of ramdisk memory: %u", ramdiskSize, status);
        }
        return;
    }

    // Discovery has finished reading the mapped image.
    oserr = MemoryFree(ramdisk, ramdiskSize);
    if (oserr != OS_EOK) {
        WARNING("DmRamdiskDiscover: failed to free %zu bytes of ramdisk memory: %u", ramdiskSize, oserr);
    }
}
