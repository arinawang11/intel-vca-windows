/*
 * vca_blk_media.c - image file backend for vcablk.
 *
 * The reference host backend serves requests from an image file opened with
 * filp_open() and vfs_read()/kernel_write()/vfs_fsync()
 * (vcablk_bcknd_media.c:32-163).  Here the same contract is expressed with
 * stdio so the engine stays portable.
 *
 * License: GPL-2.0-only
 */
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS 1   /* the portable stdio API is the point */
#endif
#include <stdio.h>
#include <stdlib.h>

#include "vca_blk.h"

#if defined(_MSC_VER)
#include <io.h>
#define VCA_FSEEK(fp, off, whence) \
    (_fseeki64((fp), (__int64)(off), (whence)) == 0)
#define VCA_FTELL(fp)       _ftelli64(fp)
#define VCA_FSYNC(fp)       (_commit(_fileno(fp)) == 0)
#else
#include <unistd.h>
#define VCA_FSEEK(fp, off, whence) (fseeko((fp), (off_t)(off), (whence)) == 0)
#define VCA_FTELL(fp)       ftello(fp)
#define VCA_FSYNC(fp)       (fsync(fileno(fp)) == 0)
#endif

typedef struct vca_blk_file {
    FILE *fp;
} vca_blk_file;

static int
file_read(void *ctx, uint64_t offset, void *buf, uint32_t len)
{
    vca_blk_file *f = (vca_blk_file *)ctx;

    if (!VCA_FSEEK(f->fp, offset, SEEK_SET)) {
        return -1;
    }
    return fread(buf, 1, len, f->fp) == len ? 0 : -1;
}

static int
file_write(void *ctx, uint64_t offset, const void *buf, uint32_t len)
{
    vca_blk_file *f = (vca_blk_file *)ctx;

    if (!VCA_FSEEK(f->fp, offset, SEEK_SET)) {
        return -1;
    }
    return fwrite(buf, 1, len, f->fp) == len ? 0 : -1;
}

static int
file_sync(void *ctx)
{
    vca_blk_file *f = (vca_blk_file *)ctx;

    if (fflush(f->fp) != 0) {
        return -1;
    }
    return VCA_FSYNC(f->fp) ? 0 : -1;
}

static const vca_blk_media_ops file_ops = {
    file_read,
    file_write,
    file_sync
};

int
vca_blk_media_file_open(vca_blk_media *media, const char *path, int read_only)
{
    vca_blk_file *f;
    FILE *fp;
    int64_t size;

    if (media == NULL || path == NULL) {
        return -1;
    }

    fp = fopen(path, read_only ? "rb" : "r+b");
    if (fp == NULL) {
        return -1;
    }

    if (!VCA_FSEEK(fp, 0, SEEK_END) ||
        (size = (int64_t)VCA_FTELL(fp)) < 0) {
        fclose(fp);
        return -1;
    }

    f = (vca_blk_file *)malloc(sizeof(*f));
    if (f == NULL) {
        fclose(fp);
        return -1;
    }
    f->fp = fp;

    media->ops = &file_ops;
    media->ctx = f;
    media->size_bytes = (uint64_t)size;
    media->read_only = read_only ? 1 : 0;
    return 0;
}

void
vca_blk_media_file_close(vca_blk_media *media)
{
    if (media == NULL || media->ctx == NULL) {
        return;
    }

    fclose(((vca_blk_file *)media->ctx)->fp);
    free(media->ctx);
    media->ctx = NULL;
    media->ops = NULL;
    media->size_bytes = 0;
    media->read_only = 0;
}
