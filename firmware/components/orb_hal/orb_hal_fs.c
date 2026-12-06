#include "orb_platform_fs.h"
#include "sys/orb_ota_ext.h"

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "orb_hal_fs";
static const char *MEDIA_PARTITION_LABEL = "media";
static const char *MEDIA_BACKUP_PATH     = "/media/current.bak";

struct orb_fs_file {
    FILE *fp;
    bool  writable;
};

static bool        s_mounted = false;
static wl_handle_t s_wl_handle = WL_INVALID_HANDLE;

static bool file_exists_raw(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0);
}

bool orb_platform_fs_init_with_policy(bool allow_format)
{
    if (s_mounted) {
        return true;
    }

    /* Always try non-destructive mount first so an OTA rollback backup under
     * /media/.ota_assets_bak.bin can NEVER be wiped by automatic formatting. */
    esp_vfs_fat_mount_config_t mount_cfg = {
        .max_files = 6,
        .format_if_mount_failed = false,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };

    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(
        ORB_MEDIA_MOUNT_POINT,
        MEDIA_PARTITION_LABEL,
        &mount_cfg,
        &s_wl_handle
    );
    if (err != ESP_OK && allow_format) {
        ESP_LOGW(TAG, "Non-destructive mount of '%s' failed (%s); formatting as permitted by caller",
                 MEDIA_PARTITION_LABEL, esp_err_to_name(err));
        mount_cfg.format_if_mount_failed = true;
        err = esp_vfs_fat_spiflash_mount_rw_wl(
            ORB_MEDIA_MOUNT_POINT,
            MEDIA_PARTITION_LABEL,
            &mount_cfg,
            &s_wl_handle
        );
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount FAT '%s' at '%s' (allow_format=%d): %s",
                 MEDIA_PARTITION_LABEL, ORB_MEDIA_MOUNT_POINT, (int)allow_format,
                 esp_err_to_name(err));
        return false;
    }

    s_mounted = true;
    ESP_LOGI(TAG, "Mounted '%s' FAT/WL partition at %s", MEDIA_PARTITION_LABEL, ORB_MEDIA_MOUNT_POINT);

    /* Power-loss recovery: if a swap was interrupted after moving current -> backup */
    if (!file_exists_raw(ORB_MEDIA_CURRENT_PATH) && file_exists_raw(MEDIA_BACKUP_PATH)) {
        ESP_LOGW(TAG, "Recovering %s from %s", ORB_MEDIA_CURRENT_PATH, MEDIA_BACKUP_PATH);
        if (rename(MEDIA_BACKUP_PATH, ORB_MEDIA_CURRENT_PATH) != 0) {
            ESP_LOGE(TAG, "Backup recovery rename failed: errno=%d", errno);
        }
    } else if (file_exists_raw(ORB_MEDIA_CURRENT_PATH) && file_exists_raw(MEDIA_BACKUP_PATH)) {
        unlink(MEDIA_BACKUP_PATH);
    }

    /* Clean any half-written incoming file left over from an interrupted write */
    if (file_exists_raw(ORB_MEDIA_INCOMING_PATH)) {
        unlink(ORB_MEDIA_INCOMING_PATH);
    }

    return true;
}

bool orb_platform_fs_init(void)
{
    /* Default is strictly non-destructive; upper boot recovery explicitly decides
     * when formatting a blank partition is safe (no active OTA txn & NVS readable). */
    return orb_platform_fs_init_with_policy(false);
}

static bool ensure_mounted(void)
{
    return s_mounted || orb_platform_fs_init();
}

bool orb_platform_fs_is_ready(void)
{
    return ensure_mounted();
}

orb_fs_file_t *orb_platform_fs_open(const char *path, const char *mode)
{
    if (!path || !mode || !ensure_mounted()) {
        return NULL;
    }

    FILE *fp = fopen(path, mode);
    if (!fp) {
        return NULL;
    }

    orb_fs_file_t *f = (orb_fs_file_t *)malloc(sizeof(orb_fs_file_t));
    if (!f) {
        fclose(fp);
        return NULL;
    }
    f->fp = fp;
    f->writable = (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL);
    return f;
}

size_t orb_platform_fs_read(orb_fs_file_t *f, void *buf, size_t len)
{
    if (!f || !f->fp || !buf || len == 0) return 0;
    return fread(buf, 1, len, f->fp);
}

size_t orb_platform_fs_write(orb_fs_file_t *f, const void *buf, size_t len)
{
    if (!f || !f->fp || !buf || len == 0) return 0;
    return fwrite(buf, 1, len, f->fp);
}

