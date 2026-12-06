#include "orb_platform_fs.h"
#include "sys/orb_ota_ext.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct orb_fs_file {
    FILE *fp;
    bool  writable;
    char  vpath[256];
};

static bool              s_ready             = false;
static bool              s_available         = true;
static bool              s_last_allow_format = false;
static bool              s_write_fail        = false;
static sim_fs_fault_op_t s_op_fault          = SIM_FS_FAULT_NONE;
static char              s_op_fault_substr[128] = "";
static int               s_op_fault_skip     = 0;
static int               s_op_fault_remain   = 0;
static uint64_t          s_quota_bytes       = 0; /* 0 = default 6.5 MiB simulated media partition */
static char              s_root[512]         = "";

#define SIM_FS_DEFAULT_QUOTA (6500ULL * 1024ULL)

static void mkdir_p(const char *dir)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static bool dir_exists(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

static void resolve_default_root(void)
{
    if (s_root[0] != '\0') {
        return;
    }
    /* Map `/media` to `<repo>/sim/data/media` whether launched from repo root or sim/build */
    if (dir_exists("sim")) {
        snprintf(s_root, sizeof(s_root), "sim/data/media");
    } else if (dir_exists("../sim")) {
        snprintf(s_root, sizeof(s_root), "../sim/data/media");
    } else if (dir_exists("../../sim")) {
        snprintf(s_root, sizeof(s_root), "../../sim/data/media");
    } else {
        snprintf(s_root, sizeof(s_root), "sim/data/media");
    }
}

void orb_platform_fs_sim_set_root(const char *host_dir)
{
    if (host_dir && host_dir[0] != '\0') {
        snprintf(s_root, sizeof(s_root), "%s", host_dir);
        s_ready = false;
    } else {
        s_root[0] = '\0';
        s_ready = false;
    }
}

void sim_fs_set_available(bool available)
{
    s_available = available;
    if (!available) {
        s_ready = false;
    }
}

void sim_fs_set_quota(uint64_t total_bytes)
{
    s_quota_bytes = total_bytes;
}

bool sim_fs_get_last_allow_format(void)
{
    return s_last_allow_format;
}

void sim_fs_set_write_fail(bool fail)
{
    s_write_fail = fail;
}

void sim_fs_set_op_fault(sim_fs_fault_op_t op, const char *vpath_substr,
                         int skip_hits, int fail_count)
{
    s_op_fault = op;
    if (vpath_substr && vpath_substr[0] != '\0') {
        snprintf(s_op_fault_substr, sizeof(s_op_fault_substr), "%s", vpath_substr);
    } else {
        s_op_fault_substr[0] = '\0';
    }
    s_op_fault_skip   = skip_hits > 0 ? skip_hits : 0;
    s_op_fault_remain = fail_count;
}

static bool consume_op_fault(sim_fs_fault_op_t op, const char *vpath)
{
    if (s_op_fault != op || s_op_fault_remain == 0) return false;
    if (s_op_fault_substr[0] != '\0') {
        if (!vpath || strstr(vpath, s_op_fault_substr) == NULL) return false;
    }
    if (s_op_fault_skip > 0) {
        s_op_fault_skip--;
        return false;
    }
    if (s_op_fault_remain > 0) {
        s_op_fault_remain--;
    }
    return true;
}

static uint64_t sum_dir_bytes(const char *dir_path, int depth)
{
    if (!dir_path || depth > 3) return 0;
    DIR *dp = opendir(dir_path);
    if (!dp) return 0;
    uint64_t total = 0;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[768];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            total += sum_dir_bytes(full, depth + 1);
        } else if (S_ISREG(st.st_mode) && st.st_size > 0) {
            total += (uint64_t)st.st_size;
        }
    }
    closedir(dp);
    return total;
}

bool sim_fs_get_space(uint64_t *out_total, uint64_t *out_free)
{
    if (!orb_platform_fs_init()) {
        if (out_total) *out_total = 0;
        if (out_free) *out_free = 0;
        return false;
    }
    uint64_t total = (s_quota_bytes > 0) ? s_quota_bytes : SIM_FS_DEFAULT_QUOTA;
    uint64_t used = sum_dir_bytes(s_root, 0);
    uint64_t free_b = (used >= total) ? 0 : (total - used);
    if (out_total) *out_total = total;
    if (out_free) *out_free = free_b;
    return true;
}

static bool map_path(const char *vpath, char *out, size_t out_cap)
{
    if (!vpath || !out || out_cap == 0) return false;
    resolve_default_root();

    const size_t mp_len = strlen(ORB_MEDIA_MOUNT_POINT);
    if (strncmp(vpath, ORB_MEDIA_MOUNT_POINT, mp_len) == 0 &&
        (vpath[mp_len] == '/' || vpath[mp_len] == '\0')) {
        const char *rel = vpath + mp_len;
        if (*rel == '/') rel++;
        if (*rel == '\0') {
            snprintf(out, out_cap, "%s", s_root);
        } else {
            snprintf(out, out_cap, "%s/%s", s_root, rel);
        }
        return true;
    }

    /* Allow direct relative/host paths inside unit tests if explicitly passed */
    snprintf(out, out_cap, "%s", vpath);
    return true;
}

bool orb_platform_fs_sim_resolve_path(const char *vpath, char *out, size_t out_cap)
{
    if (!vpath || !out || out_cap == 0) return false;
    (void)orb_platform_fs_init();
    return map_path(vpath, out, out_cap);
}

