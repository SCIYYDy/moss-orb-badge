#include "orb_meeting.h"
#include "orb_platform.h"
#include "lvgl.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t    t_ms;
    const char *segment_id;
    const char *speaker;
    bool        is_final;
    float       start_s;
    float       end_s;
    const char *text;
} fake_asr_event_t;

/* Exact event sequence & timing captured in docs/probe-logs/asr_probe.jsonl */
static const fake_asr_event_t k_fake_events[] = {
    {   1360u, "seg_0001", NULL , false, 0.000f, 0.960f, "大家好。" },
    {   2469u, "seg_0001", NULL , false, 0.000f, 1.980f, "大家好，今天同步一下" },
    {   2496u, "seg_0001", "S01", false, 0.000f, 1.980f, "大家好，今天同步一下" },
    {   3396u, "seg_0001", "S01", false, 0.000f, 2.980f, "大家好，今天同步一下Orb Badge桌面" },
    {   4474u, "seg_0001", "S01", false, 0.000f, 4.000f, "大家好，今天同步一下Orb Badge桌面小圆屏项" },
    {   4732u, "seg_0001", "S01", false, 0.000f, 4.000f, "大家好，今天同步一下Orb Badge桌面小圆屏项" },
    {   4869u, "seg_0001", "S01", false, 0.000f, 4.000f, "大家好，今天同步一下Orb Badge桌面小圆屏项" },
    {   5423u, "seg_0001", "S01", false, 0.000f, 5.000f, "大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的" },
    {   6596u, "seg_0001", "S01", true , 0.000f, 5.360f, "大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的进展。" },
    {   7513u, "seg_0002", NULL , false, 6.060f, 6.940f, "王威，Shir。" },
    {   8494u, "seg_0002", NULL , false, 6.040f, 7.960f, "王威，Sherry，SP" },
    {   8712u, "seg_0002", "S02", false, 6.040f, 7.960f, "王威，Sherry，SP" },
    {   9418u, "seg_0002", "S02", false, 6.050f, 8.990f, "王威，Shirley，SP32" },
    {  10412u, "seg_0002", "S02", false, 6.030f, 9.950f, "王威，Shirui，ESP32-S3" },
    {  10901u, "seg_0002", "S02", false, 6.030f, 9.950f, "王威，Shirui，ESP32-S3" },
    {  11124u, "seg_0002", "S02", false, 6.030f, 9.950f, "王威，Shirui，ESP32-S3" },
    {  11452u, "seg_0002", "S02", false, 6.030f, 10.980f, "华为Xeroy ESP32-S3原屏版" },
    {  12665u, "seg_0002", "S02", true , 6.030f, 11.980f, "王威Sherry ESP32-S3原品版，预计周五到货" },
    {  14623u, "seg_0003", NULL , false, 12.210f, 13.950f, "到货后我第一时间汗" },
    {  15414u, "seg_0003", NULL , false, 12.230f, 14.970f, "到货后我第一时间焊接调试麦克风" },
    {  15868u, "seg_0003", "S02", false, 12.230f, 14.970f, "到货后我第一时间焊接调试麦克风" },
    {  16469u, "seg_0003", "S02", false, 11.980f, 15.660f, "到货后，我第一时间焊接调试麦克风和功放。" },
    {  17445u, "seg_0003", "S02", false, 12.230f, 15.650f, "到货后我第一时间焊接调试麦克风和功放。" },
    {  17445u, "seg_0003", "S02", true , 12.230f, 15.650f, "到货后我第一时间焊接调试麦克风和功放。" },
    {  17445u, "seg_0004", NULL , false, 16.390f, 16.910f, "设备" },
    {  18536u, "seg_0004", NULL , false, 16.370f, 17.990f, "设备端存储有限" },
    {  18884u, "seg_0004", "S03", false, 16.370f, 17.990f, "设备端存储有限" },
    {  19484u, "seg_0004", "S03", false, 16.350f, 18.990f, "设备端存储有限，需要定一下" },
    {  20450u, "seg_0004", "S03", false, 16.330f, 19.990f, "设备端存储有限，需要定一下本地缓存策略。" },
    {  20874u, "seg_0004", "S01", false, 16.330f, 19.990f, "设备端存储有限，需要定一下本地缓存策略。" },
    {  21489u, "seg_0004", "S01", false, 16.330f, 20.930f, "设备端存储有限，需要定一下本地缓存策略，同" },
    {  22650u, "seg_0004", "S01", true , 16.330f, 21.950f, "设备端存储有限，需要定一下本地缓存策略，同时确定接口" },
    {  24404u, "seg_0005", NULL , false, 21.950f, 23.310f, "验证的格式标准。" },
    {  25481u, "seg_0006", NULL , false, 23.970f, 24.870f, "音频固定" },
    {  25900u, "seg_0005", "S01", true , 21.950f, 23.310f, "验证的格式标准。" },
    {  26439u, "seg_0006", NULL , false, 23.950f, 25.970f, "音频固定用十六千" },
    {  26916u, "seg_0006", "S02", false, 23.950f, 25.970f, "音频固定用十六千" },
    {  27452u, "seg_0006", "S02", false, 23.950f, 26.950f, "音频固定用十六千赫兹" },
    {  28488u, "seg_0006", "S02", false, 23.950f, 27.970f, "音频固定用十六千赫兹单声道十六" },
    {  28839u, "seg_0006", "S02", false, 23.950f, 27.970f, "音频固定用十六千赫兹单声道十六" },
    {  29454u, "seg_0006", "S02", false, 24.020f, 28.940f, "音频固定用十六千赫兹单声道十六位小端P" },
    {  30939u, "seg_0006", "S02", true , 23.970f, 29.970f, "音频固定用十六千赫兹单声道十六位小端PCM" },
    {  32416u, "seg_0007", NULL , false, 30.750f, 31.990f, "本地只保" },
    {  33414u, "seg_0007", NULL , false, 30.730f, 32.970f, "本地只保留最近五场见" },
    {  33995u, "seg_0007", "S03", false, 30.730f, 32.970f, "本地只保留最近五场见" },
    {  34442u, "seg_0007", "S03", false, 30.730f, 33.610f, "本地只保留最近五场计要 Markdown" },
    {  35447u, "seg_0007", "S03", false, 30.760f, 34.880f, "本地只保留最近五场季奥MarkDown，通过热" },
    {  36595u, "seg_0007", "S03", true , 30.770f, 35.970f, "本地只保留最近五场季奥MarkDown，通过热点网页扫码" },
    {  38455u, "seg_0008", NULL , false, 35.970f, 36.450f, "下载。" },
    {  39456u, "seg_0008", NULL , false, 36.040f, 36.500f, "下载" },
    {  39457u, "seg_0009", NULL , false, 37.220f, 38.960f, "那就正式定下来，按最近五" },
    {  40425u, "seg_0009", NULL , false, 37.200f, 39.960f, "那就正式定下来，按最近五场滚动保留" },
    {  41258u, "seg_0009", "S03", false, 37.200f, 39.960f, "那就正式定下来，按最近五场滚动保留" },
    {  41516u, "seg_0009", "S01", false, 37.200f, 39.960f, "那就正式定下来，按最近五场滚动保留" },
    {  41848u, "seg_0009", "S01", false, 37.180f, 41.380f, "那就正式定下来，按最近五场滚动保留，下周三前我去" },
    {  42820u, "seg_0009", "S01", false, 37.180f, 41.380f, "那就正式定下来，按最近五场滚动保留，下周三前我去" },
    {  43107u, "seg_0009", "S01", true , 37.160f, 42.460f, "那就正式定下来，按最近五场滚动保留。下周三前我确认表情和原" },
    {  43107u, "seg_0008", "S01", true , 36.040f, 36.500f, "下载" },
    {  45032u, "seg_0010", NULL , false, 42.460f, 44.550f, "全屏UI，你下周一前提交" },
    {  45999u, "seg_0010", NULL , false, 42.460f, 45.550f, "全屏UI，你下周一前提交接口实测文档。" },
    {  46518u, "seg_0010", "S01", false, 42.460f, 45.550f, "全屏UI，你下周一前提交接口实测文档。" },
    {  47159u, "seg_0010", "S01", false, 42.460f, 45.740f, "全屏UI，你下周一前提交接口实测文档。" },
    {  48064u, "seg_0010", "S01", false, 42.460f, 45.780f, "全屏UI，你下周一前提交接口实测文档。" },
    {  48064u, "seg_0010", "S01", true , 42.460f, 45.780f, "全屏UI，你下周一前提交接口实测文档。" },
    {  48064u, "seg_0011", NULL , false, 46.420f, 47.520f, "没问题，下周" },
    {  48948u, "seg_0011", NULL , false, 46.400f, 48.540f, "没问题，下周一中午前提交" },
    {  49369u, "seg_0011", "S02", false, 46.400f, 48.540f, "没问题，下周一中午前提交" },
    {  50183u, "seg_0011", "S02", false, 46.380f, 49.220f, "没问题，下周一中午前提交仓库" },
    {  51006u, "seg_0011", "S02", false, 46.380f, 50.520f, "没问题，下周一中午前提交仓库，咱们下周三再" },
    {  51493u, "seg_0011", "S02", false, 46.380f, 50.520f, "没问题，下周一中午前提交仓库，咱们下周三再" },
    {  52224u, "seg_0011", "S02", true , 46.380f, 51.500f, "没问题，下周一中午前提交仓库，咱们下周三再碰一次联调。" },
    {  54018u, "seg_0012", NULL , false, 51.500f, 51.860f, "细节。" },
    {  55069u, "seg_0012", NULL , false, 51.500f, 51.820f, "细节。" },
    {  55069u, "seg_0013", NULL , false, 52.580f, 54.550f, "另外记得把TOS跟证书" },
    {  56001u, "seg_0013", NULL , false, 52.530f, 55.470f, "另外记得把T L S跟证书和断线" },
    {  57050u, "seg_0013", "S03", false, 52.530f, 55.470f, "另外记得把T L S跟证书和断线" },
    {  57085u, "seg_0013", "S03", false, 52.510f, 56.510f, "另外记得把T L S跟证书和断线重连策略" },
    {  57816u, "seg_0013", "S03", false, 52.510f, 56.510f, "另外记得把T L S跟证书和断线重连策略" },
    {  58016u, "seg_0013", "S03", false, 52.580f, 57.540f, "另外记得把TOS跟证书和断线重连策略也写进文档" },
    {  59216u, "seg_0013", "S03", true , 52.530f, 58.530f, "另外记得把TOS跟证书和断线重连策略也写进文档，方便后面写故事" },
    {  59216u, "seg_0012", "S03", true , 51.500f, 51.820f, "细节。" },
    {  61111u, "seg_0014", NULL , false, 58.530f, 60.370f, "附件代码时直接参考" },
    {  62102u, "seg_0014", NULL , false, 58.530f, 60.370f, "附件代码时，直接参考" },
    {  62102u, "seg_0015", NULL , false, 61.050f, 61.610f, "好的，请" },
    {  63138u, "seg_0015", NULL , false, 61.030f, 62.650f, "好的，今天下午就把正" },
    {  63750u, "seg_0015", "S03", false, 61.030f, 62.650f, "好的，今天下午就把正" },
    {  64346u, "seg_0015", "S03", false, 61.030f, 63.830f, "好的，今天下午就把证书链核对清楚" },
    {  65091u, "seg_0015", "S03", false, 61.030f, 63.830f, "好的，今天下午就把证书链核对清楚" },
    {  65348u, "seg_0015", "S03", false, 61.030f, 64.890f, "好的，今天下午就把证书链核对清楚，没别的问题。" },
    {  65652u, "seg_0014", "S01", true , 58.530f, 60.370f, "附件代码时，直接参考" },
    {  66227u, "seg_0015", "S03", false, 61.030f, 64.890f, "好的，今天下午就把证书链核对清楚，没别的问题。" },
    {  66393u, "seg_0015", "S03", true , 61.030f, 65.860f, "好的，今天下午就把证书链核对清楚，没别的问题就先散会吧。" },
};

