#include "orb_meeting_live.h"
#include "apps/orb_live_async.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "svc_asr_rt.h"
#include "svc_llm.h"
#include "sys/orb_notes_policy.h"

#include <ctype.h>
#include <dirent.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <sys/stat.h>
static const char *TAG = "orb_meeting_live";
#define MTG_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define MTG_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#include <pthread.h>
#include <time.h>
#define MTG_LOGI(fmt, ...) do { printf("[meeting-live] " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)
#define MTG_LOGW(fmt, ...) do { fprintf(stderr, "[meeting-live] WARN: " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

/* 256 KiB (~8.19 s @ 16 kHz mono s16le) in PSRAM: absorbs startup TLS/WS handshake
 * (~0.6-2.5 s) and transient Wi-Fi jitter without dropping speech; freed on stop/abort. */
#define MTG_UPLINK_RING_BYTES        (256U * 1024U)
#define MTG_FEED_CHUNK_BYTES         1600U /* 50 ms chunks matching svc_asr_rt */
#define MTG_MAX_TRACKED_SEGS         64U
#define MTG_MAX_DROP_GAPS            8U
#define MTG_STOP_MAX_WIRE_RETRIES    3U
#define MTG_STOP_HANDSHAKE_WAIT_MS   3000U
#define MTG_STOP_FLUSH_DEADLINE_MS   8000U
#define MTG_STOP_CONFIRM_DEADLINE_MS 6000U
#define MTG_RECONNECT_MAX_MS         30000U
#define MTG_TRANSCRIPT_MAX_B         (96U * 1024U)
#define MTG_WORKER_STACK_BYTES       8192U
#define MTG_WORKER_PRIO              4
#define MTG_WORKER_CORE              0

typedef struct {
    uint32_t start_rel_ms;
    uint32_t dropped_bytes;
} mtg_drop_gap_t;

typedef struct {
    bool   used;
    char   mapped_id[48];
    char   last_speaker[32];
    char   last_text[320];
    double start_s;
    double end_s;
    bool   finalized;
} mtg_seg_track_t;

typedef struct {
    bool worker_started;
    bool shutdown_req;
#ifdef ESP_PLATFORM
    TaskHandle_t      worker_task;
    SemaphoreHandle_t cmd_mu;
    SemaphoreHandle_t uplink_mu;
    SemaphoreHandle_t data_mu;
    SemaphoreHandle_t wake_sem;
#else
    pthread_t       worker_thread;
    pthread_mutex_t cmd_mu;
    pthread_mutex_t uplink_mu;
    pthread_mutex_t data_mu;
    pthread_cond_t  wake_cv;
    bool            sync_inited;
#endif

    /* Base URL configured by firmware/sim web integration */
    char base_url[128];

    /* Commands from LVGL thread (protected by cmd_mu) */
    uint32_t session_gen;
    uint32_t cmd_persist_epoch;
    bool     start_req;
    bool     stop_req;
    bool     stop_has_key;
    bool     abort_req;
    char     api_key[256];
    char     meeting_time_str[40];
    char     note_id[64];

    /* Factory-reset write barrier & independent persistence invalidation epoch */
    atomic_bool persist_barrier;
    atomic_uint persist_epoch;

    /* Active session state (worker thread + ASR callbacks) */
    atomic_uint   active_gen;
    atomic_bool   recording;
    atomic_bool   aborting;
    bool          mic_started;
    svc_asr_rt_t *asr;
    atomic_uint   asr_epoch;
    atomic_bool   asr_dropped;
    bool          reconnecting;
    bool          rt_ps_held;
    uint64_t      reconn_start_ms;
    uint64_t      reconn_next_ms;
    uint32_t      reconn_backoff_ms;
    uint64_t      session_t0_ms;
    uint64_t      last_mic_push_ms;

    /* Uplink ring buffer in PSRAM (protected by uplink_mu) */
    uint8_t *uplink_ring;
    size_t   uplink_head;
    size_t   uplink_tail;
    size_t   uplink_count;
    uint64_t uplink_head_seq;
    uint64_t uplink_pending_drop_b;

    /* Transcript accumulation & drop-gap records (protected by data_mu) */
    mtg_seg_track_t *segs;
    size_t           seg_track_count;
    char            *transcript;
    size_t           transcript_len;
    size_t           transcript_cap;
    char             speakers_csv[128];
    uint32_t         dropped_audio_bytes;
    uint32_t         dropped_audio_frames;
    uint32_t         drop_gap_count;
    uint64_t         last_drop_record_ms;
    mtg_drop_gap_t   drop_gaps[MTG_MAX_DROP_GAPS];
    size_t           drop_gap_stored;
    uint32_t         last_ui_drop_tenths;

    volatile bool mic_push_pending;

    orb_meeting_live_stats_t stats;
} mtg_live_ctx_t;

static mtg_live_ctx_t s_mtg;

/* ---- Lock Helpers ---- */

static void lock_cmd(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.cmd_mu) xSemaphoreTake(s_mtg.cmd_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_mtg.cmd_mu);
#endif
}

static void unlock_cmd(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.cmd_mu) xSemaphoreGive(s_mtg.cmd_mu);
#else
    pthread_mutex_unlock(&s_mtg.cmd_mu);
#endif
}

static void lock_uplink(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.uplink_mu) xSemaphoreTake(s_mtg.uplink_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_mtg.uplink_mu);
#endif
}

static void unlock_uplink(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.uplink_mu) xSemaphoreGive(s_mtg.uplink_mu);
#else
    pthread_mutex_unlock(&s_mtg.uplink_mu);
#endif
}

static void lock_data(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.data_mu) xSemaphoreTake(s_mtg.data_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_mtg.data_mu);
#endif
}

static void unlock_data(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.data_mu) xSemaphoreGive(s_mtg.data_mu);
#else
    pthread_mutex_unlock(&s_mtg.data_mu);
#endif
}

static void wake_worker(void)
{
#ifdef ESP_PLATFORM
    if (s_mtg.wake_sem) xSemaphoreGive(s_mtg.wake_sem);
#else
    pthread_cond_signal(&s_mtg.wake_cv);
#endif
}

static void wait_worker_ms(uint32_t ms)
{
#ifdef ESP_PLATFORM
    if (s_mtg.wake_sem) {
        xSemaphoreTake(s_mtg.wake_sem, pdMS_TO_TICKS(ms));
    } else {
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000U);
    ts.tv_nsec += (long)((ms % 1000U) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s_mtg.cmd_mu);
    if (!s_mtg.start_req && !s_mtg.stop_req && !s_mtg.abort_req && !s_mtg.shutdown_req) {
        pthread_cond_timedwait(&s_mtg.wake_cv, &s_mtg.cmd_mu, &ts);
    }
    pthread_mutex_unlock(&s_mtg.cmd_mu);
#endif
}

static uint32_t rel_ms(void)
{
    uint64_t now = orb_net_now_ms();
    return (s_mtg.session_t0_ms && now >= s_mtg.session_t0_ms)
           ? (uint32_t)(now - s_mtg.session_t0_ms) : 0U;
}

/* ---- LVGL Async Dispatch ---- */

typedef enum {
    MTG_UI_STATE = 0,
    MTG_UI_SEGMENT,
    MTG_UI_SPEAKER_UPD,
    MTG_UI_ERROR,
    MTG_UI_MIC_LEVEL,
    MTG_UI_AUDIO_DROP,
    MTG_UI_SAVE_AND_SUMMARY,
} mtg_ui_type_t;

typedef struct {
    mtg_ui_type_t       type;
    uint32_t            gen;
    uint32_t            persist_epoch;
    orb_meeting_state_t state;
    bool                flag;
    uint32_t            u0;
    uint32_t            u1;
    float               f0;
    float               f1;
    char                seg_id[48];
    char                speaker[32];
    char                text[320];
    /* Summary payload */
    char                note_id[64];
    char                title[128];
    char                bullets[ORB_MEETING_MAX_BULLETS][160];
    size_t              bullet_count;
    char                url[192];
    char               *md_data; /**< Owned by message; freed after writing file */
    size_t              md_len;
} mtg_ui_msg_t;

/* ---- Meeting Notes Retention & Space Reclaim (/media/notes/) ---- */

typedef struct {
    char   name[96];
    size_t size;
    time_t mtime;
} note_entry_t;

static bool has_md_suffix(const char *name)
{
    if (!name) return false;
    size_t len = strlen(name);
    return len > 3 && strcmp(name + len - 3, ".md") == 0;
}

static int cmp_note_oldest_first(const void *a, const void *b)
{
    const note_entry_t *na = (const note_entry_t *)a;
    const note_entry_t *nb = (const note_entry_t *)b;
    if (na->mtime < nb->mtime) return -1;
    if (na->mtime > nb->mtime) return 1;
    return strcmp(na->name, nb->name);
}

static bool resolve_notes_dir_host(char *out, size_t out_cap)
{
#ifdef ESP_PLATFORM
    snprintf(out, out_cap, "%s", ORB_NOTES_DIR_PATH);
    return true;
#else
    return orb_platform_fs_sim_resolve_path(ORB_NOTES_DIR_PATH, out, out_cap);
#endif
}

static void mtg_secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

typedef struct {
    char dir_path[512];
    char full[640];
} notes_scan_scratch_t;

