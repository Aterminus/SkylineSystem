// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <pdef.h>

namespace SAF{
    struct file_t;
    struct dir_t;

    enum file_open_mode_t
    {
        FILE_OPEN_MODE_READ,
        FILE_OPEN_MODE_WRITE,
        FILE_OPEN_MODE_READ_WRITE
    };

    struct initrdMount
    {
        file_t* (*open)(struct vfs_mount* mount, char* path, int flags);
        void (*close)(struct vfs_mount* mount, struct file* file);
        void (*read)(struct vfs_mount* mount, struct file* file, void* buf, size_t size, size_t offset);
        void (*write)(struct vfs_mount* mount, struct file* file, void* buf, size_t size, size_t offset);
        void (*_delete)(struct vfs_mount* mount, struct file* file);
        void (*mkdir)(struct vfs_mount* mount, char* path);
        void (*touch)(struct vfs_mount* mount, char* path);

        dir_t (*dir_at)(struct vfs_mount* mount, int idx, char* path);
        void (*delete_dir)(struct vfs_mount* mount, char* path);

        void (*truncate)(struct vfs_mount* mount, struct file* file, size_t new_size);

        char* (*name)(struct vfs_mount* mount);

        void* driver_specific_data;
    };

    struct file_t
    {
        initrdMount* mount;
        int mode;
        void* driver_specific_data;
        char name[256];
        char buffer[512];
        bool isFolder;
        size_t size;
    };

    enum dir_entry_type_e {
        ENTRY_FILE,
        ENTRY_DIR
    };

    struct dir_t
    {
        char name[256];
        int idx;
        bool is_none;
        int type;
    };


    /* ---- 扁平 v2 归档布局常量（与 res/saf/saf2.h 保持一致） --------------- */
    #define S2_MAGIC_NUMBER 0x4843524132464153ull
    #define S2_VERSION       2u
    #define S2_HDR_SIZE     96u
    #define S2_RECORD_SIZE  32u
    #define S2_MAX_NAME      1023u

    initrdMount* initrd_mount(void* saf_image);

    file_t* initrd_open(initrdMount* mount, const char* path, int flags);
    void initrd_close(initrdMount* mount, file_t* f);
    void initrd_read(initrdMount* mount, file_t* f, void* buffer, size_t size, size_t offset);
    dir_t initrd_dir_at(initrdMount* mount, int idx, const char* path);
}