#define FAKE_EVENT_COUNT (sizeof(k_fake_events) / sizeof(k_fake_events[0]))
#define FAKE_MAX_SEGS    20
#define FAKE_GEN_MS      2600u

static struct {
    lv_timer_t *timer;
    bool        running;
    bool        generating;
    bool        disconnected;
    uint32_t    start_uptime_ms;
    uint32_t    pause_started_ms;
    uint32_t    paused_total_ms;
    uint32_t    gen_start_ms;
    uint32_t    last_mic_ms;
    size_t      next_idx;
    uint32_t    dropped_frames;
    uint32_t    dropped_ms;
    char        last_spk[FAKE_MAX_SEGS][8];
} s_fake;

static int parse_seg_idx(const char *segment_id)
{
    if (!segment_id || strncmp(segment_id, "seg_", 4) != 0) return -1;
    int idx = 0;
    for (const char *p = segment_id + 4; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        idx = idx * 10 + (*p - '0');
    }
    return (idx >= 0 && idx < FAKE_MAX_SEGS) ? idx : -1;
}

static void stop_timer(void)
{
    if (s_fake.timer) {
        lv_timer_delete(s_fake.timer);
        s_fake.timer = NULL;
    }
}

static void push_sample_summary(void)
{
    /* Retention bullet kept aligned with ui/sys/orb_notes_policy.h (20 notes or 1 MiB). */
    static const char *const k_bullets[ORB_MEETING_MAX_BULLETS] = {
        "ESP32-S3 原品版周五到货，焊接调试麦与功放",
        "音频固定 16kHz 单声道 16 位小端 PCM",
        "本地最多保留 20 场或 1 MiB，网页扫码下载",
    };
    orb_meeting_push_summary(
        "Orb Badge 第一阶段进展同步",
        k_bullets,
        ORB_MEETING_MAX_BULLETS,
        "http://192.168.4.1/meetings/20261203-1515");
}

