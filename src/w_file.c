//
// Copyright(C) 2024 Roman Fomin
//
// This program is free software; you can redistribute it and/or
// modify it under the terms of the GNU General Public License
// as published by the Free Software Foundation; either version 2
// of the License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include <fcntl.h>
#include <errno.h>

#include "doomtype.h"
#include "i_glob.h"
#include "i_printf.h"
#include "i_system.h"
#include "m_io.h"
#include "m_array.h"
#include "m_misc.h"
#include "m_swap.h"
#include "w_internal.h"
#include "w_wad.h"

static boolean AddWadFromFile(w_handle_t handle, const char *path);

typedef struct
{
    char name[8];
    const char *path;
    w_handle_t handle;
    int lumpnum;
    boolean loaded;
} lazy_map_t;

static lazy_map_t *lazy_maps;

static boolean IsMapsDir(const char *path)
{
    return !strcasecmp(path, "maps") || M_StringCaseEndsWith(path, "/maps");
}

static boolean ValidSpriteFrame(char frame)
{
    return frame == '['
        || frame == '\\'
        || frame == ']'
        || (frame >= 'A' && frame <= 'Z');
}

static boolean ValidSpriteRotation(char rotation)
{
    return rotation >= '0' && rotation <= '8';
}

static boolean ValidSpriteLumpName(const char *name)
{
    if (!name[4] || !name[5])
    {
        return false;
    }

    if (!ValidSpriteFrame(name[4]) || !ValidSpriteRotation(name[5]))
    {
        return false;
    }

    if (!name[6])
    {
        return true;
    }

    return name[7]
        && ValidSpriteFrame(name[6])
        && ValidSpriteRotation(name[7]);
}

static void AddLazyMap(w_handle_t handle, const char *path)
{
    lumpinfo_t item = {0};
    W_ExtractFileBase(path, item.name);
    item.module = &w_file_module;
    item.wad_file = handle.wad_file;
    array_push(lumpinfo, item);
    numlumps++;

    lazy_map_t map = {0};
    M_CopyLumpName(map.name, item.name);
    map.path = M_StringDuplicate(path);
    map.handle = handle;
    map.lumpnum = -1;
    array_push(lazy_maps, map);
}

static boolean W_FILE_AddDir(w_handle_t handle, const char *path,
                             const char *start_marker, const char *end_marker)
{
    int startlump = numlumps;

    for (int pass = 0; pass < 2; ++pass)
    {
        glob_t *glob;

        if (path[0] == '.')
        {
            glob = I_StartGlob(handle.p1.base_path, "*.*",
                               GLOB_FLAG_NOCASE | GLOB_FLAG_SORTED);
        }
        else
        {
            char *s = M_StringJoin(handle.p1.base_path, DIR_SEPARATOR_S, path);
            glob = I_StartGlob(s, "*.*", GLOB_FLAG_NOCASE | GLOB_FLAG_SORTED);
            free(s);
        }

        if (!glob)
        {
            return pass != 0;
        }

        while (true)
        {
            const char *filename = I_NextGlob(glob);
            if (filename == NULL)
            {
                break;
            }

            const boolean is_wad = M_StringCaseEndsWith(filename, ".wad");

            if (is_wad != (pass == 0))
            {
                continue;
            }

            if (is_wad)
            {
                if (IsMapsDir(path))
                {
                    AddLazyMap(handle, filename);
                }
                else
                {
                    AddWadFromFile(handle, filename);
                }
                continue;
            }

            if (W_SkipFile(filename))
            {
                continue;
            }

            if (startlump == numlumps && start_marker)
            {
                W_AddMarker(start_marker);
            }

            lumpinfo_t item = {0};
            W_ExtractFileBase(filename, item.name);

            if (start_marker && !strcmp(start_marker, "S_START")
                && !ValidSpriteLumpName(item.name))
            {
                continue;
            }

            item.size = M_FileLength(filename);

            item.module = &w_file_module;
            w_handle_t local_handle = {.filename = M_StringDuplicate(filename),
                                       .priority = handle.priority};
            item.handle = local_handle;
            item.wad_file = handle.wad_file;

            array_push(lumpinfo, item);
            numlumps++;
        }

        I_EndGlob(glob);
    }

    if (numlumps > startlump && end_marker)
    {
        W_AddMarker(end_marker);
    }

    return true;
}