static __attribute__((noinline)) size_t scan_notes_sorted(note_entry_t **out_list, size_t *out_total_bytes)
{
    *out_list = NULL;
    *out_total_bytes = 0;

    if (!orb_platform_fs_init()) return 0;

    notes_scan_scratch_t *sc = (notes_scan_scratch_t *)orb_net_malloc(sizeof(*sc));
    if (!sc) return 0;

    if (!resolve_notes_dir_host(sc->dir_path, sizeof(sc->dir_path))) {
        orb_net_free(sc);
        return 0;
    }

    DIR *dir = opendir(sc->dir_path);
    if (!dir) {
        orb_net_free(sc);
        return 0;
    }

    size_t cap = 32;
    size_t count = 0;
    size_t total = 0;
    note_entry_t *list = (note_entry_t *)calloc(cap, sizeof(note_entry_t));
    if (!list) {
        closedir(dir);
        orb_net_free(sc);
        return 0;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' || !has_md_suffix(ent->d_name)) continue;

        snprintf(sc->full, sizeof(sc->full), "%s/%s", sc->dir_path, ent->d_name);
        struct stat st;
        if (stat(sc->full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        if (count >= cap) {
            size_t ncap = cap * 2;
            if (ncap > 256) break; /* defensive cap */
            note_entry_t *nl = (note_entry_t *)realloc(list, ncap * sizeof(note_entry_t));
            if (!nl) break;
            list = nl;
            cap = ncap;
        }
        snprintf(list[count].name, sizeof(list[count].name), "%s", ent->d_name);
        list[count].size  = (size_t)(st.st_size > 0 ? st.st_size : 0);
        list[count].mtime = st.st_mtime;
        total += list[count].size;
        count++;
    }
    closedir(dir);
    orb_net_free(sc);

    if (count > 1) {
        qsort(list, count, sizeof(note_entry_t), cmp_note_oldest_first);
    }

    *out_list = list;
    *out_total_bytes = total;
    return count;
}

bool orb_meeting_notes_enforce_limits(size_t max_count,
                                      size_t max_total_bytes,
                                      orb_notes_prune_stats_t *out_stats)
{
    orb_notes_prune_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    note_entry_t *list = NULL;
    size_t total_bytes = 0;
    size_t count = scan_notes_sorted(&list, &total_bytes);

    size_t cur_count = count;
    size_t cur_bytes = total_bytes;

    for (size_t i = 0; i < count; i++) {
        bool over_count = (cur_count > max_count);
        bool over_bytes = (cur_bytes > max_total_bytes);
        if (!over_count && !over_bytes) {
            break;
        }
        char vpath[160];
        snprintf(vpath, sizeof(vpath), "%s/%s", ORB_NOTES_DIR_PATH, list[i].name);
        if (orb_platform_fs_remove(vpath)) {
            cur_count--;
            cur_bytes = (cur_bytes >= list[i].size) ? (cur_bytes - list[i].size) : 0;
            stats.removed_count++;
            stats.removed_bytes += list[i].size;
            MTG_LOGI("retention pruned old note %s (%zu B)", vpath, list[i].size);
        }
    }

    free(list);
    stats.file_count  = cur_count;
    stats.total_bytes = cur_bytes;
    if (out_stats) *out_stats = stats;
    return true;
}

bool orb_meeting_notes_enforce_default_retention(orb_notes_prune_stats_t *out_stats)
{
    return orb_meeting_notes_enforce_limits(ORB_NOTES_MAX_COUNT,
                                            ORB_NOTES_MAX_TOTAL_BYTES,
                                            out_stats);
}

size_t orb_meeting_notes_reclaim_bytes(size_t bytes_needed, size_t *out_deleted_count)
{
    if (out_deleted_count) *out_deleted_count = 0;
    if (bytes_needed == 0) return 0;

    note_entry_t *list = NULL;
    size_t total_bytes = 0;
    size_t count = scan_notes_sorted(&list, &total_bytes);

    size_t reclaimed = 0;
    size_t deleted = 0;
    for (size_t i = 0; i < count && reclaimed < bytes_needed; i++) {
        char vpath[160];
        snprintf(vpath, sizeof(vpath), "%s/%s", ORB_NOTES_DIR_PATH, list[i].name);
        if (orb_platform_fs_remove(vpath)) {
            /* FATFS allocates in 4 KB sectors; account actual file bytes for deterministic math */
            reclaimed += list[i].size > 0 ? list[i].size : 4096u;
            deleted++;
            MTG_LOGI("reclaimed note %s (%zu B) for media storage", vpath, list[i].size);
        }
    }

    free(list);
    if (out_deleted_count) *out_deleted_count = deleted;
    return reclaimed;
}

bool orb_meeting_notes_total_bytes(size_t *out_count, size_t *out_total_bytes)
{
    if (out_count) *out_count = 0;
    if (out_total_bytes) *out_total_bytes = 0;
    if (!orb_platform_fs_init()) return false;

    note_entry_t *list = NULL;
    size_t total_bytes = 0;
    size_t count = scan_notes_sorted(&list, &total_bytes);
    free(list);

    if (out_count) *out_count = count;
    if (out_total_bytes) *out_total_bytes = total_bytes;
    return true;
}

static bool erase_mtg_kv_str_checked(const char *key)
{
    char *tmp = (char *)orb_net_malloc(256);
    if (!tmp) return false;
    bool res = false;
    if (!orb_platform_kv_get_str(key, tmp, 256)) {
        (void)orb_platform_kv_erase(key);
        res = !orb_platform_kv_get_str(key, tmp, 256);
    } else {
        bool ok = orb_platform_kv_erase(key);
        res = ok && !orb_platform_kv_get_str(key, tmp, 256);
    }
    mtg_secure_zero(tmp, 256);
    orb_net_free(tmp);
    return res;
}

bool orb_meeting_notes_wipe_all(void)
{
    if (!orb_platform_fs_init()) return false;

    note_entry_t *list = NULL;
    size_t total_bytes = 0;
    size_t count = scan_notes_sorted(&list, &total_bytes);

    bool all_ok = true;
    for (size_t i = 0; i < count; i++) {
        char vpath[160];
        snprintf(vpath, sizeof(vpath), "%s/%s", ORB_NOTES_DIR_PATH, list[i].name);
        if (!orb_platform_fs_remove(vpath)) {
            all_ok = false;
        }
    }
    free(list);

    /* Verify no notes remain on disk */
    note_entry_t *rem_list = NULL;
    size_t rem_bytes = 0;
    size_t rem_count = scan_notes_sorted(&rem_list, &rem_bytes);
    free(rem_list);
    if (rem_count != 0) {
        all_ok = false;
    }

    /* Erase Meeting last-summary KV keys (read-only refs from orb_app_meeting.c) */
    static const char *const kMtgKvKeys[] = {
        "mtg_last_t",
        "mtg_last_tm",
        "mtg_last_url",
        "mtg_last_b0",
        "mtg_last_b1",
        "mtg_last_b2",
    };
    for (size_t i = 0; i < sizeof(kMtgKvKeys) / sizeof(kMtgKvKeys[0]); i++) {
        if (!erase_mtg_kv_str_checked(kMtgKvKeys[i])) {
            all_ok = false;
        }
    }
    return all_ok;
}

uint32_t orb_meeting_persist_barrier_begin(void)
{
    atomic_store(&s_mtg.persist_barrier, true);
    uint32_t new_epoch = atomic_fetch_add(&s_mtg.persist_epoch, 1u) + 1u;
    if (s_mtg.worker_started) {
        lock_cmd();
        s_mtg.session_gen++;
        s_mtg.start_req = false;
        s_mtg.stop_req  = false;
        s_mtg.abort_req = true;
        memset(s_mtg.api_key, 0, sizeof(s_mtg.api_key));
        memset(&s_mtg.stats, 0, sizeof(s_mtg.stats));
        wake_worker();
        unlock_cmd();
    }
    MTG_LOGI("meeting persist barrier engaged (epoch=%u)", (unsigned)new_epoch);
    return new_epoch;
}

void orb_meeting_persist_barrier_end(void)
{
    atomic_store(&s_mtg.persist_barrier, false);
}

bool orb_meeting_persist_barrier_active(void)
{
    return atomic_load(&s_mtg.persist_barrier);
}

uint32_t orb_meeting_persist_epoch(void)
{
    return atomic_load(&s_mtg.persist_epoch);
}

static __attribute__((noinline)) void write_note_md_on_lvgl_thread(
    const char *note_id, const char *md, size_t md_len)
{
    if (!note_id || !note_id[0] || !md || md_len == 0) return;
    if (atomic_load(&s_mtg.persist_barrier)) {
        MTG_LOGI("write barrier active; skipping note write for %s", note_id);
        return;
    }

    orb_platform_fs_init();
#ifdef ESP_PLATFORM
    (void)mkdir(ORB_NOTES_DIR_PATH, 0755);
#endif
    char path[128];
    snprintf(path, sizeof(path), "%s/%s.md", ORB_NOTES_DIR_PATH, note_id);

    orb_fs_file_t *fp = orb_platform_fs_open(path, "wb");
    if (!fp) {
        /* Retry once after reclaiming oldest notes in case /media is tight */
        (void)orb_meeting_notes_reclaim_bytes(md_len + 8192u, NULL);
        fp = orb_platform_fs_open(path, "wb");
        if (!fp) {
            MTG_LOGW("failed to open %s for writing", path);
            return;
        }
    }
    size_t wrote = orb_platform_fs_write(fp, md, md_len);
    bool ok = orb_platform_fs_close(fp) && (wrote == md_len);
    if (!ok) {
        orb_platform_fs_remove(path);
        if (orb_meeting_notes_reclaim_bytes(md_len + 16384u, NULL) > 0) {
            fp = orb_platform_fs_open(path, "wb");
            if (fp) {
                wrote = orb_platform_fs_write(fp, md, md_len);
                ok = orb_platform_fs_close(fp) && (wrote == md_len);
                if (!ok) orb_platform_fs_remove(path);
            }
        }
    }

    if (ok) {
        lock_cmd();
        snprintf(s_mtg.stats.last_note_path, sizeof(s_mtg.stats.last_note_path), "%s", path);
        s_mtg.stats.md_bytes = md_len;
        unlock_cmd();
        MTG_LOGI("saved %s (%zu bytes)", path, md_len);
        orb_notes_prune_stats_t pstats;
        orb_meeting_notes_enforce_default_retention(&pstats);
        if (pstats.removed_count > 0) {
            MTG_LOGI("notes retention: kept %zu files (%zu B), removed %zu old (%zu B)",
                     pstats.file_count, pstats.total_bytes,
                     pstats.removed_count, pstats.removed_bytes);
        }
    } else {
        MTG_LOGW("short write to %s (%zu/%zu bytes)", path, wrote, md_len);
    }
}

static bool handle_save_and_summary_msg(const mtg_ui_msg_t *m)
{
    if (!m) return false;
    if (atomic_load(&s_mtg.persist_barrier) ||
        m->persist_epoch != atomic_load(&s_mtg.persist_epoch)) {
        MTG_LOGI("rejected stale meeting note persist (msg_epoch=%u cur_epoch=%u barrier=%d)",
                 (unsigned)m->persist_epoch,
                 (unsigned)atomic_load(&s_mtg.persist_epoch),
                 (int)atomic_load(&s_mtg.persist_barrier));
        return false;
    }

    write_note_md_on_lvgl_thread(m->note_id, m->md_data, m->md_len);
    const char *bptrs[ORB_MEETING_MAX_BULLETS];
    for (size_t i = 0; i < m->bullet_count && i < ORB_MEETING_MAX_BULLETS; i++) {
        bptrs[i] = m->bullets[i];
    }
    if (s_mtg.worker_started) {
        lock_cmd();
        s_mtg.stats.ui_state = ORB_MEETING_STATE_SUMMARY;
        snprintf(s_mtg.stats.last_note_id, sizeof(s_mtg.stats.last_note_id), "%s", m->note_id);
        snprintf(s_mtg.stats.last_note_url, sizeof(s_mtg.stats.last_note_url), "%s", m->url);
        snprintf(s_mtg.stats.last_title, sizeof(s_mtg.stats.last_title), "%s", m->title);
        unlock_cmd();
    }
    orb_meeting_push_summary(m->title, bptrs, m->bullet_count, m->url);
    return true;
}

#ifndef ESP_PLATFORM
bool orb_meeting_live_test_dispatch_summary(uint32_t persist_epoch,
                                            const char *note_id,
                                            const char *title,
                                            const char *md_data,
                                            size_t md_len)
{
    mtg_ui_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type          = MTG_UI_SAVE_AND_SUMMARY;
    msg.persist_epoch = persist_epoch;
    msg.md_data       = (char *)md_data;
    msg.md_len        = md_len;
    snprintf(msg.note_id, sizeof(msg.note_id), "%s", note_id ? note_id : "");
    snprintf(msg.title, sizeof(msg.title), "%s", title ? title : "");
    snprintf(msg.url, sizeof(msg.url), "http://127.0.0.1/notes/%s", msg.note_id);
    return handle_save_and_summary_msg(&msg);
}
#endif

static void mtg_ui_async_cb(void *arg)
{
    mtg_ui_msg_t *m = (mtg_ui_msg_t *)arg;
    if (!m) return;

    if (m->type == MTG_UI_MIC_LEVEL) {
        s_mtg.mic_push_pending = false;
    }

    lock_cmd();
    uint32_t cur_gen = s_mtg.session_gen;
    unlock_cmd();

    /* Persist completed note even if user exited Meeting screen during LLM generation,
     * UNLESS a factory-reset write barrier or invalidation epoch has invalidated this session. */
    if (m->type == MTG_UI_SAVE_AND_SUMMARY) {
        (void)handle_save_and_summary_msg(m);
        orb_net_free(m->md_data);
        orb_net_free(m);
        return;
    }

    if (m->gen != cur_gen) {
        orb_net_free(m->md_data);
        orb_net_free(m);
        return;
    }

    switch (m->type) {
        case MTG_UI_STATE:
            lock_cmd();
            s_mtg.stats.ui_state = m->state;
            unlock_cmd();
            orb_meeting_push_state(m->state);
            break;
        case MTG_UI_SEGMENT:
            orb_meeting_push_segment(m->seg_id, m->text, m->speaker, m->flag, m->f0, m->f1);
            break;
        case MTG_UI_SPEAKER_UPD:
            orb_meeting_push_speaker_update(m->seg_id, m->speaker);
            break;
        case MTG_UI_ERROR:
            lock_cmd();
            s_mtg.stats.ui_state = m->flag ? ORB_MEETING_STATE_RECONNECTING : ORB_MEETING_STATE_ERROR;
            unlock_cmd();
            orb_meeting_push_error(m->text, m->flag);
            break;
        case MTG_UI_MIC_LEVEL:
            orb_meeting_push_mic_level(m->f0);
            break;
        case MTG_UI_AUDIO_DROP:
            orb_meeting_push_audio_drop(m->u0, m->u1);
            break;
        default:
            break;
    }

    orb_net_free(m->md_data);
    orb_net_free(m);
}

static void post_state(uint32_t gen, orb_meeting_state_t st)
{
    mtg_ui_msg_t *m = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (!m) return;
    m->type  = MTG_UI_STATE;
    m->gen   = gen;
    m->state = st;
    if (!orb_live_async_call(mtg_ui_async_cb, m)) orb_net_free(m);
}

static void post_error(uint32_t gen, const char *msg, bool recoverable)
{
    mtg_ui_msg_t *m = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (!m) return;
    m->type = MTG_UI_ERROR;
    m->gen  = gen;
    m->flag = recoverable;
    snprintf(m->text, sizeof(m->text), "%s", msg ? msg : "");
    if (!orb_live_async_call(mtg_ui_async_cb, m)) orb_net_free(m);
}

static void post_mic_level(uint32_t gen, float lvl)
{
    if (s_mtg.mic_push_pending) return;
    mtg_ui_msg_t *m = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (!m) return;
    s_mtg.mic_push_pending = true;
    m->type = MTG_UI_MIC_LEVEL;
    m->gen  = gen;
    m->f0   = lvl;
    if (!orb_live_async_call(mtg_ui_async_cb, m)) {
        s_mtg.mic_push_pending = false;
        orb_net_free(m);
    }
}

static void post_audio_drop(uint32_t gen, uint32_t dropped_frames, uint32_t dropped_ms)
{
    mtg_ui_msg_t *m = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (!m) return;
    m->type = MTG_UI_AUDIO_DROP;
    m->gen  = gen;
    m->u0   = dropped_frames;
    m->u1   = dropped_ms;
    if (!orb_live_async_call(mtg_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

/* ---- Uplink Audio Ring Buffer ---- */

static void uplink_clear(void)
{
    lock_uplink();
    s_mtg.uplink_head           = 0;
    s_mtg.uplink_tail           = 0;
    s_mtg.uplink_count          = 0;
    s_mtg.uplink_head_seq       = 0;
    s_mtg.uplink_pending_drop_b = 0;
    unlock_uplink();
}

static void meeting_mic_cb(const orb_audio_mic_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (!frame || !frame->pcm || frame->samples == 0 || !atomic_load(&s_mtg.recording)) return;

    const uint8_t *src = (const uint8_t *)frame->pcm;
    size_t bytes = frame->samples * sizeof(int16_t);

    lock_uplink();
    if (s_mtg.uplink_ring) {
        if (bytes > MTG_UPLINK_RING_BYTES) {
            size_t excess = bytes - MTG_UPLINK_RING_BYTES;
            if ((excess & 1U) != 0 && excess < bytes) excess++;
            size_t drop = s_mtg.uplink_count + excess;
            s_mtg.uplink_head = 0;
            s_mtg.uplink_tail = 0;
            s_mtg.uplink_count = 0;
            s_mtg.uplink_head_seq += drop;
            s_mtg.uplink_pending_drop_b += drop;
            src += excess;
            bytes -= excess;
        } else if (s_mtg.uplink_count + bytes > MTG_UPLINK_RING_BYTES) {
            size_t drop = (s_mtg.uplink_count + bytes) - MTG_UPLINK_RING_BYTES;
            if ((drop & 1U) != 0 && drop < s_mtg.uplink_count) drop++;
            if (drop > s_mtg.uplink_count) drop = s_mtg.uplink_count;
            s_mtg.uplink_head = (s_mtg.uplink_head + drop) % MTG_UPLINK_RING_BYTES;
            s_mtg.uplink_count -= drop;
            s_mtg.uplink_head_seq += drop;
            s_mtg.uplink_pending_drop_b += drop;
        }
        size_t first = MTG_UPLINK_RING_BYTES - s_mtg.uplink_tail;
        if (first > bytes) first = bytes;
        memcpy(s_mtg.uplink_ring + s_mtg.uplink_tail, src, first);
        if (bytes > first) {
            memcpy(s_mtg.uplink_ring, src + first, bytes - first);
        }
        s_mtg.uplink_tail = (s_mtg.uplink_tail + bytes) % MTG_UPLINK_RING_BYTES;
        s_mtg.uplink_count += bytes;
    }
    unlock_uplink();
}

static size_t uplink_peek(uint8_t *dst, size_t max_bytes, uint64_t *out_head_seq)
{
    size_t take = 0;
    uint64_t seq = 0;
    lock_uplink();
    if (s_mtg.uplink_ring && s_mtg.uplink_count > 0) {
        take = s_mtg.uplink_count < max_bytes ? s_mtg.uplink_count : max_bytes;
        seq = s_mtg.uplink_head_seq;
        size_t first = MTG_UPLINK_RING_BYTES - s_mtg.uplink_head;
        if (first > take) first = take;
        memcpy(dst, s_mtg.uplink_ring + s_mtg.uplink_head, first);
        if (take > first) {
            memcpy(dst + first, s_mtg.uplink_ring, take - first);
        }
    }
    unlock_uplink();
    if (out_head_seq) *out_head_seq = seq;
    return take;
}

static void uplink_consume(uint64_t peek_seq, size_t sent_bytes)
{
    if (sent_bytes == 0) return;
    lock_uplink();
    if (s_mtg.uplink_ring) {
        uint64_t already_evicted = (s_mtg.uplink_head_seq >= peek_seq)
                                       ? (s_mtg.uplink_head_seq - peek_seq)
                                       : 0;
        uint64_t overlap = already_evicted < sent_bytes ? already_evicted : sent_bytes;
        /* Bytes evicted while this peek was already being enqueued succeeded on wire */
        if (overlap > 0) {
            if (s_mtg.uplink_pending_drop_b >= overlap) {
                s_mtg.uplink_pending_drop_b -= overlap;
            } else {
                s_mtg.uplink_pending_drop_b = 0;
            }
        }
        size_t rem = (size_t)(sent_bytes - overlap);
        if (rem > s_mtg.uplink_count) rem = s_mtg.uplink_count;
        s_mtg.uplink_head = (s_mtg.uplink_head + rem) % MTG_UPLINK_RING_BYTES;
        s_mtg.uplink_count -= rem;
        s_mtg.uplink_head_seq += rem;
    }
    unlock_uplink();
}

/* ---- Transcript & Markdown Summary Helpers ---- */

static void transcript_append_raw_locked(const char *line)
{
    if (!line || line[0] == '\0') return;
    size_t add = strlen(line);
    if (s_mtg.transcript_len + add + 1 > MTG_TRANSCRIPT_MAX_B) return;

    if (s_mtg.transcript_len + add + 1 > s_mtg.transcript_cap) {
        size_t ncap = s_mtg.transcript_cap ? s_mtg.transcript_cap * 2 : 4096;
        while (ncap < s_mtg.transcript_len + add + 1) ncap *= 2;
        if (ncap > MTG_TRANSCRIPT_MAX_B) ncap = MTG_TRANSCRIPT_MAX_B;
        char *nb = (char *)orb_net_realloc(s_mtg.transcript, ncap);
        if (!nb) return;
        s_mtg.transcript = nb;
        s_mtg.transcript_cap = ncap;
    }
    memcpy(s_mtg.transcript + s_mtg.transcript_len, line, add);
    s_mtg.transcript_len += add;
    s_mtg.transcript[s_mtg.transcript_len] = '\0';
}

static void mtg_record_dropped_audio_bytes(uint64_t delta_b, bool force_ui, bool is_ws_tx_drop)
{
    if (delta_b == 0) return;

    uint64_t now = orb_net_now_ms();
    uint32_t cur_rel_ms = rel_ms();
    uint32_t total_bytes = 0;
    uint32_t total_frames = 0;
    uint32_t total_ms = 0;
    uint32_t gap_count = 0;
    bool should_push_ui = false;

    lock_data();
    uint32_t prev_bytes = s_mtg.dropped_audio_bytes;
    uint64_t sum_b = (uint64_t)s_mtg.dropped_audio_bytes + delta_b;
    if (sum_b > UINT32_MAX) sum_b = UINT32_MAX;
    s_mtg.dropped_audio_bytes = (uint32_t)sum_b;
    s_mtg.dropped_audio_frames = (s_mtg.dropped_audio_bytes + MTG_FEED_CHUNK_BYTES - 1U) /
                                 MTG_FEED_CHUNK_BYTES;
    total_bytes = s_mtg.dropped_audio_bytes;
    total_frames = s_mtg.dropped_audio_frames;
    total_ms = (uint32_t)(((uint64_t)total_bytes * 1000ULL + 16000ULL) / 32000ULL);
    if (total_ms == 0 && total_bytes > 0) total_ms = 1;

    if (s_mtg.drop_gap_stored > 0 && now >= s_mtg.last_drop_record_ms &&
        (now - s_mtg.last_drop_record_ms) <= 2000ULL) {
        uint64_t gsum = (uint64_t)s_mtg.drop_gaps[s_mtg.drop_gap_stored - 1U].dropped_bytes + delta_b;
        s_mtg.drop_gaps[s_mtg.drop_gap_stored - 1U].dropped_bytes =
            (gsum > UINT32_MAX) ? UINT32_MAX : (uint32_t)gsum;
    } else {
        s_mtg.drop_gap_count++;
        if (s_mtg.drop_gap_stored < MTG_MAX_DROP_GAPS) {
            s_mtg.drop_gaps[s_mtg.drop_gap_stored].start_rel_ms = cur_rel_ms;
            s_mtg.drop_gaps[s_mtg.drop_gap_stored].dropped_bytes =
                (delta_b > UINT32_MAX) ? UINT32_MAX : (uint32_t)delta_b;
            s_mtg.drop_gap_stored++;
        }
        uint32_t s_total = cur_rel_ms / 1000U;
        char gap_line[128];
        snprintf(gap_line, sizeof(gap_line),
                 "[录音遗漏 %02u:%02u %s，部分语音未录入]\n",
                 (unsigned)(s_total / 60U), (unsigned)(s_total % 60U),
                 is_ws_tx_drop ? "网络中断" : "缓冲超限");
        transcript_append_raw_locked(gap_line);
    }
    s_mtg.last_drop_record_ms = now;
    gap_count = s_mtg.drop_gap_count;

    uint32_t disp_tenths = (total_ms + 50U) / 100U;
    if (disp_tenths < 1U) disp_tenths = 1U;
    if (force_ui || prev_bytes == 0 || disp_tenths != s_mtg.last_ui_drop_tenths) {
        s_mtg.last_ui_drop_tenths = disp_tenths;
        should_push_ui = true;
    }
    unlock_data();

    lock_cmd();
    if (total_bytes >= s_mtg.stats.dropped_audio_bytes) {
        s_mtg.stats.dropped_audio_bytes  = total_bytes;
        s_mtg.stats.dropped_audio_frames = total_frames;
        s_mtg.stats.dropped_audio_ms     = total_ms;
    }
    if (gap_count > s_mtg.stats.drop_gap_count) {
        s_mtg.stats.drop_gap_count = gap_count;
    }
    unlock_cmd();

    MTG_LOGW("t=+%ums %s audio loss: +%u B (total=%u B / %u frames / %u ms, gaps=%u)",
             cur_rel_ms, is_ws_tx_drop ? "ws tx" : "uplink ring",
             (unsigned)delta_b, (unsigned)total_bytes,
             (unsigned)total_frames, (unsigned)total_ms, (unsigned)gap_count);

    if (should_push_ui && atomic_load(&s_mtg.recording)) {
        post_audio_drop(atomic_load(&s_mtg.active_gen), total_frames, total_ms);
    }
}

static void mtg_account_pending_drops(bool force_ui)
{
    lock_uplink();
    uint64_t delta_b = s_mtg.uplink_pending_drop_b;
    s_mtg.uplink_pending_drop_b = 0;
    unlock_uplink();

    mtg_record_dropped_audio_bytes(delta_b, force_ui, false);
}

static void mtg_account_remaining_ring_as_dropped(void)
{
    lock_uplink();
    if (s_mtg.uplink_count > 0) {
        s_mtg.uplink_head_seq += s_mtg.uplink_count;
        s_mtg.uplink_pending_drop_b += s_mtg.uplink_count;
        s_mtg.uplink_head = 0;
        s_mtg.uplink_tail = 0;
        s_mtg.uplink_count = 0;
    }
    unlock_uplink();
    mtg_account_pending_drops(false);
}

static void transcript_append_locked(const char *spk, double start_s, double end_s, const char *text)
{
    if (!text || text[0] == '\0') return;
    const char *s = (spk && spk[0]) ? spk : "S01";

    if (strstr(s_mtg.speakers_csv, s) == NULL) {
        size_t cur = strlen(s_mtg.speakers_csv);
        if (cur > 0 && cur + 2 < sizeof(s_mtg.speakers_csv)) {
            strncat(s_mtg.speakers_csv, ", ", sizeof(s_mtg.speakers_csv) - cur - 1);
            cur = strlen(s_mtg.speakers_csv);
        }
        if (cur + strlen(s) + 1 < sizeof(s_mtg.speakers_csv)) {
            strncat(s_mtg.speakers_csv, s, sizeof(s_mtg.speakers_csv) - cur - 1);
        }
    }

    char *line = (char *)orb_net_malloc(400);
    if (!line) return;
    int n = snprintf(line, 400, "[%s %.2f-%.2fs] %s\n", s, start_s, end_s, text);
    if (n > 0) {
        transcript_append_raw_locked(line);
    }
    orb_net_free(line);
}

/* Strip inline Markdown markers (**bold**, *italic*, `code`) & copy UTF-8 safely */
static void clean_md_text(const char *src, char *dst, size_t dst_cap)
{
    if (!src || !dst || dst_cap == 0) return;
    while (*src && isspace((unsigned char)*src)) src++;

    size_t out = 0;
    const char *p = src;
    while (*p && *p != '\r' && *p != '\n' && out + 4 < dst_cap) {
        if (*p == '*' || *p == '`' || *p == '#') {
            p++;
            continue;
        }
        unsigned char c = (unsigned char)*p;
        size_t clen = 1;
        if ((c & 0xE0) == 0xC0) clen = 2;
        else if ((c & 0xF0) == 0xE0) clen = 3;
        else if ((c & 0xF8) == 0xF0) clen = 4;
        if (out + clen >= dst_cap) break;
        for (size_t k = 0; k < clen && p[k]; k++) {
            dst[out++] = p[k];
        }
        p += clen;
    }
    while (out > 0 && isspace((unsigned char)dst[out - 1])) out--;
    dst[out] = '\0';
}

static const char *match_list_item(const char *line)
{
    /* Match top-level "- text", "* text", or "1. text" (not deeply indented sub-items) */
    if (line[0] == ' ' && line[1] == ' ') return NULL;
    const char *p = line;
    if (*p == ' ') p++;
    if ((*p == '-' || *p == '*') && p[1] == ' ') {
        return p + 2;
    }
    if (isdigit((unsigned char)*p)) {
        while (isdigit((unsigned char)*p)) p++;
        if ((*p == '.' || *p == ')') && p[1] == ' ') {
            return p + 2;
        }
    }
    return NULL;
}

static void trim_utf8_display_units(char *s, int max_units)
{
    if (!s || max_units <= 2) return;
    int units = 0;
    size_t i = 0;
    size_t cut_pos = 0;
    bool overflow = false;

    while (s[i] != '\0') {
        unsigned char c = (unsigned char)s[i];
        size_t clen = 1;
        int w = 1;
        if ((c & 0x80u) == 0) {
            clen = 1;
            w = 1;
        } else if ((c & 0xE0u) == 0xC0u) {
            clen = 2;
            w = 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            clen = 3;
            w = 2;
        } else if ((c & 0xF8u) == 0xF0u) {
            clen = 4;
            w = 2;
        }
        if (units + w > max_units) {
            overflow = true;
            break;
        }
        units += w;
        if (units <= max_units - 2) {
            cut_pos = i + clen;
        }
        i += clen;
    }

    if (overflow) {
        s[cut_pos] = '\0';
        /* Append UTF-8 ellipsis "…" (3 bytes) if room (caller buffers are >= 128 B) */
        strcat(s, "…");
    }
}

typedef struct {
    char fallback_bullets[ORB_MEETING_MAX_BULLETS][160];
    char line[512];
    char cleaned[160];
} extract_summary_scratch_t;

static __attribute__((noinline)) void extract_title_and_bullets(
    const char *md,
    char *out_title, size_t title_cap,
    char out_bullets[ORB_MEETING_MAX_BULLETS][160],
    size_t *out_bullet_count)
{
    snprintf(out_title, title_cap, "会议纪要");
    *out_bullet_count = 0;
    if (!md || !md[0]) return;

    extract_summary_scratch_t *sc = (extract_summary_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) return;

    bool have_title = false;
    bool in_key_section = false;
    size_t fb_count = 0;

    const char *p = md;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        size_t copy_n = len < sizeof(sc->line) - 1 ? len : sizeof(sc->line) - 1;
        memcpy(sc->line, p, copy_n);
        sc->line[copy_n] = '\0';
        while (copy_n > 0 && (sc->line[copy_n - 1] == '\r' || sc->line[copy_n - 1] == ' ')) {
            sc->line[--copy_n] = '\0';
        }

        if (!have_title && sc->line[0] == '#' && sc->line[1] == ' ') {
            clean_md_text(sc->line + 2, out_title, title_cap);
            if (out_title[0] != '\0') have_title = true;
        } else if (sc->line[0] == '#' && sc->line[1] == '#') {
            in_key_section = (strstr(sc->line, "要点") != NULL ||
                              strstr(sc->line, "核心") != NULL ||
                              strstr(sc->line, "决议") != NULL ||
                              strstr(sc->line, "总结") != NULL);
        } else {
            const char *item = match_list_item(sc->line);
            if (item && item[0] != '\0') {
                clean_md_text(item, sc->cleaned, sizeof(sc->cleaned));
                if (sc->cleaned[0] != '\0') {
                    if (in_key_section && *out_bullet_count < ORB_MEETING_MAX_BULLETS) {
                        snprintf(out_bullets[*out_bullet_count], 160, "%s", sc->cleaned);
                        (*out_bullet_count)++;
                    } else if (fb_count < ORB_MEETING_MAX_BULLETS &&
                               strstr(sc->cleaned, "会议时间") == NULL &&
                               strstr(sc->cleaned, "参会人") == NULL) {
                        snprintf(sc->fallback_bullets[fb_count], 160, "%s", sc->cleaned);
                        fb_count++;
                    }
                }
            }
        }

        if (!eol) break;
        p = eol + 1;
    }

    for (size_t i = 0; i < fb_count && *out_bullet_count < ORB_MEETING_MAX_BULLETS; i++) {
        snprintf(out_bullets[*out_bullet_count], 160, "%s", sc->fallback_bullets[i]);
        (*out_bullet_count)++;
    }
    orb_net_free(sc);

    /* Keep UI summary preview crisp on the 466x466 round screen (full text is in /media/notes/<id>.md) */
    trim_utf8_display_units(out_title, 34);
    for (size_t i = 0; i < *out_bullet_count; i++) {
        trim_utf8_display_units(out_bullets[i], 46);
    }
}

/* ---- svc_asr_rt Callbacks (invoked from WS RX Thread) ---- */

static void on_asr_ready(const char *session_id, const char *task_id, void *ud)
{
    (void)task_id;
    (void)ud;
    MTG_LOGI("t=+%ums asr ready session=%.16s (epoch=%u)",
             rel_ms(), session_id ? session_id : "", (unsigned)atomic_load(&s_mtg.asr_epoch));
    atomic_store(&s_mtg.asr_dropped, false);
    if (s_mtg.reconnecting) {
        s_mtg.reconnecting = false;
        post_state(atomic_load(&s_mtg.active_gen), ORB_MEETING_STATE_RECORDING);
    }
}

static void on_asr_segment(const svc_asr_segment_t *seg, void *ud)
{
    (void)ud;
    if (!seg || !seg->segment_id[0]) return;

    uint32_t epoch = atomic_load(&s_mtg.asr_epoch);
    char mapped_id[48];
    if (epoch == 0) {
        snprintf(mapped_id, sizeof(mapped_id), "%s", seg->segment_id);
    } else {
        snprintf(mapped_id, sizeof(mapped_id), "r%u_%s",
                 (unsigned)epoch, seg->segment_id);
    }

    bool speaker_changed = false;
    lock_data();
    mtg_seg_track_t *tr = NULL;
    if (s_mtg.segs) {
        for (size_t i = 0; i < s_mtg.seg_track_count; i++) {
            if (s_mtg.segs[i].used && strcmp(s_mtg.segs[i].mapped_id, mapped_id) == 0) {
                tr = &s_mtg.segs[i];
                break;
            }
        }
        if (!tr) {
            if (s_mtg.seg_track_count < MTG_MAX_TRACKED_SEGS) {
                tr = &s_mtg.segs[s_mtg.seg_track_count++];
            } else {
                memmove(&s_mtg.segs[0], &s_mtg.segs[1],
                        (MTG_MAX_TRACKED_SEGS - 1) * sizeof(mtg_seg_track_t));
                tr = &s_mtg.segs[MTG_MAX_TRACKED_SEGS - 1];
            }
            memset(tr, 0, sizeof(*tr));
            tr->used = true;
            snprintf(tr->mapped_id, sizeof(tr->mapped_id), "%s", mapped_id);
        }

        if (seg->speaker[0] != '\0') {
            if (tr->last_speaker[0] != '\0' && strcmp(tr->last_speaker, seg->speaker) != 0) {
                speaker_changed = true;
            }
            snprintf(tr->last_speaker, sizeof(tr->last_speaker), "%s", seg->speaker);
        }
        if (seg->text) {
            snprintf(tr->last_text, sizeof(tr->last_text), "%s", seg->text);
        }
        tr->start_s = seg->start_s;
        tr->end_s   = seg->end_s;
        if (seg->is_final && !tr->finalized) {
            tr->finalized = true;
            transcript_append_locked(tr->last_speaker, seg->start_s, seg->end_s, seg->text);
        }
    }
    unlock_data();

    lock_cmd();
    if (seg->is_final) s_mtg.stats.done_segments++;
    else               s_mtg.stats.partial_events++;
    if (speaker_changed) s_mtg.stats.speaker_updates++;
    unlock_cmd();

    if (seg->is_final) {
        MTG_LOGI("t=+%ums DONE %s [%s%s] %.2f-%.2fs: %s",
                 rel_ms(), mapped_id,
                 seg->speaker[0] ? seg->speaker : "?",
                 seg->speaker_status[0] ? "/unresolved" : "",
                 seg->start_s, seg->end_s, seg->text ? seg->text : "");
    }

    if (speaker_changed) {
        mtg_ui_msg_t *sm = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
        if (sm) {
            sm->type = MTG_UI_SPEAKER_UPD;
            sm->gen  = atomic_load(&s_mtg.active_gen);
            snprintf(sm->seg_id, sizeof(sm->seg_id), "%s", mapped_id);
            snprintf(sm->speaker, sizeof(sm->speaker), "%s", seg->speaker);
            if (!orb_live_async_call(mtg_ui_async_cb, sm)) orb_net_free(sm);
        }
    }

    mtg_ui_msg_t *m = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (m) {
        m->type = MTG_UI_SEGMENT;
        m->gen  = atomic_load(&s_mtg.active_gen);
        m->flag = seg->is_final;
        m->f0   = (float)seg->start_s;
        m->f1   = (float)seg->end_s;
        snprintf(m->seg_id, sizeof(m->seg_id), "%s", mapped_id);
        snprintf(m->speaker, sizeof(m->speaker), "%s", seg->speaker);
        snprintf(m->text, sizeof(m->text), "%s", seg->text ? seg->text : "");
        if (!orb_live_async_call(mtg_ui_async_cb, m)) orb_net_free(m);
    }
}

static void on_asr_completed(int seg_count, double dur_s, void *ud)
{
    (void)ud;
    MTG_LOGI("t=+%ums session.completed (segments=%d, dur=%.2fs)", rel_ms(), seg_count, dur_s);
}

static void on_asr_error(const char *code, const char *msg, void *ud)
{
    (void)ud;
    MTG_LOGW("t=+%ums asr error code=%s msg=%s", rel_ms(), code ? code : "", msg ? msg : "");
}

static void on_asr_closed(uint16_t code, const char *reason, void *ud)
{
    (void)ud;
    MTG_LOGI("t=+%ums asr closed code=%u reason=\"%s\"", rel_ms(), code, reason ? reason : "");
    if (atomic_load(&s_mtg.recording)) {
        atomic_store(&s_mtg.asr_dropped, true);
    }
}

static void on_asr_audio_drop(size_t dropped_pcm_bytes, void *ud)
{
    (void)ud;
    if (dropped_pcm_bytes == 0 || atomic_load(&s_mtg.aborting)) return;
    mtg_record_dropped_audio_bytes((uint64_t)dropped_pcm_bytes, false, true);
}

/* ---- LLM Streaming Collector ---- */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} md_buf_t;

static bool llm_md_chunk_cb(const char *delta, size_t len, void *ud)
{
    md_buf_t *b = (md_buf_t *)ud;
    if (atomic_load(&s_mtg.persist_barrier)) return false;
    if (!delta || len == 0) return true;
    if (b->len + len + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + len + 1) ncap *= 2;
        if (ncap > 64 * 1024) return false;
        char *nb = (char *)orb_net_realloc(b->buf, ncap);
        if (!nb) return false;
        b->buf = nb;
        b->cap = ncap;
    }
    memcpy(b->buf + b->len, delta, len);
    b->len += len;
    b->buf[b->len] = '\0';
    return true;
}

static __attribute__((noinline)) void append_summary_gap_notice(md_buf_t *md)
{
    if (!md || !md->buf || md->len == 0) return;

    uint32_t drop_bytes = 0;
    uint32_t drop_frames = 0;
    uint32_t gap_count = 0;
    mtg_drop_gap_t gaps[MTG_MAX_DROP_GAPS];
    size_t gap_stored = 0;

    lock_data();
    drop_bytes = s_mtg.dropped_audio_bytes;
    drop_frames = s_mtg.dropped_audio_frames;
    gap_count = s_mtg.drop_gap_count;
    gap_stored = s_mtg.drop_gap_stored;
    if (gap_stored > MTG_MAX_DROP_GAPS) gap_stored = MTG_MAX_DROP_GAPS;
    if (gap_stored > 0) {
        memcpy(gaps, s_mtg.drop_gaps, gap_stored * sizeof(mtg_drop_gap_t));
    }
    unlock_data();

    if (drop_bytes == 0 && drop_frames == 0) return;

    uint32_t drop_ms = (uint32_t)(((uint64_t)drop_bytes * 1000ULL + 16000ULL) / 32000ULL);
    if (drop_ms == 0) drop_ms = 1;
    double drop_sec = (double)drop_ms / 1000.0;
    if (drop_sec < 0.1) drop_sec = 0.1;
    if (gap_count == 0) gap_count = 1;

    const size_t note_cap = 512U;
    char *note = (char *)orb_net_malloc(note_cap);
    if (!note) return;

    int pos = snprintf(note, note_cap,
                       "\n\n## 录音遗漏标记\n\n"
                       "- 录音缓冲超限或网络中断，累计遗漏 %.1f 秒语音（%u 次，%u 段），对应时段内容可能不完整。\n",
                       drop_sec, (unsigned)gap_count, (unsigned)drop_frames);
    if (pos < 0) {
        orb_net_free(note);
        return;
    }
    if ((size_t)pos < note_cap && gap_stored > 0) {
        int n = snprintf(note + pos, note_cap - (size_t)pos, "- 遗漏时段：");
        if (n > 0) pos += n;
        for (size_t i = 0; i < gap_stored && (size_t)pos + 24 < note_cap; i++) {
            uint32_t s_total = gaps[i].start_rel_ms / 1000U;
            uint32_t g_ms = (uint32_t)(((uint64_t)gaps[i].dropped_bytes * 1000ULL + 16000ULL) / 32000ULL);
            double g_sec = (double)(g_ms ? g_ms : 1U) / 1000.0;
            if (g_sec < 0.1) g_sec = 0.1;
            n = snprintf(note + pos, note_cap - (size_t)pos,
                         "%s%02u:%02u（%.1f 秒）",
                         i > 0 ? "、" : "",
                         (unsigned)(s_total / 60U),
                         (unsigned)(s_total % 60U),
                         g_sec);
            if (n > 0) pos += n;
        }
        if ((size_t)pos + 2 < note_cap) {
            note[pos++] = '\n';
            note[pos] = '\0';
        }
    }

    size_t add = strlen(note);
    if (md->len + add + 1 > md->cap) {
        size_t ncap = md->len + add + 1;
        char *nb = (char *)orb_net_realloc(md->buf, ncap);
        if (!nb) {
            orb_net_free(note);
            return;
        }
        md->buf = nb;
        md->cap = ncap;
    }
    memcpy(md->buf + md->len, note, add + 1);
    md->len += add;
    orb_net_free(note);
}

static svc_asr_rt_t *open_asr_session(const char *api_key)
{
    /* Never let svc_asr_rt_start() fall back to NVS orb_net_get_api_key() on PSRAM stack */
    if (!api_key || api_key[0] == '\0') return NULL;
    static const char *k_keyterms[] = {"Orb Badge", "ESP32-S3", "PCM", "Markdown", "MOSS"};
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.api_key            = api_key;
    cfg.keyterms           = k_keyterms;
    cfg.keyterm_count      = sizeof(k_keyterms) / sizeof(k_keyterms[0]);
    cfg.connect_timeout_ms = 10000;
    cfg.cbs.on_ready       = on_asr_ready;
    cfg.cbs.on_segment     = on_asr_segment;
    cfg.cbs.on_completed   = on_asr_completed;
    cfg.cbs.on_error       = on_asr_error;
    cfg.cbs.on_closed      = on_asr_closed;
    cfg.cbs.on_audio_drop  = on_asr_audio_drop;
    cfg.user_data          = &s_mtg;
    return svc_asr_rt_start(&cfg);
}

/* Runs on PSRAM-stack worker: NEVER call orb_net_get_status() (touches NVS)!
 * Base URL is cached on Internal-SRAM threads (orb_net_evt / LVGL meeting_live_start). */
static void build_note_url(const char *note_id, char *out, size_t out_cap)
{
    char base[128] = {0};
    lock_cmd();
    snprintf(base, sizeof(base), "%s", s_mtg.base_url);
    unlock_cmd();

    if (base[0] == '\0') {
        snprintf(base, sizeof(base), "http://192.168.4.1");
    }
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') {
        base[--blen] = '\0';
    }
    snprintf(out, out_cap, "%s/notes/%s", base, note_id);
}

static void mtg_release_session_buffers(void)
{
    lock_uplink();
    uint8_t *ring = s_mtg.uplink_ring;
    s_mtg.uplink_ring           = NULL;
    s_mtg.uplink_head           = 0;
    s_mtg.uplink_tail           = 0;
    s_mtg.uplink_count          = 0;
    s_mtg.uplink_head_seq       = 0;
    s_mtg.uplink_pending_drop_b = 0;
    unlock_uplink();
    orb_net_free(ring);

    lock_data();
    mtg_seg_track_t *segs = s_mtg.segs;
    char *tr = s_mtg.transcript;
    s_mtg.segs            = NULL;
    s_mtg.seg_track_count = 0;
    s_mtg.transcript      = NULL;
    s_mtg.transcript_len  = 0;
    s_mtg.transcript_cap  = 0;
    unlock_data();
    orb_net_free(segs);
    orb_net_free(tr);
}

static __attribute__((noinline)) void worker_abort_recording(void)
{
    atomic_store(&s_mtg.aborting, true);
    atomic_store(&s_mtg.recording, false);
    s_mtg.reconnecting = false;
    if (s_mtg.mic_started) {
        orb_audio_mic_stop();
        s_mtg.mic_started = false;
    }
    if (s_mtg.rt_ps_held) {
        orb_net_set_realtime_ps(false);
        s_mtg.rt_ps_held = false;
    }
    uplink_clear();
    if (s_mtg.asr) {
        svc_asr_rt_destroy(s_mtg.asr);
        s_mtg.asr = NULL;
    }
    mtg_release_session_buffers();
    atomic_store(&s_mtg.aborting, false);
}

static __attribute__((noinline)) void worker_start_recording(uint32_t gen, const char *api_key)
{
    worker_abort_recording();

    if (!api_key || api_key[0] == '\0') {
        MTG_LOGW("MOSS API key missing");
        post_error(gen, "未配置 API Key", false);
        return;
    }

    if (!s_mtg.uplink_ring) {
        s_mtg.uplink_ring = (uint8_t *)orb_net_malloc(MTG_UPLINK_RING_BYTES);
    }
    if (!s_mtg.segs) {
        s_mtg.segs = (mtg_seg_track_t *)orb_net_calloc(MTG_MAX_TRACKED_SEGS, sizeof(mtg_seg_track_t));
    }
    if (!s_mtg.uplink_ring || !s_mtg.segs) {
        mtg_release_session_buffers();
        post_error(gen, "内存不足", false);
        return;
    }

    lock_data();
    memset(s_mtg.segs, 0, MTG_MAX_TRACKED_SEGS * sizeof(mtg_seg_track_t));
    s_mtg.seg_track_count     = 0;
    s_mtg.transcript_len      = 0;
    if (s_mtg.transcript) s_mtg.transcript[0] = '\0';
    s_mtg.speakers_csv[0]     = '\0';
    s_mtg.dropped_audio_bytes = 0;
    s_mtg.dropped_audio_frames = 0;
    s_mtg.drop_gap_count      = 0;
    s_mtg.last_drop_record_ms = 0;
    s_mtg.drop_gap_stored     = 0;
    s_mtg.last_ui_drop_tenths = 0;
    memset(s_mtg.drop_gaps, 0, sizeof(s_mtg.drop_gaps));
    unlock_data();

    lock_cmd();
    memset(&s_mtg.stats, 0, sizeof(s_mtg.stats));
    s_mtg.stats.ui_state = ORB_MEETING_STATE_RECORDING;
    unlock_cmd();

    atomic_store(&s_mtg.active_gen, gen);
    atomic_store(&s_mtg.asr_epoch, 0u);
    atomic_store(&s_mtg.asr_dropped, false);
    s_mtg.reconnecting  = false;
    s_mtg.session_t0_ms = orb_net_now_ms();
    uplink_clear();

    /* Switch Wi-Fi to WIFI_PS_NONE BEFORE opening ASR TLS/WS so the initial handshake
     * avoids DTIM modem sleep latency; released on any start failure, stop, or abort. */
    if (!s_mtg.rt_ps_held) {
        orb_net_set_realtime_ps(true);
        s_mtg.rt_ps_held = true;
    }

    s_mtg.asr = open_asr_session(api_key);
    if (!s_mtg.asr) {
        if (s_mtg.rt_ps_held) {
            orb_net_set_realtime_ps(false);
            s_mtg.rt_ps_held = false;
        }
        mtg_release_session_buffers();
        post_error(gen, "转写建连失败", false);
        return;
    }

    atomic_store(&s_mtg.recording, true);
    orb_audio_mic_cfg_t mcfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    mcfg.enable_aec = false;
    mcfg.enable_ns  = true;
    mcfg.enable_vad = true;
    if (orb_audio_mic_start(&mcfg, meeting_mic_cb, &s_mtg)) {
        s_mtg.mic_started = true;
    } else {
        MTG_LOGW("orb_audio_mic_start failed");
    }

    MTG_LOGI("t=+0ms recording started (gen=%u, mic=%d)", (unsigned)gen, s_mtg.mic_started ? 1 : 0);
}

static __attribute__((noinline)) void mtg_finish_asr_session(uint8_t *tail_buf, size_t tail_cap)
{
    if (!s_mtg.asr) {
        mtg_account_remaining_ring_as_dropped();
        uplink_clear();
        return;
    }

    /* If stop arrived during initial/reconnect handshake, wait briefly for session.created
     * so audio already buffered in uplink_ring can flush cleanly without false gap reporting. */
    if (!svc_asr_rt_is_ready(s_mtg.asr) &&
        !svc_asr_rt_is_closed(s_mtg.asr) &&
        !svc_asr_rt_is_completed(s_mtg.asr)) {
        uint64_t hs_deadline = orb_net_now_ms() + MTG_STOP_HANDSHAKE_WAIT_MS;
        while (!svc_asr_rt_is_ready(s_mtg.asr) &&
               !svc_asr_rt_is_closed(s_mtg.asr) &&
               !svc_asr_rt_is_completed(s_mtg.asr) &&
               !atomic_load(&s_mtg.persist_barrier) &&
               orb_net_now_ms() < hs_deadline) {
            orb_net_sleep_ms(20);
        }
    }

    if (svc_asr_rt_is_ready(s_mtg.asr)) {
        /* 1. Flush remaining buffered mic audio with peek+consume so QUEUE_FULL never drops tail */
        uint64_t flush_deadline = orb_net_now_ms() + MTG_STOP_FLUSH_DEADLINE_MS;
        while (!atomic_load(&s_mtg.persist_barrier)) {
            uint64_t peek_seq = 0;
            size_t got = uplink_peek(tail_buf, tail_cap, &peek_seq);
            if (got == 0) break;
            int frc = ORB_NET_OK;
            while ((frc = svc_asr_rt_feed_pcm(s_mtg.asr, tail_buf, got)) == ORB_NET_ERR_QUEUE_FULL &&
                   !svc_asr_rt_is_closed(s_mtg.asr) &&
                   !atomic_load(&s_mtg.persist_barrier) &&
                   orb_net_now_ms() < flush_deadline) {
                orb_net_sleep_ms(20);
            }
            if (frc != ORB_NET_OK) {
                MTG_LOGW("t=+%ums tail PCM flush failed (rc=%d)", rel_ms(), frc);
                break;
            }
            uplink_consume(peek_seq, got);
        }
        mtg_account_remaining_ring_as_dropped();

        /* 2. Send session.stop and confirm actual wire write (distinguishing ENQUEUED vs SENT).
         *    With lossless_audio_tx enabled on ASR WS, session.stop is strictly ordered behind
         *    all queued tail audio frames on wire; abort promptly on disconnect/drop instead of
         *    hanging 10s waiting for session.completed. */
        MTG_LOGI("t=+%ums sending session.stop (no event_id)", rel_ms());
        uint64_t stop_deadline = orb_net_now_ms() + MTG_STOP_CONFIRM_DEADLINE_MS;
        uint32_t wire_retries = 0;
        bool stop_wire_confirmed = false;

        while (!atomic_load(&s_mtg.persist_barrier) && orb_net_now_ms() < stop_deadline) {
            if (svc_asr_rt_is_completed(s_mtg.asr)) {
                stop_wire_confirmed = true;
                break;
            }
            svc_asr_stop_state_t sst = svc_asr_rt_stop_state(s_mtg.asr);
            if (sst == SVC_ASR_STOP_SENT) {
                stop_wire_confirmed = true;
                break;
            }
            if (sst == SVC_ASR_STOP_ENQUEUED) {
                if (svc_asr_rt_is_closed(s_mtg.asr)) {
                    MTG_LOGW("t=+%ums WS closed while session.stop queued -> abort wait", rel_ms());
                    break;
                }
                orb_net_sleep_ms(20);
                continue;
            }
            if (svc_asr_rt_is_closed(s_mtg.asr) || !svc_asr_rt_is_ready(s_mtg.asr)) {
                MTG_LOGW("t=+%ums WS disconnected before session.stop confirmed -> abort wait", rel_ms());
                break;
            }
            if (sst == SVC_ASR_STOP_FAILED) {
                if (wire_retries >= MTG_STOP_MAX_WIRE_RETRIES) {
                    MTG_LOGW("t=+%ums session.stop wire write failed after %u retries -> treat as disconnect",
                             rel_ms(), (unsigned)wire_retries);
                    break;
                }
                wire_retries++;
                MTG_LOGW("t=+%ums session.stop wire write failed, retrying (%u/%u)",
                         rel_ms(), (unsigned)wire_retries, (unsigned)MTG_STOP_MAX_WIRE_RETRIES);
            }

            int src = svc_asr_rt_stop(s_mtg.asr);
            if (src == ORB_NET_OK) {
                if (svc_asr_rt_stop_state(s_mtg.asr) == SVC_ASR_STOP_SENT ||
                    svc_asr_rt_is_completed(s_mtg.asr)) {
                    stop_wire_confirmed = true;
                    break;
                }
                orb_net_sleep_ms(20);
                continue;
            }
            if (src == ORB_NET_ERR_QUEUE_FULL) {
                orb_net_sleep_ms(20);
                continue;
            }
            if (src == ORB_NET_ERR_CLOSED || svc_asr_rt_is_closed(s_mtg.asr) ||
                !svc_asr_rt_is_ready(s_mtg.asr)) {
                MTG_LOGW("t=+%ums session.stop aborted on closed WS (rc=%d)", rel_ms(), src);
                break;
            }
            orb_net_sleep_ms(20);
        }

        /* 3. Only wait for session.completed after wire write confirmation, exiting early on close */
        if (stop_wire_confirmed) {
            uint64_t wait_end = orb_net_now_ms() + 10000;
            while (!svc_asr_rt_is_completed(s_mtg.asr) &&
                   !svc_asr_rt_is_closed(s_mtg.asr) &&
                   orb_net_now_ms() < wait_end) {
                orb_net_sleep_ms(30);
            }
            if (svc_asr_rt_is_completed(s_mtg.asr)) {
                orb_net_sleep_ms(120);
            } else {
                MTG_LOGW("t=+%ums stopped waiting for session.completed (closed=%d)",
                         rel_ms(), svc_asr_rt_is_closed(s_mtg.asr) ? 1 : 0);
            }
        } else {
            MTG_LOGW("t=+%ums session.stop not confirmed on wire; skipping session.completed wait", rel_ms());
        }
    } else {
        mtg_account_remaining_ring_as_dropped();
    }

    svc_asr_rt_destroy(s_mtg.asr);
    s_mtg.asr = NULL;
    uplink_clear();
}

typedef struct {
    uint8_t         tail_buf[MTG_FEED_CHUNK_BYTES];
    char            speakers_copy[128];
    svc_llm_stats_t lst;
} worker_stop_scratch_t;

static __attribute__((noinline)) void worker_stop_and_summarize(
    uint32_t gen, uint32_t persist_epoch,
    const char *api_key,
    const char *time_str, const char *note_id)
{
    atomic_store(&s_mtg.recording, false);
    s_mtg.reconnecting = false;

    if (s_mtg.mic_started) {
        orb_audio_mic_stop();
        s_mtg.mic_started = false;
    }

    if (atomic_load(&s_mtg.persist_barrier) ||
        atomic_load(&s_mtg.persist_epoch) != persist_epoch) {
        worker_abort_recording();
        return;
    }

    worker_stop_scratch_t *sc = (worker_stop_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        worker_abort_recording();
        post_error(gen, "内存不足", false);
        return;
    }

    /* Flush remaining buffered mic audio and gracefully finish ASR */
    mtg_finish_asr_session(sc->tail_buf, sizeof(sc->tail_buf));
    if (s_mtg.rt_ps_held) {
        orb_net_set_realtime_ps(false);
        s_mtg.rt_ps_held = false;
    }

    /* Collect any unfinalized partial segments as fallback so text is never lost */
    lock_data();
    if (s_mtg.segs) {
        for (size_t i = 0; i < s_mtg.seg_track_count; i++) {
            if (s_mtg.segs[i].used && !s_mtg.segs[i].finalized && s_mtg.segs[i].last_text[0]) {
                transcript_append_locked(s_mtg.segs[i].last_speaker,
                                         s_mtg.segs[i].start_s,
                                         s_mtg.segs[i].end_s,
                                         s_mtg.segs[i].last_text);
                s_mtg.segs[i].finalized = true;
            }
        }
    }

    char *transcript_copy = NULL;
    if (s_mtg.transcript && s_mtg.transcript_len > 0) {
        transcript_copy = (char *)orb_net_malloc(s_mtg.transcript_len + 1);
        if (transcript_copy) {
            memcpy(transcript_copy, s_mtg.transcript, s_mtg.transcript_len + 1);
        }
    }
    snprintf(sc->speakers_copy, sizeof(sc->speakers_copy), "%s",
             s_mtg.speakers_csv[0] ? s_mtg.speakers_csv : "S01");
    unlock_data();

    /* Free recording buffers now that transcript_copy is detached */
    mtg_release_session_buffers();

    lock_cmd();
    snprintf(s_mtg.stats.speakers, sizeof(s_mtg.stats.speakers), "%s", sc->speakers_copy);
    unlock_cmd();

    md_buf_t md = {0};
    if (transcript_copy && transcript_copy[0] != '\0' && api_key && api_key[0] != '\0') {
        svc_llm_config_t lcfg;
        memset(&lcfg, 0, sizeof(lcfg));
        lcfg.api_key            = api_key;
        lcfg.reasoning_effort   = "low";
        lcfg.max_tokens         = 4096;
        lcfg.connect_timeout_ms = 10000;
        lcfg.chunk_timeout_ms   = 30000;
        lcfg.total_timeout_ms   = 120000;

        MTG_LOGI("t=+%ums calling Nex-N2.6 summarize (transcript=%zu B, speakers=%s)",
                 rel_ms(), strlen(transcript_copy), sc->speakers_copy);
        int rc = svc_llm_summarize_meeting(&lcfg, time_str, sc->speakers_copy,
                                           transcript_copy, llm_md_chunk_cb, &md, &sc->lst);
        MTG_LOGI("t=+%ums Nex-N2.6 done rc=%d http=%d elapsed=%ums ttft_content=%ums content=%zuB reasoning=%zuB tokens=%d/%d/%d model=%s",
                 rel_ms(), rc, sc->lst.http_status, sc->lst.elapsed_ms, sc->lst.ttft_content_ms,
                 sc->lst.content_chars, sc->lst.reasoning_chars,
                 sc->lst.prompt_tokens, sc->lst.completion_tokens, sc->lst.total_tokens,
                 sc->lst.model_used);
        lock_cmd();
        s_mtg.stats.llm_elapsed_ms      = sc->lst.elapsed_ms;
        s_mtg.stats.llm_ttft_content_ms = sc->lst.ttft_content_ms;
        unlock_cmd();
    }

    /* Fallback Markdown if transcript was empty or LLM failed */
    if (!md.buf || md.len == 0) {
        orb_net_free(md.buf);
        md.buf = NULL;
        md.cap = 0;
        md.len = 0;
        const char *tr = (transcript_copy && transcript_copy[0]) ? transcript_copy : "（未检测到有效语音内容）";
        size_t need = strlen(tr) + strlen(note_id) + strlen(time_str) + strlen(sc->speakers_copy) + 256;
        md.buf = (char *)orb_net_malloc(need);
        if (md.buf) {
            md.cap = need;
            int n = snprintf(md.buf, need,
                             "# 会议记录（%s）\n\n"
                             "## 基本信息\n\n"
                             "- 会议时间：%s\n"
                             "- 参会人：%s\n\n"
                             "## 会议要点\n\n"
                             "- 已保存原始语音转写逐字稿\n\n"
                             "## 逐字稿\n\n%s\n",
                             note_id, time_str, sc->speakers_copy, tr);
            md.len = (n > 0) ? ((size_t)n < need ? (size_t)n : need - 1) : 0;
        }
    }
    orb_net_free(transcript_copy);
    orb_net_free(sc);

    /* Always mark any real uplink buffer-limit audio drops in the generated Markdown summary */
    append_summary_gap_notice(&md);

    if (atomic_load(&s_mtg.persist_barrier) ||
        atomic_load(&s_mtg.persist_epoch) != persist_epoch) {
        MTG_LOGI("discarding completed summary due to persist barrier/epoch change");
        orb_net_free(md.buf);
        return;
    }

    mtg_ui_msg_t *msg = (mtg_ui_msg_t *)orb_net_calloc(1, sizeof(mtg_ui_msg_t));
    if (!msg) {
        orb_net_free(md.buf);
        return;
    }
    msg->type          = MTG_UI_SAVE_AND_SUMMARY;
    msg->gen           = gen;
    msg->persist_epoch = persist_epoch;
    msg->md_data       = md.buf;
    msg->md_len        = md.len;
    snprintf(msg->note_id, sizeof(msg->note_id), "%s", note_id);
    extract_title_and_bullets(md.buf, msg->title, sizeof(msg->title),
                              msg->bullets, &msg->bullet_count);
    build_note_url(note_id, msg->url, sizeof(msg->url));

    MTG_LOGI("t=+%ums summary ready title=\"%s\" bullets=%zu url=%s",
             rel_ms(), msg->title, msg->bullet_count, msg->url);

    if (!orb_live_async_call(mtg_ui_async_cb, msg)) {
        orb_net_free(msg->md_data);
        orb_net_free(msg);
    }
}

static __attribute__((noinline)) void mtg_drain_recording_uplink(uint8_t *pcm_buf, size_t pcm_cap)
{
    if (s_mtg.asr && svc_asr_rt_is_ready(s_mtg.asr)) {
        /* Drain 50 ms PCM frames into ASR WebSocket; advance ring head ONLY after
         * svc_asr_rt_feed_pcm() accepts the frame so transient QUEUE_FULL never loses audio. */
        int burst = 0;
        while (burst < 4) {
            uint64_t peek_seq = 0;
            size_t got = uplink_peek(pcm_buf, pcm_cap, &peek_seq);
            if (got == 0) break;
            int frc = svc_asr_rt_feed_pcm(s_mtg.asr, pcm_buf, got);
            if (frc == ORB_NET_ERR_QUEUE_FULL) {
                /* Transient WS audio backpressure: preserve frame at ring head for next cycle */
                break;
            }
            if (frc != ORB_NET_OK) {
                atomic_store(&s_mtg.asr_dropped, true);
                break;
            }
            uplink_consume(peek_seq, got);
            burst++;
        }
    }
    /* Account any genuine ring-buffer limit overflows after consuming sent bytes */
    mtg_account_pending_drops(false);
}

typedef struct {
    uint8_t pcm_buf[MTG_FEED_CHUNK_BYTES];
    char    cur_key[256];
    char    cur_time[40];
    char    cur_note_id[64];
} mtg_worker_scratch_t;

static __attribute__((noinline)) void mtg_worker_loop(void)
{
    mtg_worker_scratch_t *ws = (mtg_worker_scratch_t *)orb_net_calloc(1, sizeof(*ws));
    if (!ws) {
        MTG_LOGW("failed to allocate worker scratch in PSRAM");
        return;
    }
    uint32_t cur_persist_epoch = 0;

    while (true) {
        bool do_shutdown     = false;
        bool do_start        = false;
        bool do_stop         = false;
        bool do_stop_has_key = false;
        bool do_abort        = false;
        uint32_t gen         = 0;

        lock_cmd();
        do_shutdown     = s_mtg.shutdown_req;
        do_start        = s_mtg.start_req;
        do_stop         = s_mtg.stop_req;
        do_stop_has_key = s_mtg.stop_has_key;
        do_abort        = s_mtg.abort_req;
        gen             = s_mtg.session_gen;
        if (do_start) {
            cur_persist_epoch = s_mtg.cmd_persist_epoch;
            snprintf(ws->cur_key, sizeof(ws->cur_key), "%s", s_mtg.api_key);
            snprintf(ws->cur_time, sizeof(ws->cur_time), "%s", s_mtg.meeting_time_str);
            snprintf(ws->cur_note_id, sizeof(ws->cur_note_id), "%s", s_mtg.note_id);
        }
        s_mtg.start_req = false;
        s_mtg.stop_req  = false;
        s_mtg.abort_req = false;
        unlock_cmd();

        if (do_shutdown) {
            worker_abort_recording();
            mtg_secure_zero(ws->cur_key, sizeof(ws->cur_key));
            break;
        }
        if (do_abort) {
            worker_abort_recording();
            mtg_secure_zero(ws->cur_key, sizeof(ws->cur_key));
            continue;
        }
        if (do_start) {
            worker_start_recording(gen, ws->cur_key);
        }
        if (do_stop) {
            bool summarized = false;
            if (atomic_load(&s_mtg.recording) || s_mtg.asr) {
                /* Key presence was checked on LVGL Internal-SRAM stack inside meeting_live_stop() */
                if (!atomic_load(&s_mtg.persist_barrier) &&
                    atomic_load(&s_mtg.persist_epoch) == cur_persist_epoch &&
                    ws->cur_key[0] != '\0' && do_stop_has_key) {
                    worker_stop_and_summarize(gen, cur_persist_epoch,
                                              ws->cur_key, ws->cur_time, ws->cur_note_id);
                    summarized = true;
                } else {
                    worker_abort_recording();
                }
            }
            if (!summarized && !atomic_load(&s_mtg.persist_barrier)) {
                post_state(gen, ORB_MEETING_STATE_IDLE);
            }
            mtg_secure_zero(ws->cur_key, sizeof(ws->cur_key));
        }

        if (atomic_load(&s_mtg.recording)) {
            uint64_t now = orb_net_now_ms();

            /* Handle unexpected WS drop -> reconnect up to 30s with segment offset */
            if (atomic_exchange(&s_mtg.asr_dropped, false)) {
                if (s_mtg.asr) {
                    svc_asr_rt_destroy(s_mtg.asr);
                    s_mtg.asr = NULL;
                }
                if (!s_mtg.reconnecting) {
                    s_mtg.reconnecting      = true;
                    s_mtg.reconn_start_ms   = now;
                    s_mtg.reconn_backoff_ms = 1000;
                    s_mtg.reconn_next_ms    = now + s_mtg.reconn_backoff_ms;
                    post_error(atomic_load(&s_mtg.active_gen), "网络已断开", true);
                } else {
                    s_mtg.reconn_next_ms = now + s_mtg.reconn_backoff_ms;
                    if (s_mtg.reconn_backoff_ms < 8000) s_mtg.reconn_backoff_ms *= 2;
                }
            }

            if (s_mtg.reconnecting) {
                if (now - s_mtg.reconn_start_ms >= MTG_RECONNECT_MAX_MS) {
                    MTG_LOGW("t=+%ums reconnect exceeded 30s -> ERROR", rel_ms());
                    worker_abort_recording();
                    post_error(atomic_load(&s_mtg.active_gen), "网络未恢复", false);
                } else if (!s_mtg.asr && now >= s_mtg.reconn_next_ms) {
                    uint32_t next_ep = atomic_fetch_add(&s_mtg.asr_epoch, 1u) + 1u;
                    MTG_LOGI("t=+%ums reconnecting ASR (epoch=%u)", rel_ms(), (unsigned)next_ep);
                    s_mtg.asr = open_asr_session(ws->cur_key);
                    if (!s_mtg.asr) {
                        s_mtg.reconn_next_ms = now + s_mtg.reconn_backoff_ms;
                        if (s_mtg.reconn_backoff_ms < 8000) s_mtg.reconn_backoff_ms *= 2;
                    }
                }
                mtg_account_pending_drops(false);
            } else {
                mtg_drain_recording_uplink(ws->pcm_buf, sizeof(ws->pcm_buf));
            }

            if (now - s_mtg.last_mic_push_ms >= 60) {
                s_mtg.last_mic_push_ms = now;
                post_mic_level(atomic_load(&s_mtg.active_gen), orb_live_rms_to_level(orb_audio_mic_get_rms()));
            }

            wait_worker_ms(20);
        } else {
            wait_worker_ms(100);
        }
    }

    mtg_secure_zero(ws, sizeof(*ws));
    orb_net_free(ws);
}

#ifdef ESP_PLATFORM
static void mtg_worker_task_fn(void *arg)
{
    (void)arg;
    mtg_worker_loop();
    vTaskSuspend(NULL);
}
#else
static void *mtg_worker_thread_fn(void *arg)
{
    (void)arg;
    mtg_worker_loop();
    return NULL;
}
#endif

static bool ensure_worker_started(void)
{
    if (s_mtg.worker_started) return true;

#ifdef ESP_PLATFORM
    if (!s_mtg.cmd_mu)    s_mtg.cmd_mu    = xSemaphoreCreateMutex();
    if (!s_mtg.uplink_mu) s_mtg.uplink_mu = xSemaphoreCreateMutex();
    if (!s_mtg.data_mu)   s_mtg.data_mu   = xSemaphoreCreateMutex();
    if (!s_mtg.wake_sem)  s_mtg.wake_sem  = xSemaphoreCreateBinary();
    if (!s_mtg.cmd_mu || !s_mtg.uplink_mu || !s_mtg.data_mu || !s_mtg.wake_sem) {
        return false;
    }

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        mtg_worker_task_fn, "orb_meeting_live",
        MTG_WORKER_STACK_BYTES, NULL,
        MTG_WORKER_PRIO, &s_mtg.worker_task,
        MTG_WORKER_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(
            mtg_worker_task_fn, "orb_meeting_live",
            MTG_WORKER_STACK_BYTES, NULL,
            MTG_WORKER_PRIO, &s_mtg.worker_task,
            MTG_WORKER_CORE
        );
    }
    if (ok != pdPASS) return false;
#else
    if (!s_mtg.sync_inited) {
        pthread_mutex_init(&s_mtg.cmd_mu, NULL);
        pthread_mutex_init(&s_mtg.uplink_mu, NULL);
        pthread_mutex_init(&s_mtg.data_mu, NULL);
        pthread_cond_init(&s_mtg.wake_cv, NULL);
        s_mtg.sync_inited = true;
    }
    s_mtg.shutdown_req = false;
    if (pthread_create(&s_mtg.worker_thread, NULL, mtg_worker_thread_fn, NULL) != 0) {
        return false;
    }
#endif
    s_mtg.worker_started = true;
    return true;
}