bool orb_platform_fs_init_with_policy(bool allow_format)
{
    s_last_allow_format = allow_format;
    if (!s_available) {
        s_ready = false;
        return false;
    }
    if (s_ready) return true;
    resolve_default_root();
    mkdir_p(s_root);
    s_ready = dir_exists(s_root);
    return s_ready;
}

bool orb_platform_fs_init(void)
{
    return orb_platform_fs_init_with_policy(false);
}

static bool ensure_ready(void)
{
    if (!s_available) return false;
    return s_ready || orb_platform_fs_init();
}

bool orb_platform_fs_is_ready(void)
{
    return ensure_ready();
}

orb_fs_file_t *orb_platform_fs_open(const char *path, const char *mode)
{
    if (!path || !mode || !ensure_ready()) return NULL;

    char host[768];
    if (!map_path(path, host, sizeof(host))) return NULL;

    /* Ensure parent directory exists for write modes */
    bool writable = (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL);
    if (writable && consume_op_fault(SIM_FS_FAULT_OPEN, path)) {
        errno = EIO;
        return NULL;
    }
    if (writable) {
        char *slash = strrchr(host, '/');
        if (slash && slash != host) {
            *slash = '\0';
            mkdir_p(host);
            *slash = '/';
        }
    }

    FILE *fp = fopen(host, mode);
    if (!fp) return NULL;

    orb_fs_file_t *f = (orb_fs_file_t *)malloc(sizeof(orb_fs_file_t));
    if (!f) {
        fclose(fp);
        return NULL;
    }
    f->fp = fp;
    f->writable = writable;
    snprintf(f->vpath, sizeof(f->vpath), "%s", path);
    return f;
}

size_t orb_platform_fs_read(orb_fs_file_t *f, void *buf, size_t len)
{
    if (!f || !f->fp || !buf || len == 0) return 0;
    return fread(buf, 1, len, f->fp);
}

size_t orb_platform_fs_write(orb_fs_file_t *f, const void *buf, size_t len)
{
    if (!f || !f->fp || !buf || len == 0 || !s_available) return 0;
    if (s_write_fail) {
        errno = EIO;
        return 0;
    }
    if (consume_op_fault(SIM_FS_FAULT_SHORT_WRITE, f->vpath)) {
        size_t partial = (len > 1u) ? (len / 2u) : 0u;
        size_t wrote = 0;
        if (partial > 0) {
            wrote = fwrite(buf, 1, partial, f->fp);
            fflush(f->fp);
        }
        errno = EIO;
        return wrote < len ? wrote : 0u;
    }
    if (s_quota_bytes > 0) {
        fflush(f->fp);
        uint64_t used = sum_dir_bytes(s_root, 0);
        if (used + (uint64_t)len > s_quota_bytes) {
            errno = ENOSPC;
            return 0;
        }
        size_t w = fwrite(buf, 1, len, f->fp);
        fflush(f->fp);
        return w;
    }
    return fwrite(buf, 1, len, f->fp);
}

bool orb_platform_fs_seek(orb_fs_file_t *f, int64_t offset, orb_fs_seek_t whence)
{
    if (!f || !f->fp) return false;
    int w = SEEK_SET;
    if (whence == ORB_FS_SEEK_CUR) w = SEEK_CUR;
    else if (whence == ORB_FS_SEEK_END) w = SEEK_END;
    return (fseeko(f->fp, (off_t)offset, w) == 0);
}

int64_t orb_platform_fs_tell(orb_fs_file_t *f)
{
    if (!f || !f->fp) return -1;
    off_t pos = ftello(f->fp);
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
    bool inj_fail = (f->writable && consume_op_fault(SIM_FS_FAULT_CLOSE_FSYNC, f->vpath));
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
    if (inj_fail) {
        errno = EIO;
        ok = false;
    }
    return ok;
}

bool orb_platform_fs_exists(const char *path)
{
    if (!path || !ensure_ready()) return false;
    char host[768];
    if (!map_path(path, host, sizeof(host))) return false;
    struct stat st;
    return (stat(host, &st) == 0);
}

bool orb_platform_fs_size(const char *path, size_t *out_size)
{
    if (!path || !out_size || !ensure_ready()) return false;
    char host[768];
    if (!map_path(path, host, sizeof(host))) return false;
    struct stat st;
    if (stat(host, &st) != 0) return false;
    *out_size = (size_t)st.st_size;
    return true;
}

bool orb_platform_fs_remove(const char *path)
{
    if (!path || !ensure_ready()) return false;
    char host[768];
    if (!map_path(path, host, sizeof(host))) return false;
    if (unlink(host) == 0) return true;
    return (errno == ENOENT);
}

bool orb_platform_fs_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path || !ensure_ready()) return false;
    if (consume_op_fault(SIM_FS_FAULT_RENAME, old_path) ||
        consume_op_fault(SIM_FS_FAULT_RENAME, new_path)) {
        errno = EIO;
        return false;
    }
    char src[768], dst[768];
    if (!map_path(old_path, src, sizeof(src))) return false;
    if (!map_path(new_path, dst, sizeof(dst))) return false;
    return (rename(src, dst) == 0);
}

bool orb_platform_fs_atomic_replace(const char *incoming_path,
                                    const char *target_path,
                                    orb_fs_validate_fn validator,
                                    void *ctx)
{
    if (!incoming_path || !target_path || !ensure_ready()) return false;

    if (validator && !validator(incoming_path, ctx)) {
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