static FILE **descriptors = NULL;

static boolean AddWadFromFile(w_handle_t handle, const char *path)
{
    FILE *descriptor = M_fopen(path, "rb");
    if (descriptor == NULL)
    {
        I_Printf(VB_WARNING, "Error opening %s (%s)", path, strerror(errno));
        return false;
    }

    wadinfo_t header;

    if (fread(&header, 1, sizeof(header), descriptor) < sizeof(header))
    {
        I_Printf(VB_WARNING, "Error reading header from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        return false;
    }

    if (strncmp(header.identification, "IWAD", 4)
        && strncmp(header.identification, "PWAD", 4))
    {
        fclose(descriptor);
        return false;
    }

    header.numlumps = LONG(header.numlumps);
    if (header.numlumps == 0)
    {
        I_Printf(VB_WARNING, "Wad file %s is empty", path);
        fclose(descriptor);
        return true;
    }

    int length = header.numlumps * sizeof(filelump_t);
    filelump_t *fileinfo = malloc(length);
    if (fileinfo == NULL)
    {
        I_Error("Failed to allocate file table from %s", path);
    }

    header.infotableofs = LONG(header.infotableofs);
    if (fseek(descriptor, header.infotableofs, SEEK_SET) == -1)
    {
        I_Printf(VB_WARNING, "Error seeking offset from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        free(fileinfo);
        return false;
    }

    if (fread(fileinfo, sizeof(filelump_t), header.numlumps, descriptor)
        < header.numlumps)
    {
        I_Printf(VB_WARNING, "Error reading lump directory from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        free(fileinfo);
        return false;
    }

    fclose(descriptor);
    numlumps += header.numlumps;

    for (int i = 0; i < header.numlumps; i++)
    {
        lumpinfo_t item = {0};
        M_CopyLumpName(item.name, fileinfo[i].name);
        item.size = LONG(fileinfo[i].size);

        item.module = &w_file_module;
        w_handle_t local_handle = {.filename = M_StringDuplicate(path),
                                   .p2.position = LONG(fileinfo[i].filepos),
                                   .priority = handle.priority};
        item.handle = local_handle;
        item.wad_file = handle.wad_file;
        array_push(lumpinfo, item);
    }

    free(fileinfo);
    return true;
}

static int AddLazyMapFromFile(lazy_map_t *map)
{
    const int start = numlumps;

    if (!AddWadFromFile(map->handle, map->path))
    {
        return -1;
    }

    for (int i = start; i < numlumps; ++i)
    {
        if (!strncasecmp(lumpinfo[i].name, map->name, 8))
        {
            return i;
        }
    }

    W_AddMarker(map->name);
    lumpinfo_t marker = lumpinfo[numlumps - 1];
    memmove(lumpinfo + start + 1, lumpinfo + start,
            (numlumps - start - 1) * sizeof(*lumpinfo));
    lumpinfo[start] = marker;
    return start;
}

static w_type_t W_FILE_Open(const char *path, w_handle_t *handle)
{
    if (M_DirExists(path))
    {
        handle->p1.base_path = M_StringDuplicate(path);
        return W_DIR;
    }

    FILE *descriptor = M_fopen(path, "rb");
    if (descriptor == NULL)
    {
        return W_NONE;
    }

    I_Printf(VB_INFO, " adding %s", path); // killough 8/8/98

    w_handle_t local_handle = {.p1.descriptor = descriptor,
                               .priority = handle->priority};

    // open the file and add to directory

    if (!M_StringCaseEndsWith(path, ".wad"))
    {
        array_push(descriptors, descriptor);

        lumpinfo_t item = {0};
        W_ExtractFileBase(path, item.name);
        item.size = M_FileLength(path);
        item.module = &w_file_module;
        item.handle = local_handle;
        item.wad_file = handle->wad_file;
        array_push(lumpinfo, item);
        numlumps++;
        return W_FILE;
    }

    // WAD file

    wadinfo_t header;

    if (fread(&header, 1, sizeof(header), descriptor) < sizeof(header))
    {
        I_Printf(VB_WARNING, "Error reading header from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        return W_NONE;
    }

    if (strncmp(header.identification, "IWAD", 4)
        && strncmp(header.identification, "PWAD", 4))
    {
        fclose(descriptor);
        return W_NONE;
    }

    header.numlumps = LONG(header.numlumps);
    if (header.numlumps == 0)
    {
        I_Printf(VB_WARNING, "Wad file %s is empty", path);
        fclose(descriptor);
        return W_NONE;
    }

    int length = header.numlumps * sizeof(filelump_t);
    filelump_t *fileinfo = malloc(length);
    if (fileinfo == NULL)
    {
        I_Error("Failed to allocate file table from %s", path);
    }

    header.infotableofs = LONG(header.infotableofs);
    if (fseek(descriptor, header.infotableofs, SEEK_SET) == -1)
    {
        I_Printf(VB_WARNING, "Error seeking offset from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        free(fileinfo);
        return W_NONE;
    }

    if (fread(fileinfo, sizeof(filelump_t), header.numlumps, descriptor) < header.numlumps)
    {
        I_Printf(VB_WARNING, "Error reading lump directory from %s (%s)", path,
                 strerror(errno));
        fclose(descriptor);
        free(fileinfo);
        return W_NONE;
    }

    array_push(descriptors, descriptor);

    numlumps += header.numlumps;

    const char *wadname = M_StringDuplicate(M_BaseName(path));
    array_push(wadfiles, wadname);

    for (int i = 0; i < header.numlumps; i++)
    {
        lumpinfo_t item = {0};
        M_CopyLumpName(item.name, fileinfo[i].name);
        item.size = LONG(fileinfo[i].size);

        item.module = &w_file_module;
        local_handle.p2.position = LONG(fileinfo[i].filepos);
        item.handle = local_handle;

        // [FG] WAD file that contains the lump
        item.wad_file = wadname;
        array_push(lumpinfo, item);
    }

    free(fileinfo);
    return W_FILE;
}

static int W_FILE_LoadMap(const char *lumpname)
{
    char name[8] = {0};
    M_CopyLumpName(name, lumpname);

    for (int i = 0; i < array_size(lazy_maps); ++i)
    {
        lazy_map_t *map = &lazy_maps[i];

        if (strncasecmp(map->name, name, 8))
        {
            continue;
        }

        if (map->loaded)
        {
            return map->lumpnum;
        }

        map->loaded = true;
        map->lumpnum = AddLazyMapFromFile(map);
        return map->lumpnum;
    }

    return -1;
}

static void W_FILE_Read(w_handle_t handle, void *dest, int size)
{
    FILE *descriptor = handle.filename
        ? M_fopen(handle.filename, "rb")
        : handle.p1.descriptor;

    if (descriptor == NULL)
    {
        I_Error("Error opening %s", handle.filename);
    }

    fseek(descriptor, handle.p2.position, SEEK_SET);
    int bytesread = fread(dest, 1, size, descriptor);

    if (handle.filename)
    {
        fclose(descriptor);
    }

    if (bytesread < size)
    {
        I_Error("only read %d of %d", bytesread, size);
    }
}

static void W_FILE_Close(void)
{
    for (int i = 0; i < array_size(descriptors); ++i)
    {
        fclose(descriptors[i]);
    }
}

w_module_t w_file_module =
{
    W_FILE_AddDir,
    W_FILE_Open,
    W_FILE_LoadMap,
    W_FILE_Read,
    W_FILE_Close
};