bool orb_platform_fs_seek(orb_fs_file_t *f, int64_t offset, orb_fs_seek_t whence)
{
    if (!f || !f->fp) return false;
    int w = SEEK_SET;
    if (whence == ORB_FS_SEEK_CUR) w = SEEK_CUR;
    else if (whence == ORB_FS_SEEK_END) w = SEEK_END;
    return (fseek(f->fp, (long)offset, w) == 0);
}

int64_t orb_platform_fs_tell(orb_fs_file_t *f)
{
    if (!f || !f->fp) return -1;
    long pos = ftell(f->fp);
    return (pos < 0) ? -1 : (int64_t)pos;
}

bool orb_platform_fs_flush(orb_fs_file_t *f)
{
    if (!f || !f->fp) return false;
    if (fflush(f->fp) != 0) return false;
    if (f->writable) {
        int fd = fileno(f->fp);
        if (fd >= 0) {
            fsync(fd);
        }
    }
    return true;
}

bool orb_platform_fs_close(orb_fs_file_t *f)
{
    if (!f) return true;
    bool ok = true;
    if (f->fp) {
        if (f->writable) {
            if (fflush(f->fp) != 0) ok = false;
            int fd = fileno(f->fp);
            if (fd >= 0 && fsync(fd) != 0) ok = false;
        }
        if (fclose(f->fp) != 0) ok = false;
        f->fp = NULL;
    }
    free(f);
    return ok;
}

bool orb_platform_fs_exists(const char *path)
{
    if (!path || !ensure_mounted()) return false;
    return file_exists_raw(path);
}

bool orb_platform_fs_size(const char *path, size_t *out_size)
{
    if (!path || !out_size || !ensure_mounted()) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    *out_size = (size_t)st.st_size;
    return true;
}

bool orb_platform_fs_remove(const char *path)
{
    if (!path || !ensure_mounted()) return false;
    if (unlink(path) == 0) return true;
    return (errno == ENOENT);
}

bool orb_platform_fs_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path || !ensure_mounted()) return false;
    if (strcmp(old_path, new_path) == 0) return true;

    /* FATFS rename fails with EEXIST if target already exists.
     * Use current.bak swap ONLY for ORB_MEDIA_CURRENT_PATH so OTA stage/backup
     * files can never collide with Frame boot recovery. */
    bool target_existed = file_exists_raw(new_path);
    const bool is_media_current = (strcmp(new_path, ORB_MEDIA_CURRENT_PATH) == 0);
    if (target_existed) {
        if (is_media_current) {
            unlink(MEDIA_BACKUP_PATH);
            if (rename(new_path, MEDIA_BACKUP_PATH) != 0) {
                ESP_LOGE(TAG, "Failed moving %s -> %s (errno=%d)", new_path, MEDIA_BACKUP_PATH, errno);
                return false;
            }
        } else {
            if (unlink(new_path) != 0 && errno != ENOENT) {
                ESP_LOGE(TAG, "Failed removing existing %s before rename (errno=%d)", new_path, errno);
                return false;
            }
        }
    }

    if (rename(old_path, new_path) != 0) {
        ESP_LOGE(TAG, "Failed moving %s -> %s (errno=%d)", old_path, new_path, errno);
        if (target_existed && is_media_current) {
            /* Roll back */
            rename(MEDIA_BACKUP_PATH, new_path);
        }
        return false;
    }

    if (target_existed && is_media_current) {
        unlink(MEDIA_BACKUP_PATH);
    }
    return true;
}

bool orb_platform_fs_atomic_replace(const char *incoming_path,
                                    const char *target_path,
                                    orb_fs_validate_fn validator,
                                    void *ctx)
{
    if (!incoming_path || !target_path || !ensure_mounted()) return false;

    if (validator && !validator(incoming_path, ctx)) {
        ESP_LOGW(TAG, "Validation failed for %s; discarding", incoming_path);
        orb_platform_fs_remove(incoming_path);
        return false;
    }

    return orb_platform_fs_rename(incoming_path, target_path);
}

bool orb_platform_fs_write_atomic(const char *incoming_path,
                                  const char *target_path,
                                  const void *data,
                                  size_t len,
                                  orb_fs_validate_fn validator,
                                  void *ctx)
{
    if (!incoming_path || !target_path || (!data && len > 0)) return false;

    orb_fs_file_t *f = orb_platform_fs_open(incoming_path, "wb");
    if (!f) return false;

    size_t written = (len > 0) ? orb_platform_fs_write(f, data, len) : 0;
    bool closed = orb_platform_fs_close(f);
    if (written != len || !closed) {
        orb_platform_fs_remove(incoming_path);
        return false;
    }

    return orb_platform_fs_atomic_replace(incoming_path, target_path, validator, ctx);
}