/* ---- orb_meeting_backend_t Vtable (LVGL Thread) ---- */

typedef struct {
    char             key_buf[256];
    char             tbuf[40];
    char             idbuf[64];
    orb_net_status_t net_st;
} meeting_start_scratch_t;

static void meeting_live_start(void *ctx)
{
    (void)ctx;
    if (atomic_load(&s_mtg.persist_barrier)) {
        return;
    }

    meeting_start_scratch_t *sc = (meeting_start_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        orb_meeting_push_error("内存不足", false);
        return;
    }

    /* Pre-read API key, Wi-Fi status, and wall clock on LVGL thread (internal SRAM stack) */
    bool has_key = orb_net_get_api_key(sc->key_buf, sizeof(sc->key_buf)) && sc->key_buf[0] != '\0';
    if (!has_key) {
        MTG_LOGW("MOSS API key missing");
        mtg_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        orb_meeting_push_error("未配置 API Key", false);
        return;
    }

    orb_net_get_status(&sc->net_st);
    if (sc->net_st.state != ORB_WIFI_CONNECTED) {
        MTG_LOGW("Wi-Fi not connected (state=%d)", (int)sc->net_st.state);
        mtg_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        orb_meeting_push_error("未连接 Wi-Fi", false);
        return;
    }

    if (!ensure_worker_started()) {
        mtg_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        orb_meeting_push_error("无法启动转写任务", false);
        return;
    }

    orb_wall_time_t wt;
    if (orb_platform_wall_time(&wt) && wt.valid) {
        snprintf(sc->tbuf, sizeof(sc->tbuf), "%04d-%02d-%02d %02d:%02d",
                 wt.year, wt.month, wt.day, wt.hour, wt.minute);
        snprintf(sc->idbuf, sizeof(sc->idbuf), "%04d%02d%02d-%02d%02d%02d",
                 wt.year, wt.month, wt.day, wt.hour, wt.minute, wt.second);
    } else {
        uint32_t up = orb_platform_uptime_ms();
        snprintf(sc->tbuf, sizeof(sc->tbuf), "本次会议");
        snprintf(sc->idbuf, sizeof(sc->idbuf), "note-%u", (unsigned)up);
    }

    lock_cmd();
    if (s_mtg.base_url[0] == '\0' && sc->net_st.ip[0] != '\0') {
        snprintf(s_mtg.base_url, sizeof(s_mtg.base_url), "http://%s", sc->net_st.ip);
    }
    s_mtg.session_gen++;
    s_mtg.cmd_persist_epoch = atomic_load(&s_mtg.persist_epoch);
    snprintf(s_mtg.api_key, sizeof(s_mtg.api_key), "%s", sc->key_buf);
    snprintf(s_mtg.meeting_time_str, sizeof(s_mtg.meeting_time_str), "%s", sc->tbuf);
    snprintf(s_mtg.note_id, sizeof(s_mtg.note_id), "%s", sc->idbuf);
    s_mtg.stop_req     = false;
    s_mtg.stop_has_key = true;
    s_mtg.abort_req    = false;
    s_mtg.start_req    = true;
    wake_worker();
    unlock_cmd();

    mtg_secure_zero(sc, sizeof(*sc));
    orb_net_free(sc);
    orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
}

