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

#include <stdlib.h>

#include "doomtype.h"
#include "i_printf.h"
#include "m_array.h"
#include "m_misc.h"
#include "m_swap.h"
#include "w_wad.h"
#include "w_internal.h"

#include "miniz.h"

typedef struct
{
    int index;
    const char *filename;
} record_t;

struct archive_s
{
    mz_zip_archive *zip;
    record_t *directory;
};

static archive_t *archives;

static void ConvertSlashes(char *path)
{
    for (char *p = path; *p; ++p)
    {
        if (*p == '\\')
        {
            *p = '/';
        }
    }
}

static boolean FileInDir(const char *filename, const char *dir)
{
    char *path = M_StringDuplicate(filename);
    ConvertSlashes(path);

    boolean result;

    if (!strcmp(dir, "."))
    {
        char *name = M_DirName(path);
        result = !strcmp(name, ".");
        free(name);
    }
    else
    {
        const size_t len = strlen(dir);
        result = !strncasecmp(path, dir, len) && path[len] == '/';
    }

    free(path);

    return result;
}

static boolean ValidSpriteFrame(char frame)
{
    return frame == '^'
        || frame == '\\'
        || frame == '['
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

static void ReadZipEntryRange(mz_zip_archive *zip, int index, int offset,
                              void *dest, int size)
{
    byte buffer[4096];
    mz_zip_reader_extract_iter_state *state;

    state = mz_zip_reader_extract_iter_new(zip, index, 0);
    if (!state)
    {
        I_Error("mz_zip_reader_extract_iter_new failed");
    }

    while (offset > 0)
    {
        const int chunk = MIN(offset, (int) sizeof(buffer));
        if (mz_zip_reader_extract_iter_read(state, buffer, chunk) != chunk)
        {
            mz_zip_reader_extract_iter_free(state);
            I_Error("mz_zip_reader_extract_iter_read failed");
        }
        offset -= chunk;
    }

    if (size > 0
        && mz_zip_reader_extract_iter_read(state, dest, size) != size)
    {
        mz_zip_reader_extract_iter_free(state);
        I_Error("mz_zip_reader_extract_iter_read failed");
    }

    mz_zip_reader_extract_iter_free(state);
}

static void AddWadFromZip(w_handle_t handle, const char *name, int index,
                          size_t data_size)
{
    I_Printf(VB_INFO, " - adding %s", name);

    mz_zip_archive *zip = handle.p1.archive->zip;

    wadinfo_t header;

    if (sizeof(header) > data_size)
    {
        I_Error("Error reading header from %s", name);
    }

    ReadZipEntryRange(zip, index, 0, &header, sizeof(header));

    if (strncmp(header.identification, "IWAD", 4)
        && strncmp(header.identification, "PWAD", 4))
    {
        I_Error("Wad file %s doesn't have IWAD or PWAD id", name);
    }

    header.numlumps = LONG(header.numlumps);
    if (header.numlumps == 0)
    {
        I_Printf(VB_WARNING, "Wad file %s is empty", name);
        return;
    }

    header.infotableofs = LONG(header.infotableofs);
    if (header.infotableofs + header.numlumps * sizeof(filelump_t) > data_size)
    {
        I_Printf(VB_WARNING, "Error seeking offset from %s", name);
        return;
    }

    const int length = header.numlumps * sizeof(filelump_t);
    filelump_t *fileinfo = malloc(length);
    if (!fileinfo)
    {
        I_Error("Failed to allocate file table from %s", name);
    }

    ReadZipEntryRange(zip, index, header.infotableofs, fileinfo, length);

    const char *wadname = M_StringDuplicate(name);
    array_push(wadfiles, wadname);

    numlumps += header.numlumps;

    for (int i = 0; i < header.numlumps; i++)
    {
        lumpinfo_t item = {0};
        M_CopyLumpName(item.name, fileinfo[i].name);
        int size = LONG(fileinfo[i].size);
        int position = LONG(fileinfo[i].filepos);
        if (position + size > data_size)
        {
            I_Error("Error reading lump %d from %s", i, wadname);
        }
        item.size = size;

        item.module = &w_zip_module;
        w_handle_t local_handle = {.p1.archive = handle.p1.archive,
                                   .p2.index = index,
                                   .offset = position,
                                   .priority = handle.priority};
        item.handle = local_handle;
 
        // [FG] WAD file that contains the lump
        item.wad_file = wadname;
        array_push(lumpinfo, item);
    }

    free(fileinfo);
}

static boolean W_ZIP_AddDir(w_handle_t handle, const char *path,
                            const char *start_marker, const char *end_marker)
{
    archive_t *archive = handle.p1.archive;
    mz_zip_archive *zip = archive->zip;

    char *dir = M_StringDuplicate(path);
    ConvertSlashes(dir);

    int startlump = numlumps;

    for (int pass = 0; pass < 2; ++pass)
    {
        for (int i = 0; i < mz_zip_reader_get_num_files(zip); ++i)
        {
            const record_t record = archive->directory[i];

            mz_zip_archive_file_stat stat;
            mz_zip_reader_file_stat(zip, record.index, &stat);

            if (stat.m_is_directory)
            {
                continue;
            }

            if (!FileInDir(record.filename, dir))
            {
                continue;
            }

            const boolean is_wad = M_StringCaseEndsWith(record.filename, ".wad");

            if (is_wad != (pass == 0))
            {
                continue;
            }

            if (is_wad)
            {
                AddWadFromZip(handle, record.filename, record.index,
                              stat.m_uncomp_size);
                continue;
            }

            if (W_SkipFile(record.filename))
            {
                continue;
            }

            if (startlump == numlumps && start_marker)
            {
                W_AddMarker(start_marker);
            }

            lumpinfo_t item = {0};

            W_ExtractFileBase(stat.m_filename, item.name);

            if (start_marker && !strcmp(start_marker, "S_START")
                && !ValidSpriteLumpName(item.name))
            {
                continue;
            }

            item.size = stat.m_uncomp_size;

            item.module = &w_zip_module;
            w_handle_t local_handle = {.p1.archive = archive,
                                       .p2.index = record.index,
                                       .offset = 0,
                                       .wad_file = handle.wad_file,
                                       .priority = handle.priority};
            item.handle = local_handle;
            item.wad_file = handle.wad_file;

            array_push(lumpinfo, item);
            numlumps++;
        }
    }

    if (numlumps > startlump && end_marker)
    {
        W_AddMarker(end_marker);
    }

    free(dir);
    return true;
}

static int compare_records(const void *a, const void *b)
{
    const record_t *arg1 = a;
    const record_t *arg2 = b;

    return strcasecmp(arg1->filename, arg2->filename);
}

static w_type_t W_ZIP_Open(const char *path, w_handle_t *handle)
{
    mz_zip_archive *zip = calloc(1, sizeof(*zip));

    if (!mz_zip_reader_init_file(zip, path, MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY))
    {
        free(zip);
        return W_NONE;
    }

    const int num_files = mz_zip_reader_get_num_files(zip);
    record_t *directory = malloc(num_files * sizeof(*directory));
    for (int i = 0; i < num_files; ++i)
    {
        directory[i].index = i;
        int size = mz_zip_reader_get_filename(zip, i, NULL, 0);
        char *filename = malloc(size);
        mz_zip_reader_get_filename(zip, i, filename, size);
        directory[i].filename = filename;
    }
    qsort(directory, num_files, sizeof(*directory), compare_records);

    I_Printf(VB_INFO, " adding %s", path);

    archive_t archive = {zip, directory};
    array_push(archives, archive);
    handle->p1.archive = array_end(archives) - 1;

    return W_DIR;
}

static void W_ZIP_Read(w_handle_t handle, void *dest, int size)
{
    ReadZipEntryRange(handle.p1.archive->zip, handle.p2.index, handle.offset,
                      dest, size);
}

static void W_ZIP_Close(void)
{
    for (int i = 0; i < array_size(archives); ++i)
    {
        mz_zip_reader_end(archives[i].zip);
    }
}

w_module_t w_zip_module =
{
    W_ZIP_AddDir,
    W_ZIP_Open,
    NULL,
    W_ZIP_Read,
    W_ZIP_Close
};