static void fake_timer_cb(lv_timer_t *t)
{
    (void)t;
    uint32_t now_ms = orb_platform_uptime_ms();

    if (s_fake.generating) {
        if (now_ms - s_fake.gen_start_ms >= FAKE_GEN_MS) {
            s_fake.generating = false;
            s_fake.running = false;
            stop_timer();
            push_sample_summary();
        }
        return;
    }

    if (!s_fake.running || s_fake.disconnected) {
        return;
    }

    uint32_t elapsed_ms = now_ms - s_fake.start_uptime_ms - s_fake.paused_total_ms;

    while (s_fake.next_idx < FAKE_EVENT_COUNT &&
           k_fake_events[s_fake.next_idx].t_ms <= elapsed_ms) {
        const fake_asr_event_t *ev = &k_fake_events[s_fake.next_idx++];
        int sidx = parse_seg_idx(ev->segment_id);
        bool spk_changed = false;
        if (sidx >= 0 && ev->speaker && ev->speaker[0] != '\0') {
            if (s_fake.last_spk[sidx][0] != '\0' &&
                strcmp(s_fake.last_spk[sidx], ev->speaker) != 0) {
                spk_changed = true;
            }
            snprintf(s_fake.last_spk[sidx], sizeof(s_fake.last_spk[sidx]), "%s", ev->speaker);
        }
        if (spk_changed) {
            orb_meeting_push_speaker_update(ev->segment_id, ev->speaker);
        }
        orb_meeting_push_segment(ev->segment_id, ev->text, ev->speaker,
                                 ev->is_final, ev->start_s, ev->end_s);
    }

    if (now_ms - s_fake.last_mic_ms >= 64u) {
        s_fake.last_mic_ms = now_ms;
        float t = (float)elapsed_ms * 0.001f;
        float env = 0.42f + 0.30f * sinf(t * 7.3f) + 0.18f * cosf(t * 13.7f);
        if (s_fake.next_idx >= FAKE_EVENT_COUNT) env *= 0.25f;
        if (env < 0.06f) env = 0.06f;
        if (env > 1.0f) env = 1.0f;
        orb_meeting_push_mic_level(env);
    }
}