static void meeting_live_stop(void *ctx)
{
    (void)ctx;
    if (!s_mtg.worker_started) return;

    /* Check NVS key presence here on LVGL Internal-SRAM stack (never on PSRAM worker) */
    bool has_key = orb_net_has_api_key();

    lock_cmd();
    s_mtg.start_req    = false;
    s_mtg.stop_has_key = has_key;
    s_mtg.stop_req     = true;
    s_mtg.stats.ui_state = ORB_MEETING_STATE_GENERATING;
    wake_worker();
    unlock_cmd();

    orb_meeting_push_state(ORB_MEETING_STATE_GENERATING);
}

void orb_meeting_live_abort(void)
{
    if (!s_mtg.worker_started) return;
    lock_cmd();
    s_mtg.session_gen++;
    s_mtg.start_req    = false;
    s_mtg.stop_req     = false;
    s_mtg.stop_has_key = false;
    s_mtg.abort_req    = true;
    mtg_secure_zero(s_mtg.api_key, sizeof(s_mtg.api_key));
    wake_worker();
    unlock_cmd();
}

static void meeting_live_abort_cb(void *ctx)
{
    (void)ctx;
    orb_meeting_live_abort();
}

static const orb_meeting_backend_t s_meeting_live_backend = {
    .start = meeting_live_start,
    .stop  = meeting_live_stop,
    .abort = meeting_live_abort_cb,
    .ctx   = NULL,
};

