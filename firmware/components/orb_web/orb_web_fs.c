#include "orb_web_fs.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * TODO(task-c): Switch all file I/O and partition space queries below to
 * `ui/orb_platform_fs.h` once Task C is merged into the integration branch.
 */

static const char *TAG = "orb_web_fs";

#define ORBM_MAGIC_0 'O'
#define ORBM_MAGIC_1 'R'
#define ORBM_MAGIC_2 'B'
#define ORBM_MAGIC_3 'M'
#define ORBM_MAX_META_LEN   16384u
#define ORBM_MAX_FRAMES     1800u
#define ORBM_MAX_FRAME_SIZE (256u * 1024u)
#define ORBM_FALLBACK_QUOTA (6500u * 1024u)

static inline uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

bool orb_web_fs_stat_media(const char *media_dir, uint64_t *out_total, uint64_t *out_free)
{
    uint64_t total = 0, free_b = 0;
    if (media_dir && esp_vfs_fat_info(media_dir, &total, &free_b) == ESP_OK && total > 0) {
        if (out_total) *out_total = total;
        if (out_free) *out_free = free_b;
        return true;
    }

    /* Fallback if /media VFS is not yet mounted during early bring-up */
    if (out_total) *out_total = ORBM_FALLBACK_QUOTA;
    if (out_free) *out_free = ORBM_FALLBACK_QUOTA;
    return false;
}

bool orb_web_fs_file_info(const char *path, size_t *out_size)
{
    if (!path) return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    if (out_size) *out_size = (size_t)st.st_size;
    return true;
}

void orb_web_fs_free_summary(orb_web_orbm_summary_t *s)
{
    if (!s) return;
    free(s->meta_json);
    memset(s, 0, sizeof(*s));
}

bool orb_web_fs_read_orbm_summary(const char *path, orb_web_orbm_summary_t *out)
{
    if (!path || !out) return false;
    memset(out, 0, sizeof(*out));

    size_t fsize = 0;
    if (!orb_web_fs_file_info(path, &fsize) || fsize < 24) {
        return false;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    uint8_t hdr[20];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return false;
    }
    if (hdr[0] != ORBM_MAGIC_0 || hdr[1] != ORBM_MAGIC_1 ||
        hdr[2] != ORBM_MAGIC_2 || hdr[3] != ORBM_MAGIC_3) {
        fclose(fp);
        return false;
    }

    out->version   = read_u16_le(hdr + 4);
    out->frames    = read_u16_le(hdr + 6);
    out->width     = read_u16_le(hdr + 8);
    out->height    = read_u16_le(hdr + 10);
    out->fps_x100  = read_u16_le(hdr + 12);
    uint32_t mlen  = read_u32_le(hdr + 16);
    out->file_size = fsize;

    if (mlen > 0 && mlen <= ORBM_MAX_META_LEN && 20u + mlen <= fsize) {
        char *buf = (char *)malloc(mlen + 1);
        if (buf) {
            if (fread(buf, 1, mlen, fp) == mlen) {
                buf[mlen] = '\0';
                out->meta_json = buf;
            } else {
                free(buf);
            }
        }
    }

    fclose(fp);
    out->valid = true;
    return true;
}

bool orb_web_fs_validate_orbm(const char *path, size_t total_size,
                              uint32_t computed_crc_prefix, uint32_t expected_crc,
                              orb_web_orbm_summary_t *out_summary,
                              char *err_buf, size_t err_buf_sz)
{
    if (total_size < 28) {
        snprintf(err_buf, err_buf_sz, "ORBM file too small");
        return false;
    }
    if (computed_crc_prefix != expected_crc) {
        snprintf(err_buf, err_buf_sz, "CRC32 mismatch");
        return false;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(err_buf, err_buf_sz, "failed to reopen incoming.orbm");
        return false;
    }

    uint8_t hdr[20];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "header read failed");
        return false;
    }
    if (hdr[0] != ORBM_MAGIC_0 || hdr[1] != ORBM_MAGIC_1 ||
        hdr[2] != ORBM_MAGIC_2 || hdr[3] != ORBM_MAGIC_3) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "bad ORBM magic");
        return false;
    }

    uint16_t version  = read_u16_le(hdr + 4);
    uint16_t frames   = read_u16_le(hdr + 6);
    uint16_t width    = read_u16_le(hdr + 8);
    uint16_t height   = read_u16_le(hdr + 10);
    uint16_t fps_x100 = read_u16_le(hdr + 12);
    uint32_t meta_len = read_u32_le(hdr + 16);

    if (version != 1) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "unsupported ORBM version");
        return false;
    }
    if (frames < 1 || frames > ORBM_MAX_FRAMES) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "invalid frame count");
        return false;
    }
    if (width != 512 || height != 512) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "invalid dimensions (expected 512x512)");
        return false;
    }

    uint64_t table_end = 20ULL + (uint64_t)meta_len + 8ULL * (uint64_t)frames;
    if (meta_len > ORBM_MAX_META_LEN || table_end + 4ULL > (uint64_t)total_size) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "metadata or frame table out of bounds");
        return false;
    }

    if (fseek(fp, (long)(20u + meta_len), SEEK_SET) != 0) {
        fclose(fp);
        snprintf(err_buf, err_buf_sz, "seek to frame table failed");
        return false;
    }

    uint8_t entry[8];
    uint32_t payload_end = (uint32_t)(total_size - 4);
    for (uint16_t i = 0; i < frames; i++) {
        if (fread(entry, 1, sizeof(entry), fp) != sizeof(entry)) {
            fclose(fp);
            snprintf(err_buf, err_buf_sz, "frame table read failed");
            return false;
        }
        uint32_t off = read_u32_le(entry);
        uint32_t sz  = read_u32_le(entry + 4);
        if (sz == 0 || sz > ORBM_MAX_FRAME_SIZE || off < table_end ||
            (uint64_t)off + (uint64_t)sz > (uint64_t)payload_end) {
            fclose(fp);
            snprintf(err_buf, err_buf_sz, "invalid frame entry");
            return false;
        }
    }

    fclose(fp);
    if (out_summary) {
        memset(out_summary, 0, sizeof(*out_summary));
        out_summary->valid     = true;
        out_summary->version   = version;
        out_summary->frames    = frames;
        out_summary->width     = width;
        out_summary->height    = height;
        out_summary->fps_x100  = fps_x100;
        out_summary->file_size = total_size;
    }
    return true;
}

bool orb_web_fs_atomic_replace(const char *src_path, const char *dst_path)
{
    if (!src_path || !dst_path) return false;
    if (rename(src_path, dst_path) == 0) {
        return true;
    }
    /* FatFs f_rename returns EEXIST if destination already exists; remove only after src is verified. */
    if (errno == EEXIST || errno == EACCES) {
        if (remove(dst_path) == 0 && rename(src_path, dst_path) == 0) {
            return true;
        }
    }
    ESP_LOGE(TAG, "rename(%s -> %s) failed: errno=%d", src_path, dst_path, errno);
    return false;
}