static void fake_start(void *ctx)
{
    (void)ctx;
    stop_timer();
    memset(&s_fake, 0, sizeof(s_fake));
    s_fake.running = true;
    s_fake.start_uptime_ms = orb_platform_uptime_ms();
    s_fake.last_mic_ms = s_fake.start_uptime_ms;
    orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
    s_fake.timer = lv_timer_create(fake_timer_cb, 16, NULL);
}

static void fake_stop(void *ctx)
{
    (void)ctx;
    if (!s_fake.running && !s_fake.disconnected) return;
    s_fake.running = false;
    s_fake.disconnected = false;
    s_fake.generating = true;
    s_fake.gen_start_ms = orb_platform_uptime_ms();
    orb_meeting_push_state(ORB_MEETING_STATE_GENERATING);
    if (!s_fake.timer) {
        s_fake.timer = lv_timer_create(fake_timer_cb, 16, NULL);
    }
}

void orb_meeting_fake_trigger_disconnect(bool recoverable)
{
    if (!s_fake.running || s_fake.disconnected) return;
    s_fake.disconnected = true;
    s_fake.pause_started_ms = orb_platform_uptime_ms();
    orb_meeting_push_mic_level(0.0f);
    orb_meeting_push_error(recoverable ? "网络已断开" : "连接已超时", recoverable);
}

void orb_meeting_fake_recover(void)
{
    if (!s_fake.disconnected) return;
    uint32_t now_ms = orb_platform_uptime_ms();
    uint32_t pause_ms = (now_ms >= s_fake.pause_started_ms)
                            ? (now_ms - s_fake.pause_started_ms)
                            : 0u;
    s_fake.paused_total_ms += pause_ms;
    s_fake.disconnected = false;
    orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
    if (pause_ms > 500u) {
        uint32_t drop_ms = pause_ms - 500u;
        uint32_t drop_frames = (drop_ms + 49u) / 50u;
        s_fake.dropped_ms += drop_ms;
        s_fake.dropped_frames += drop_frames;
        orb_meeting_push_audio_drop(s_fake.dropped_frames, s_fake.dropped_ms);
    }
}

void orb_meeting_fake_trigger_drop(uint32_t dropped_frames, uint32_t dropped_ms)
{
    if (!s_fake.running) return;
    s_fake.dropped_frames = dropped_frames;
    s_fake.dropped_ms = dropped_ms;
    orb_meeting_push_audio_drop(dropped_frames, dropped_ms);
}

void orb_meeting_fake_reset(void)
{
    stop_timer();
    memset(&s_fake, 0, sizeof(s_fake));
}

static void fake_abort(void *ctx)
{
    (void)ctx;
    orb_meeting_fake_reset();
}

const orb_meeting_backend_t orb_meeting_fake_backend = {
    .start = fake_start,
    .stop  = fake_stop,
    .abort = fake_abort,
    .ctx   = NULL,
};