const orb_meeting_backend_t *orb_meeting_live_backend(void)
{
    return &s_meeting_live_backend;
}

void orb_meeting_live_set_base_url(const char *base_url)
{
    if (s_mtg.worker_started) lock_cmd();
    snprintf(s_mtg.base_url, sizeof(s_mtg.base_url), "%s", base_url ? base_url : "");
    if (s_mtg.worker_started) unlock_cmd();
}

void orb_meeting_live_get_stats(orb_meeting_live_stats_t *out)
{
    if (!out) return;
    if (!s_mtg.worker_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_cmd();
    *out = s_mtg.stats;
    unlock_cmd();
}

void orb_meeting_live_shutdown(void)
{
    if (!s_mtg.worker_started) return;
#ifndef ESP_PLATFORM
    lock_cmd();
    s_mtg.session_gen++;
    s_mtg.shutdown_req = true;
    wake_worker();
    unlock_cmd();

    pthread_join(s_mtg.worker_thread, NULL);
    s_mtg.worker_started = false;

    orb_net_free(s_mtg.uplink_ring);
    orb_net_free(s_mtg.segs);
    orb_net_free(s_mtg.transcript);
    s_mtg.uplink_ring = NULL;
    s_mtg.segs        = NULL;
    s_mtg.transcript  = NULL;
#else
    lock_cmd();
    s_mtg.session_gen++;
    s_mtg.start_req = false;
    s_mtg.stop_req  = false;
    s_mtg.abort_req = true;
    memset(s_mtg.api_key, 0, sizeof(s_mtg.api_key));
    wake_worker();
    unlock_cmd();
#endif
}

#ifdef ORB_MEETING_LIVE_TESTING
void orb_meeting_live_test_reset(void)
{
    if (!s_mtg.sync_inited) {
        pthread_mutex_init(&s_mtg.cmd_mu, NULL);
        pthread_mutex_init(&s_mtg.uplink_mu, NULL);
        pthread_mutex_init(&s_mtg.data_mu, NULL);
        pthread_cond_init(&s_mtg.wake_cv, NULL);
        s_mtg.sync_inited = true;
    }
    worker_abort_recording();
    orb_net_free(s_mtg.uplink_ring);
    orb_net_free(s_mtg.segs);
    orb_net_free(s_mtg.transcript);
    s_mtg.uplink_ring = NULL;
    s_mtg.segs = NULL;
    s_mtg.transcript = NULL;
    s_mtg.transcript_len = 0;
    s_mtg.transcript_cap = 0;
    s_mtg.seg_track_count = 0;
    s_mtg.speakers_csv[0] = '\0';
    s_mtg.session_gen = 1;
    atomic_store(&s_mtg.active_gen, 1u);
    atomic_store(&s_mtg.asr_epoch, 0u);
    atomic_store(&s_mtg.asr_dropped, false);
    s_mtg.reconnecting = false;
    s_mtg.dropped_audio_bytes = 0;
    s_mtg.dropped_audio_frames = 0;
    s_mtg.drop_gap_count = 0;
    s_mtg.last_drop_record_ms = 0;
    s_mtg.drop_gap_stored = 0;
    s_mtg.last_ui_drop_tenths = 0;
    memset(s_mtg.drop_gaps, 0, sizeof(s_mtg.drop_gaps));
    memset(&s_mtg.stats, 0, sizeof(s_mtg.stats));
    atomic_store(&s_mtg.persist_barrier, false);
    atomic_store(&s_mtg.persist_epoch, 0u);
}

void orb_meeting_live_test_start_recording(const char *api_key)
{
    worker_start_recording(1, api_key);
}

void orb_meeting_live_test_push_mic_pcm(const int16_t *pcm, size_t samples)
{
    orb_audio_mic_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.pcm = pcm;
    frame.samples = samples;
    meeting_mic_cb(&frame, &s_mtg);
}

void orb_meeting_live_test_drain_once(void)
{
    uint8_t *pcm_buf = (uint8_t *)orb_net_malloc(MTG_FEED_CHUNK_BYTES);
    if (!pcm_buf) return;
    mtg_drain_recording_uplink(pcm_buf, MTG_FEED_CHUNK_BYTES);
    orb_net_free(pcm_buf);
}

void orb_meeting_live_test_stop_and_summarize(const char *api_key,
                                              const char *time_str,
                                              const char *note_id)
{
    worker_stop_and_summarize(1, atomic_load(&s_mtg.persist_epoch), api_key, time_str, note_id);
}

bool orb_meeting_live_test_asr_dropped(void)
{
    return atomic_load(&s_mtg.asr_dropped);
}

size_t orb_meeting_live_test_uplink_count(void)
{
    lock_uplink();
    size_t c = s_mtg.uplink_count;
    unlock_uplink();
    return c;
}

size_t orb_meeting_live_test_uplink_cap(void)
{
    return MTG_UPLINK_RING_BYTES;
}

void orb_meeting_live_test_get_stats(orb_meeting_live_stats_t *out)
{
    if (!out) return;
    lock_cmd();
    *out = s_mtg.stats;
    unlock_cmd();
}

void orb_meeting_live_test_reconnect_drop(const char *api_key)
{
    if (s_mtg.asr) {
        svc_asr_rt_destroy(s_mtg.asr);
        s_mtg.asr = NULL;
    }
    atomic_store(&s_mtg.asr_dropped, false);
    atomic_fetch_add(&s_mtg.asr_epoch, 1u);
    s_mtg.reconnecting = false;
    if (api_key && api_key[0] != '\0') {
        s_mtg.asr = open_asr_session(api_key);
    }
}

void orb_meeting_live_test_abort_recording(void)
{
    worker_abort_recording();
}

bool orb_meeting_live_test_has_session_buffers(void)
{
    lock_uplink();
    bool has_ring = (s_mtg.uplink_ring != NULL);
    unlock_uplink();
    lock_data();
    bool has_data = (s_mtg.segs != NULL) || (s_mtg.transcript != NULL);
    unlock_data();
    return has_ring || has_data;
}
#endif /* ORB_MEETING_LIVE_TESTING */
