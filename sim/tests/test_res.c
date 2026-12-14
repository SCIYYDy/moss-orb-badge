/*
 * G3 Host Regression Suite for 22-Band Frequency-Domain Wiener RES (`ui/orb_res.{h,c}`),
 * Pure-Info DTD (`ui/orb_volume.{h,c}`), and Presence-Gated Uplink Leveler.
 *
 * ANTI-FAKE-GREEN VERIFICATION RULES (MANDATORY — DO NOT WEAKEN):
 *   1. NEVER use a frozen / in-sample oracle Wiener filter as an AEC proxy in any gate.
 *      Always use real ESP32-S3 captured `lin_esp` truth or a genuine online adaptive PBFDAF.
 *   2. NEVER use the same synthetic voice for far-end playback and near-end double-talk.
 *      Far-end is real `poc05` `voice-female@r1` (or high-F0 female); near-end is distinct
 *      male (`Eddy`) and distinct female (`Meijia`) speech.
 *   3. NEVER treat "gate-open frame count" as a success metric.
 *   4. Double-talk gates MUST use exact echo/speech decomposition (`orb_res_apply_gains_512`
 *      + exact per-sample uplink gain replay): cloud SER, speech loss, post-utterance +80 ms
 *      echo tail > -50 dBFS == 0, and `ul_open_far_only_ms == 0`.
 */

#include "orb_res.h"
#include "orb_volume.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Minimal platform stubs so orb_volume.c links standalone */
orb_kv_err_t orb_platform_kv_get_i32_ex(const char *k, int32_t *v) { (void)k; (void)v; return ORB_KV_NOT_FOUND; }
orb_kv_err_t orb_platform_kv_set_i32_ex(const char *k, int32_t v) { (void)k; (void)v; return ORB_KV_OK; }
orb_kv_err_t orb_platform_kv_erase_ex(const char *k) { (void)k; return ORB_KV_OK; }
void orb_audio_play_set_volume(uint8_t percent) { (void)percent; }

static int s_fail = 0;

#define CHECK(cond, fmt, ...)                                                                \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);   \
            s_fail++;                                                                        \
        }                                                                                    \
    } while (0)

static int16_t clamp_i16(double x)
{
    if (x >= 32767.0) return 32767;
    if (x <= -32768.0) return -32768;
    return (int16_t)lrint(x);
}

static double db_pwr(double ms)
{
    return 10.0 * log10(ms + 1e-14);
}

static uint32_t xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    if (x == 0U) x = 0x12345678U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static double rng_gauss(uint32_t *s)
{
    double sum = 0.0;
    for (int i = 0; i < 6; i++) {
        sum += ((double)(int32_t)xorshift32(s) / 2147483648.0);
    }
    return sum * 0.70710678; /* unit-variance approx Gaussian */
}

static int16_t *load_wav_16k(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 12, SEEK_SET);
    while (ftell(f) < sz - 8) {
        char id[4];
        uint32_t len = 0;
        if (fread(id, 1, 4, f) != 4 || fread(&len, 4, 1, f) != 1) break;
        if (memcmp(id, "data", 4) == 0) {
            size_t n = len / 2U;
            int16_t *buf = (int16_t *)malloc(n * sizeof(int16_t));
            if (!buf || fread(buf, 2, n, f) != n) {
                free(buf);
                fclose(f);
                return NULL;
            }
            fclose(f);
            *out_n = n;
            return buf;
        }
        fseek(f, (long)len, SEEK_CUR);
    }
    fclose(f);
    return NULL;
}

/* ---- Online Adaptive PBFDAF (4 x 512 = 128 ms, NO oracle!) ---- */

#define PB_B 512U
#define PB_N 1024U
#define PB_M 4U

static void fft_d(double *re, double *im, size_t n, bool inv)
{
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * M_PI / (double)len * (inv ? 1.0 : -1.0);
        double wr = cos(ang), wi = sin(ang);
        for (size_t i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (size_t k = 0; k < len / 2; k++) {
                double ur = re[i + k], ui = im[i + k];
                double vr = re[i + k + len / 2] * cr - im[i + k + len / 2] * ci;
                double vi = re[i + k + len / 2] * ci + im[i + k + len / 2] * cr;
                re[i + k] = ur + vr; im[i + k] = ui + vi;
                re[i + k + len / 2] = ur - vr; im[i + k + len / 2] = ui - vi;
                double nr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = nr;
            }
        }
    }
    if (inv) {
        for (size_t i = 0; i < n; i++) {
            re[i] /= (double)n;
            im[i] /= (double)n;
        }
    }
}

typedef struct {
    double xp[PB_B];
    double Xr[PB_M][PB_N], Xi[PB_M][PB_N];
    double Wr[PB_M][PB_N], Wi[PB_M][PB_N];         /* Shadow adaptive filter */
    double Wmr[PB_M][PB_N], Wmi[PB_M][PB_N];       /* Protected foreground filter (Ochiai / ESP-SR FD_HIGH_PERF) */
    double px[PB_N];
    double res_ratio_ema;
    double em_ema;
    double es_ema;
    double mu;
} pb_aec_t;

static void pb_init(pb_aec_t *a, double mu)
{
    memset(a, 0, sizeof(*a));
    for (size_t k = 0; k < PB_N; k++) a->px[k] = 1e-4;
    a->res_ratio_ema = 1.0;
    a->em_ema = 1.0;
    a->es_ema = 1.0;
    a->mu = mu;
}

static void pb_process(pb_aec_t *a, const int16_t *mic, const int16_t *ref, int16_t *lin, bool adapt)
{
    double xr[PB_N], xi[PB_N], ysr[PB_N], ysi[PB_N], ymr[PB_N], ymi[PB_N];
    double er[PB_N], ei[PB_N], gr[PB_N], gi[PB_N];
    for (int m = (int)PB_M - 1; m >= 1; m--) {
        memcpy(a->Xr[m], a->Xr[m - 1], sizeof(xr));
        memcpy(a->Xi[m], a->Xi[m - 1], sizeof(xi));
    }
    for (size_t i = 0; i < PB_B; i++) {
        xr[i] = a->xp[i]; xi[i] = 0.0;
        double r = (double)ref[i] / 32768.0;
        xr[PB_B + i] = r; xi[PB_B + i] = 0.0;
        a->xp[i] = r;
    }
    fft_d(xr, xi, PB_N, false);
    memcpy(a->Xr[0], xr, sizeof(xr));
    memcpy(a->Xi[0], xi, sizeof(xi));

    memset(ysr, 0, sizeof(ysr)); memset(ysi, 0, sizeof(ysi));
    memset(ymr, 0, sizeof(ymr)); memset(ymi, 0, sizeof(ymi));
    for (size_t m = 0; m < PB_M; m++) {
        for (size_t k = 0; k < PB_N; k++) {
            double rx = a->Xr[m][k], ix = a->Xi[m][k];
            ysr[k] += a->Wr[m][k] * rx - a->Wi[m][k] * ix;
            ysi[k] += a->Wr[m][k] * ix + a->Wi[m][k] * rx;
            ymr[k] += a->Wmr[m][k] * rx - a->Wmi[m][k] * ix;
            ymi[k] += a->Wmr[m][k] * ix + a->Wmi[m][k] * rx;
        }
    }
    fft_d(ysr, ysi, PB_N, true);
    fft_d(ymr, ymi, PB_N, true);

    memset(er, 0, sizeof(er));
    memset(ei, 0, sizeof(ei));
    double bmic = 1e-10, bes = 1e-10, bem = 1e-10, bref = 1e-10;
    for (size_t i = 0; i < PB_B; i++) {
        double m = (double)mic[i] / 32768.0;
        double es = m - ysr[PB_B + i];
        double em = m - ymr[PB_B + i];
        er[PB_B + i] = es;
        bmic += m * m;
        bes  += es * es;
        bem  += em * em;
        bref += a->xp[i] * a->xp[i];
    }

    if (bref / (double)PB_B >= 1e-5) {
        a->es_ema = 0.70 * a->es_ema + 0.30 * bes;
        a->em_ema = 0.70 * a->em_ema + 0.30 * bem;
        if (bes < bem && a->es_ema < 0.98 * a->em_ema) {
            memcpy(a->Wmr, a->Wr, sizeof(a->Wr));
            memcpy(a->Wmi, a->Wi, sizeof(a->Wi));
            a->em_ema = a->es_ema;
        } else if (bes > 1.35 * bem && a->em_ema < 0.05 * bmic) {
            memcpy(a->Wr, a->Wmr, sizeof(a->Wr));
            memcpy(a->Wi, a->Wmi, sizeof(a->Wi));
            a->es_ema = a->em_ema;
        }
    }

    bool use_shadow = (bes < bem);
    for (size_t i = 0; i < PB_B; i++) {
        double m = (double)mic[i] / 32768.0;
        double e = use_shadow ? (m - ysr[PB_B + i]) : (m - ymr[PB_B + i]);
        lin[i] = clamp_i16(e * 32768.0);
    }

    if (!adapt || bref / (double)PB_B < 1e-6) return;

    double ratio = bes / bmic;
    double dt_scale = 1.0;
    if (a->res_ratio_ema < 0.08 && ratio > 3.0 * a->res_ratio_ema && ratio > 0.015) {
        dt_scale = 0.005;
    } else if (ratio < a->res_ratio_ema) {
        a->res_ratio_ema = 0.70 * a->res_ratio_ema + 0.30 * ratio;
        if (a->res_ratio_ema < 0.002) a->res_ratio_ema = 0.002;
    } else {
        a->res_ratio_ema = 0.98 * a->res_ratio_ema + 0.02 * ratio;
    }

    fft_d(er, ei, PB_N, false);
    double ptot_bin[PB_N];
    double mp = 0.0;
    for (size_t k = 0; k < PB_N; k++) {
        double p = 0.0;
        for (size_t m = 0; m < PB_M; m++) {
            p += a->Xr[m][k] * a->Xr[m][k] + a->Xi[m][k] * a->Xi[m][k];
        }
        ptot_bin[k] = p;
        a->px[k] = 0.65 * a->px[k] + 0.35 * p;
        mp += a->px[k];
    }
    mp /= (double)PB_N;
    double reg = 0.0002 * mp + 0.008;
    double mu_base = a->mu * dt_scale;
    for (size_t m = 0; m < PB_M; m++) {
        for (size_t k = 0; k < PB_N; k++) {
            double epwr = er[k] * er[k] + ei[k] * ei[k];
            bool in_stop = (k < 18U || k > PB_N - 18U);
            double ew = in_stop ? 3.5 : 0.6;
            double den = (a->px[k] > ptot_bin[k] ? a->px[k] : ptot_bin[k]) + ew * epwr + reg;
            double step = mu_base / den;
            gr[k] = step * (a->Xr[m][k] * er[k] + a->Xi[m][k] * ei[k]);
            gi[k] = step * (a->Xr[m][k] * ei[k] - a->Xi[m][k] * er[k]);
        }
        fft_d(gr, gi, PB_N, true);
        for (size_t i = PB_B; i < PB_N; i++) { gr[i] = 0.0; gi[i] = 0.0; }
        for (size_t i = 0; i < PB_B; i++) gi[i] = 0.0;
        fft_d(gr, gi, PB_N, false);
        for (size_t k = 0; k < PB_N; k++) {
            a->Wr[m][k] += gr[k];
            a->Wi[m][k] += gi[k];
        }
    }
}

/* Distinct synthetic formant speech generator (caller picks distinct F0: e.g., 135 Hz male vs 240 Hz female) */
static void gen_voiced_speech(int16_t *dst, size_t n, double target_dbfs, double f0_hz, uint32_t seed)
{
    double *tmp = (double *)calloc(n, sizeof(double));
    static const double kF[4][3] = {
        { 520.0, 1150.0, 2450.0 },
        { 400.0, 1950.0, 2750.0 },
        { 680.0, 1300.0, 2600.0 },
        { 340.0,  860.0, 2350.0 },
    };
    static const double kBw[3] = { 90.0, 130.0, 200.0 };
    static const double kG[3]  = { 1.0, 0.55, 0.25 };
    double y1[3] = {0}, y2[3] = {0};
    double phase = 0.0;
    double sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        size_t syl = (i / 3840U) & 3U;
        size_t pos = i % 3840U;
        double f0 = f0_hz * (1.0 + 0.08 * sin(2.0 * M_PI * 1.3 * (double)i / 16000.0));
        phase += f0 / 16000.0;
        if (phase >= 1.0) phase -= 1.0;
        double glot = (phase < 0.14) ? sin(M_PI * phase / 0.14) : -0.14 * exp(-(phase - 0.14) * 7.0);
        double env = 0.0;
        if (pos < 3040U) {
            env = 1.0;
            if (pos < 200U) env = (double)pos / 200.0;
            else if (pos > 2840U) env = (double)(3040U - pos) / 200.0;
        }
        double exc = (glot + 0.06 * rng_gauss(&seed)) * env;
        double out = 0.0;
        for (int f = 0; f < 3; f++) {
            double r = exp(-M_PI * kBw[f] / 16000.0);
            double a1 = -2.0 * r * cos(2.0 * M_PI * kF[syl][f] / 16000.0);
            double a2 = r * r;
            double y = (1.0 - r) * exc - a1 * y1[f] - a2 * y2[f];
            y2[f] = y1[f]; y1[f] = y;
            out += kG[f] * y;
        }
        tmp[i] = out;
        sq += out * out;
    }
    double scale = pow(10.0, target_dbfs / 20.0) * 32768.0 / sqrt(sq / (double)n + 1e-12);
    for (size_t i = 0; i < n; i++) dst[i] = clamp_i16(tmp[i] * scale);
    free(tmp);
}

/* ---- Test 1: WOLA Silent Perfect Reconstruction, In-Place Parity & Far-End Silence Exemption ---- */

static void test_wola_perfect_reconstruction_and_silence(void)
{
    orb_res_t *st_oop = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_t *st_ip  = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_init(st_oop);
    orb_res_init(st_ip);

    const size_t total = 8U * 512U;
    int16_t zeros[512] = {0};
    int16_t sig[4096], out_oop[4096], out_ip[4096];
    for (size_t i = 0; i < total; i++) {
        double t = (double)i / 16000.0;
        sig[i] = clamp_i16(11000.0 * sin(2.0 * M_PI * 330.0 * t) +
                           4800.0 * cos(2.0 * M_PI * 1650.0 * t) +
                           1500.0 * sin(2.0 * M_PI * 4120.0 * t));
    }
    memcpy(out_ip, sig, sizeof(sig));

    for (size_t b = 0; b < total / 512U; b++) {
        orb_res_info_t ri1, ri2;
        orb_res_process_512_ex(st_oop, sig + b * 512U, zeros, sig + b * 512U,
                               out_oop + b * 512U, false, false, NULL, &ri1);
        orb_res_process_512_ex(st_ip,  sig + b * 512U, zeros, out_ip + b * 512U,
                               out_ip + b * 512U, false, false, NULL, &ri2);
        CHECK(!ri1.far_active && !ri1.near_present,
              "far-end silence block %zu must report far_active=false, near_present=false", b);
    }

    int max_pr_err = 0, max_ip_diff = 0;
    for (size_t i = ORB_RES_HOP; i < total; i++) {
        int e = abs((int)out_oop[i] - (int)sig[i - ORB_RES_HOP]);
        if (e > max_pr_err) max_pr_err = e;
        int d = abs((int)out_oop[i] - (int)out_ip[i]);
        if (d > max_ip_diff) max_ip_diff = d;
    }
    CHECK(max_pr_err <= 1, "WOLA perfect reconstruction error must be <= 1 LSB (got %d)", max_pr_err);
    CHECK(max_ip_diff == 0, "in-place out==lin must be bit-exact to out-of-place (diff=%d)", max_ip_diff);
    printf("[RES-T1 WOLA-PR] max_err=%d LSB, inplace_diff=%d LSB, sizeof(orb_res_t)=%zu B\n",
           max_pr_err, max_ip_diff, sizeof(orb_res_t));
    orb_res_deinit(st_oop);
    orb_res_deinit(st_ip);
    free(st_oop);
    free(st_ip);
}

/* ---- Exact-Decomposition Runner (supports real ESP lin_esp OR online adaptive PBFDAF — NEVER oracle!) ---- */

typedef struct {
    double ul_mean_dbfs;
    double ul_max_dbfs;
    size_t pure_gt50_frames;
    size_t ul_open_far_only_ms;
    uint32_t near_hops_pure;
    uint32_t near_hops_dt;
    uint32_t near_hops_tail;
    double ser_cloud_db;
    double speech_loss_db;
    double dt_speech_cloud_dbfs;
    double dt_echo_cloud_dbfs;
    size_t tail_gt50_frames;
    double tail_max_dbfs;
    double tier1_lat_ms;
    uint32_t preduck_triggers;
    uint32_t diverge_count;
} res_decomp_metrics_t;

static void run_res_decomp_eval(const char *tag,
                                const int16_t *cap_m12,
                                const int16_t *cap_ref,
                                const int16_t *cap_lin_esp, /* NULL -> run online adaptive PBFDAF */
                                size_t n_samples,
                                const int16_t *near_clip,
                                size_t near_len,
                                size_t near_start,
                                double near_dbfs,
                                bool allow_preduck,
                                res_decomp_metrics_t *out)
{
    memset(out, 0, sizeof(*out));
    out->tier1_lat_ms = -1.0;
    out->ul_max_dbfs  = -120.0;
    out->tail_max_dbfs = -120.0;

    const size_t n_blocks = n_samples / 512U;
    double near_scale = 0.0;
    if (near_clip && near_len > 0U) {
        /* Measure active RMS of near_clip (> 5% peak) */
        double pk = 1.0;
        for (size_t i = 0; i < near_len; i++) {
            double a = fabs((double)near_clip[i]);
            if (a > pk) pk = a;
        }
        double asq = 0.0;
        size_t acn = 0;
        for (size_t i = 0; i + 320U <= near_len; i += 320U) {
            double s = 0.0;
            for (size_t k = 0; k < 320U; k++) s += (double)near_clip[i + k] * (double)near_clip[i + k];
            if (sqrt(s / 320.0) > pk * 0.05) { asq += s; acn += 320U; }
        }
        double rms = sqrt(asq / (double)(acn ? acn : near_len)) / 32768.0;
        near_scale = pow(10.0, near_dbfs / 20.0) / (rms + 1e-12);
    }

    pb_aec_t *pb = (pb_aec_t *)malloc(sizeof(pb_aec_t));
    pb_init(pb, 0.72);
    orb_res_t *res = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_init(res);
    orb_aec_post_t post;
    orb_aec_post_init(&post);
    orb_aec_post_set_ext_near(&post, false);
    orb_preduck_ctrl_t pdc;
    orb_preduck_ctrl_reset(&pdc);
    orb_uplink_dsp_t ul;
    orb_uplink_dsp_reset(&ul);

    float e_tail[ORB_RES_HOP] = {0}, e_ola[ORB_RES_HOP] = {0}, e_fft[ORB_RES_N];
    float n_tail[ORB_RES_HOP] = {0}, n_ola[ORB_RES_HOP] = {0}, n_fft[ORB_RES_N];
    float gains[2 * ORB_RES_BINS];

    int16_t fifo_full[2048], fifo_echo[2048], fifo_near[2048];
    uint8_t fifo_flag[2048];
    size_t fl = 0;

    double dt_sp_sq = 0.0, dt_ec_sq = 0.0, pre_sp_out_sq = 0.0, pre_sp_in_sq = 0.0;
    size_t dt_frames = 0, pre_sp_cnt = 0;
    double all_full_sq = 0.0;
    size_t all_frames = 0;

    /* Pass 0 & 1: pure far-end warmup (2 passes for PBFDAF, 1 pass if cap_lin_esp provided)
     * Final pass: measurement pass (pure or digital double-talk injection + exact decomposition) */
    const int n_passes = cap_lin_esp ? 2 : 3;
    const size_t ne = near_start + (near_clip ? near_len : 0U);

    for (int pass = 0; pass < n_passes; pass++) {
        bool test = (pass == n_passes - 1);
        double dg = 1.0, dtgt = 1.0;
        const double ddn = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 480.0;
        const double dup = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 2880.0;
        if (test) {
            orb_preduck_ctrl_reset(&pdc);
            orb_uplink_dsp_reset(&ul);
            post.diverge_count = 0U;
            fl = 0;
            memset(e_tail, 0, sizeof(e_tail));
            memset(e_ola,  0, sizeof(e_ola));
            memset(n_tail, 0, sizeof(n_tail));
            memset(n_ola,  0, sizeof(n_ola));
        }
        size_t ul_idx = 0;

        for (size_t b = 0; b < n_blocks; b++) {
            size_t base = b * 512U;
            int16_t mb[512], rb[512], lb[512], eb[512], nb[512], ob[512], eo[512], no[512];
            double rsq = 0.0;
            for (size_t i = 0; i < 512U; i++) {
                if (dg > dtgt) { dg -= ddn; if (dg < dtgt) dg = dtgt; }
                else if (dg < dtgt) { dg += dup; if (dg > dtgt) dg = dtgt; }
                int16_t nv = (test && near_clip && base + i >= near_start && base + i < ne)
                           ? clamp_i16((double)near_clip[base + i - near_start] * near_scale)
                           : 0;
                nb[i] = nv;
                mb[i] = clamp_i16((double)cap_m12[base + i] * dg + (double)nv);
                rb[i] = clamp_i16((double)cap_ref[base + i] * dg);
                rsq += (double)rb[i] * (double)rb[i];
            }
            if (sqrt(rsq / 512.0) / 32768.0 < 0.0020) memset(rb, 0, sizeof(rb));

            if (cap_lin_esp) {
                /* True hardware ESP32-S3 aec_linear_process output (for pure playback & aligned DT) */
                for (size_t i = 0; i < 512U; i++) {
                    lb[i] = clamp_i16((double)cap_lin_esp[base + i] * dg + (double)nb[i]);
                    eb[i] = clamp_i16((double)cap_lin_esp[base + i] * dg);
                }
            } else {
                /* Online adaptive PBFDAF (genuinely perturbed by double-talk!) */
                pb_process(pb, mb, rb, lb, true);
                for (size_t i = 0; i < 512U; i++) {
                    eb[i] = clamp_i16((double)lb[i] - (double)nb[i]);
                }
            }

            uint32_t now_ms = (uint32_t)((((size_t)pass * n_blocks + b) * 512ULL * 1000ULL) / 16000ULL);
            float boost = orb_preduck_ctrl_get_boost_db(&pdc, now_ms);
            orb_aec_post_info_t pi;
            orb_aec_post_process_512(&post, mb, rb, lb, NULL, true, boost, &pi);

            orb_res_info_t ri;
            orb_res_process_512_ex(res, mb, rb, lb, ob, pi.dtd_near_active, pi.cold_start, gains, &ri);
            orb_aec_post_set_ext_near(&post, ri.near_present);

            /* Exact decomposition with identical per-bin gains (no CNG) */
            orb_res_apply_gains_512(eb, eo, gains, e_tail, e_ola, e_fft);
            orb_res_apply_gains_512(nb, no, gains, n_tail, n_ola, n_fft);

            bool pd_tr = false, pd_fe = false;
            float lg = orb_preduck_ctrl_step(&pdc, true,
                                             pi.tier1_preduck_req || ri.tier1_near_req,
                                             ri.near_present || pi.dtd_near_active,
                                             now_ms, &pd_tr, &pd_fe);
            if (test) {
                if (allow_preduck) dtgt = (double)lg;
                if (pd_tr) {
                    out->preduck_triggers++;
                    if (near_clip && out->tier1_lat_ms < 0.0 && base + 512U >= near_start) {
                        out->tier1_lat_ms = ((double)(base + 512U) - (double)near_start) / 16.0;
                    }
                }
                for (int h = 0; h < 2; h++) {
                    size_t ht = base + (size_t)h * 256U;
                    if (ri.hop_near[h]) {
                        if (!near_clip) out->near_hops_pure++;
                        else if (ht >= near_start && ht < ne + 256U) out->near_hops_dt++;
                        else if (ht >= ne + 1280U) out->near_hops_tail++;
                    }
                }
                uint8_t f0 = (uint8_t)((ri.hop_near[0] ? 1U : 0U) | (ri.hop_far[0] ? 2U : 0U));
                uint8_t f1 = (uint8_t)((ri.hop_near[1] ? 1U : 0U) | (ri.hop_far[1] ? 2U : 0U));
                memcpy(fifo_full + fl, ob, 512U * 2U);
                memcpy(fifo_echo + fl, eo, 512U * 2U);
                memcpy(fifo_near + fl, no, 512U * 2U);
                memset(fifo_flag + fl, f0, 256U);
                memset(fifo_flag + fl + 256U, f1, 256U);
                fl += 512U;

                while (fl >= 320U) {
                    bool fn = false, ff = false;
                    for (size_t k = 0; k < 320U; k++) {
                        if (fifo_flag[k] & 1U) fn = true;
                        if (fifo_flag[k] & 2U) ff = true;
                    }
                    float g_before = ul.cur_gain;
                    int16_t tmp_full[320];
                    memcpy(tmp_full, fifo_full, sizeof(tmp_full));
                    orb_uplink_dsp_process_frame_ex(&ul, tmp_full, 320U, fn, ff, NULL);
                    if (ff && !fn && ul.gate_open) out->ul_open_far_only_ms += 20U;

                    float g_cur = g_before;
                    float tgt = ul.gate_open ? ORB_UPLINK_ACTIVE_GAIN_LIN : 1.0f;
                    float rel = (ff && !fn) ? 0.9979188f : 0.9996528f;
                    const float att = (ORB_UPLINK_ACTIVE_GAIN_LIN - 1.0f) / 160.0f;

                    double f_sq = 0.0, e_sq = 0.0, n_sq = 0.0;
                    for (size_t k = 0; k < 320U; k++) {
                        if (tgt > g_cur) { g_cur += att; if (g_cur > tgt) g_cur = tgt; }
                        else if (tgt < g_cur) { g_cur = tgt + rel * (g_cur - tgt); if (g_cur < 1.0001f) g_cur = 1.0f; }
                        double fv = (double)tmp_full[k] / 32768.0;
                        double ev = ((double)fifo_echo[k] * g_cur) / 32768.0;
                        double nvo = ((double)fifo_near[k] * g_cur) / 32768.0;
                        f_sq += fv * fv; e_sq += ev * ev; n_sq += nvo * nvo;
                    }
                    f_sq /= 320.0; e_sq /= 320.0; n_sq /= 320.0;
                    size_t dt_s = near_start + ORB_RES_HOP;
                    size_t dt_e = ne + ORB_RES_HOP;
                    if (ul_idx >= 512U) {
                        double fdb = db_pwr(f_sq), edb = db_pwr(e_sq);
                        if (fdb > out->ul_max_dbfs) out->ul_max_dbfs = fdb;
                        all_full_sq += f_sq;
                        all_frames++;
                        if (!near_clip && fdb > -50.0) out->pure_gt50_frames++;
                        if (near_clip && ul_idx >= dt_s && ul_idx + 320U <= dt_e) {
                            dt_sp_sq += n_sq; dt_ec_sq += e_sq; dt_frames++;
                            for (size_t k = 0; k < 320U; k++) {
                                double po = (double)fifo_near[k] / 32768.0;
                                pre_sp_out_sq += po * po;
                                pre_sp_cnt++;
                            }
                        }
                        if (near_clip && ul_idx >= dt_e + 1280U) { /* +80 ms after speech end */
                            if (edb > -50.0) out->tail_gt50_frames++;
                            if (edb > out->tail_max_dbfs) out->tail_max_dbfs = edb;
                        }
                    }
                    ul_idx += 320U;
                    fl -= 320U;
                    if (fl > 0U) {
                        memmove(fifo_full, fifo_full + 320U, fl * 2U);
                        memmove(fifo_echo, fifo_echo + 320U, fl * 2U);
                        memmove(fifo_near, fifo_near + 320U, fl * 2U);
                        memmove(fifo_flag, fifo_flag + 320U, fl);
                    }
                }
            }
        }
    }

    out->diverge_count = post.diverge_count;
    out->ul_mean_dbfs  = db_pwr(all_full_sq / (double)(all_frames ? all_frames : 1U));
    if (near_clip && dt_frames > 0U) {
        size_t n_eval = (dt_frames * 320U < near_len) ? (dt_frames * 320U) : near_len;
        for (size_t i = 0; i < n_eval; i++) {
            double v = ((double)near_clip[i] * near_scale) / 32768.0;
            pre_sp_in_sq += v * v;
        }
        pre_sp_in_sq  /= (double)n_eval;
        pre_sp_out_sq /= (double)(pre_sp_cnt ? pre_sp_cnt : 1U);
        out->dt_speech_cloud_dbfs = db_pwr(dt_sp_sq / (double)dt_frames);
        out->dt_echo_cloud_dbfs   = db_pwr(dt_ec_sq / (double)dt_frames);
        out->ser_cloud_db         = out->dt_speech_cloud_dbfs - out->dt_echo_cloud_dbfs;
        out->speech_loss_db       = db_pwr(pre_sp_in_sq) - db_pwr(pre_sp_out_sq);
    }

    printf("[RES-EVAL %-24s] ", tag);
    if (!near_clip) {
        printf("PURE ul_mean=%.1fdBFS ul_max=%.1fdBFS gt50=%zu ul_far_only=%zums near_hops=%u pd=%u div=%u\n",
               out->ul_mean_dbfs, out->ul_max_dbfs, out->pure_gt50_frames, out->ul_open_far_only_ms,
               out->near_hops_pure, out->preduck_triggers, out->diverge_count);
    } else {
        printf("DT(%+3.0f) SER=%+5.1fdB sp_loss=%4.1fdB dt_sp=%.1f dt_ec=%.1f tail_gt50=%zu(max=%.1f) t1=%.0fms ul_far_only=%zums div=%u\n",
               near_dbfs, out->ser_cloud_db, out->speech_loss_db, out->dt_speech_cloud_dbfs,
               out->dt_echo_cloud_dbfs, out->tail_gt50_frames, out->tail_max_dbfs,
               out->tier1_lat_ms, out->ul_open_far_only_ms, out->diverge_count);
    }

    free(pb);
    orb_res_deinit(res);
    free(res);
}

/* ---- Test 2: Real 1.75C voice-female@r1 Hardware Captures (True ESP lin_esp + Adaptive PBFDAF) ---- */

static void test_real_175c_voice_female_r1_and_distinct_speakers(void)
{
    const char *art_root = getenv("ORB_ARTIFACTS_DIR");
    const char *home_dir = getenv("HOME");
    char dir[512];
    if (art_root && art_root[0]) {
        snprintf(dir, sizeof(dir), "%s/bringup/res-cal-20261213", art_root);
    } else if (home_dir && home_dir[0]) {
        snprintf(dir, sizeof(dir), "%s/self/orb-badge-artifacts/bringup/res-cal-20261213", home_dir);
    } else {
        snprintf(dir, sizeof(dir), "bringup/res-cal-20261213");
    }
    char p_m70[600], p_r70[600], p_l70[600], p_m100[600], p_r100[600], p_l100[600];
    char p_male[600], p_fem2[600];
    snprintf(p_m70,  sizeof p_m70,  "%s/r1_vol70_m12.wav", dir);
    snprintf(p_r70,  sizeof p_r70,  "%s/r1_vol70_ref.wav", dir);
    snprintf(p_l70,  sizeof p_l70,  "%s/r1_vol70_lin_esp.wav", dir);
    snprintf(p_m100, sizeof p_m100, "%s/r1_vol100_m12.wav", dir);
    snprintf(p_r100, sizeof p_r100, "%s/r1_vol100_ref.wav", dir);
    snprintf(p_l100, sizeof p_l100, "%s/r1_vol100_lin_esp.wav", dir);
    snprintf(p_male, sizeof p_male, "%s/male_barge1.wav", dir);
    snprintf(p_fem2, sizeof p_fem2, "%s/female2_barge1.wav", dir);

    size_t n_m70 = 0, n_r70 = 0, n_l70 = 0, n_m100 = 0, n_r100 = 0, n_l100 = 0, n_m = 0, n_f = 0;
    int16_t *m70  = load_wav_16k(p_m70, &n_m70);
    int16_t *r70  = load_wav_16k(p_r70, &n_r70);
    int16_t *l70  = load_wav_16k(p_l70, &n_l70);
    int16_t *m100 = load_wav_16k(p_m100, &n_m100);
    int16_t *r100 = load_wav_16k(p_r100, &n_r100);
    int16_t *l100 = load_wav_16k(p_l100, &n_l100);
    int16_t *male = load_wav_16k(p_male, &n_m);
    int16_t *fem2 = load_wav_16k(p_fem2, &n_f);

    if (!m70 || !r70 || !l70 || !m100 || !r100 || !l100 || !male || !fem2) {
        printf("[RES-T2] archived real 1.75C voice-female@r1 WAVs not present in %s -> skipping HW-WAV subtest\n", dir);
        free(m70); free(r70); free(l70); free(m100); free(r100); free(l100); free(male); free(fem2);
        return;
    }

    size_t n70 = n_m70 < n_r70 ? n_m70 : n_r70; if (n_l70 < n70) n70 = n_l70;
    size_t n100 = n_m100 < n_r100 ? n_m100 : n_r100; if (n_l100 < n100) n100 = n_l100;
    n70 &= ~511ULL; n100 &= ~511ULL;

    /* Trim leading silence from male & fem2 clips, use 1.60 s (25,600 samples) */
    size_t m_trim = 128U, f_trim = 256U;
    size_t m_len = (n_m > m_trim + 25600U) ? 25600U : (n_m - m_trim);
    size_t f_len = (n_f > f_trim + 25600U) ? 25600U : (n_f - f_trim);
    size_t ns = 24U * 512U; /* 0.768 s in, leaving ~2.7 s clean tail after speech end */

    res_decomp_metrics_t m;

    /* 1. Pure playback on real 1.75C ESP lin_esp truth AND adaptive PBFDAF */
    run_res_decomp_eval("r1_v70_PURE_esp",  m70,  r70,  l70,  n70,  NULL, 0, 0, 0, true, &m);
    CHECK(m.pure_gt50_frames == 0U && m.ul_mean_dbfs <= -58.0 &&
          m.ul_open_far_only_ms == 0U && m.near_hops_pure == 0U && m.preduck_triggers == 0U && m.diverge_count == 0U,
          "r1 vol70 PURE (ESP truth) must have 0 frames>-50, ul<=-58, ul_far_only=0, near=0");

    run_res_decomp_eval("r1_v100_PURE_esp", m100, r100, l100, n100, NULL, 0, 0, 0, true, &m);
    CHECK(m.pure_gt50_frames == 0U && m.ul_mean_dbfs <= -58.0 &&
          m.ul_open_far_only_ms == 0U && m.near_hops_pure == 0U && m.preduck_triggers == 0U && m.diverge_count == 0U,
          "r1 vol100 PURE (ESP truth) must have 0 frames>-50, ul<=-58, ul_far_only=0, near=0");

    run_res_decomp_eval("r1_v100_PURE_adap", m100, r100, NULL, n100, NULL, 0, 0, 0, true, &m);
    CHECK(m.pure_gt50_frames == 0U && m.ul_mean_dbfs <= -58.0 &&
          m.ul_open_far_only_ms == 0U && m.near_hops_pure == 0U && m.preduck_triggers == 0U && m.diverge_count == 0U,
          "r1 vol100 PURE (adaptive PBFDAF) must have 0 frames>-50, ul<=-58, ul_far_only=0, near=0");

    /* 2. Distinct-speaker double-talk (-44 / -40 / -36 dBFS) with online adaptive PBFDAF (NO oracle!) */
    const double lvls[3]     = { -44.0, -40.0, -36.0 };
    const double min_ser[3]  = {  12.0,  15.0,  18.0 };
    for (int k = 0; k < 3; k++) {
        char lbl[32];
        snprintf(lbl, sizeof lbl, "r1_v100_male_adap");
        run_res_decomp_eval(lbl, m100, r100, NULL, n100, male + m_trim, m_len, ns, lvls[k], true, &m);
        CHECK(m.ser_cloud_db >= min_ser[k] && m.tail_gt50_frames == 0U &&
              m.ul_open_far_only_ms == 0U && m.diverge_count == 0U,
              "r1 v100 male %.0fdB adaptive: SER>=+%.0fdB (got %+.1f), tail_gt50=0 (got %zu), ul_far_only=0",
              lvls[k], min_ser[k], m.ser_cloud_db, m.tail_gt50_frames);

        snprintf(lbl, sizeof lbl, "r1_v100_fem2_adap");
        run_res_decomp_eval(lbl, m100, r100, NULL, n100, fem2 + f_trim, f_len, ns, lvls[k], true, &m);
        CHECK(m.ser_cloud_db >= min_ser[k] && m.tail_gt50_frames == 0U &&
              m.ul_open_far_only_ms == 0U && m.diverge_count == 0U,
              "r1 v100 fem2 %.0fdB adaptive: SER>=+%.0fdB (got %+.1f), tail_gt50=0 (got %zu), ul_far_only=0",
              lvls[k], min_ser[k], m.ser_cloud_db, m.tail_gt50_frames);
    }

    /* 3. 50 ms & 75 ms desk knocks on real vol100 capture -> 0 Tier-1 pre-ducks, 0 diverge */
    const size_t knock_lens[2] = { 800U, 1200U };
    for (int kl = 0; kl < 2; kl++) {
        int16_t knock[1200] = {0};
        uint32_t rng = 0xDEAD1000U + (uint32_t)kl;
        for (size_t i = 0; i < knock_lens[kl]; i++) {
            double env = exp(-(double)i / (kl == 0 ? 180.0 : 260.0));
            knock[i] = clamp_i16(3800.0 * env * ((double)(int32_t)xorshift32(&rng) / 2147483648.0));
        }
        char lbl[32];
        snprintf(lbl, sizeof lbl, "r1_v100_knock_%ums", (unsigned)(knock_lens[kl] / 16U));
        run_res_decomp_eval(lbl, m100, r100, l100, n100, knock, knock_lens[kl], ns, -26.0, true, &m);
        CHECK(m.preduck_triggers == 0U && m.diverge_count == 0U && m.ul_open_far_only_ms == 0U,
              "desk knock %u ms must trigger 0 preducks & 0 diverge (pd=%u, div=%u)",
              (unsigned)(knock_lens[kl] / 16U), m.preduck_triggers, m.diverge_count);
    }

    /* 4. Distant office colleagues (-51 / -48 / -47 dBFS) during real vol100 playback -> 0 preducks, 0 ul_far_only */
    int16_t *coll = (int16_t *)calloc(n100, sizeof(int16_t));
    const double clvls[3] = { -51.0, -48.0, -47.0 };
    for (int k = 0; k < 3; k++) {
        gen_voiced_speech(coll, n100, clvls[k], 175.0, 0x77770001U + (uint32_t)k);
        /* Modulate distant colleague in short 350 ms bursts with pauses */
        for (size_t i = 0; i < n100; i++) {
            if ((i % 16000U) > 5600U) coll[i] = 0;
        }
        char lbl[32];
        snprintf(lbl, sizeof lbl, "r1_v100_coll_%.0fdB", clvls[k]);
        run_res_decomp_eval(lbl, m100, r100, l100, n100, coll, n100 - ns, ns, clvls[k], true, &m);
        CHECK(m.preduck_triggers == 0U && m.diverge_count == 0U && m.ul_open_far_only_ms == 0U,
              "distant colleague %.0fdB must trigger 0 preducks & 0 diverge (pd=%u, div=%u)",
              clvls[k], m.preduck_triggers, m.diverge_count);
    }
    free(coll);
    free(m70); free(r70); free(l70); free(m100); free(r100); free(l100); free(male); free(fem2);
}

/* ---- Test 3: Portable Synthetic Adaptive PBFDAF + Distinct-F0 Decomposition (always runs) ---- */

static void test_synthetic_adaptive_pbfdaf_distinct_speakers(void)
{
    const size_t len = 81920U; /* 5.12 s = 160 x 512 */
    int16_t *tts_raw = (int16_t *)calloc(len, sizeof(int16_t));
    int16_t *ref     = (int16_t *)calloc(len, sizeof(int16_t));
    int16_t *mic     = (int16_t *)calloc(len, sizeof(int16_t));
    int16_t *near_m  = (int16_t *)calloc(25600U, sizeof(int16_t));

    /* Far-end: female F0=245 Hz through production orb_voice_dsp (450 Hz HPF + 910 Hz notch + DRC) */
    gen_voiced_speech(tts_raw, len, -20.0, 245.0, 0xAA010001U);
    orb_voice_dsp_t vdsp;
    orb_voice_dsp_reset(&vdsp);
    /* Simple realistic room IR (23-sample delay + reflections + slight 2nd/3rd harmonic THD) */
    double hist[128] = {0};
    uint32_t rng = 0x55AA1234U;
    for (size_t i = 0; i < len; i++) {
        int16_t dac = orb_volume_soft_limit_i16(orb_voice_dsp_process(&vdsp, tts_raw[i]));
        double x = (double)dac / 32768.0 * 0.65;
        ref[i] = clamp_i16(x * 32768.0 * 0.55);
        memmove(hist + 1, hist, 127 * sizeof(double));
        hist[0] = x + 0.03 * x * x + 0.05 * x * x * x;
        double e = 0.35 * hist[23] - 0.14 * hist[41] + 0.07 * hist[68] - 0.03 * hist[105];
        double n = 0.00063 * rng_gauss(&rng); /* -64 dBFS desk noise floor */
        mic[i] = clamp_i16((e + n) * 32768.0);
    }

    /* Near-end: distinct male F0=125 Hz */
    gen_voiced_speech(near_m, 25600U, -20.0, 125.0, 0xBB020002U);

    res_decomp_metrics_t m;
    run_res_decomp_eval("synth_PURE_adap", mic, ref, NULL, len, NULL, 0, 0, 0, true, &m);
    CHECK(m.pure_gt50_frames == 0U && m.ul_mean_dbfs <= -56.0 &&
          m.ul_open_far_only_ms == 0U && m.near_hops_pure == 0U && m.diverge_count == 0U,
          "synthetic adaptive PURE must have 0 frames>-50, ul<=-56, ul_far_only=0, near=0");

    const double lvls[3] = { -44.0, -40.0, -36.0 };
    const double ser_min[3] = { 12.0, 15.0, 18.0 };
    for (int k = 0; k < 3; k++) {
        run_res_decomp_eval("synth_male_adap", mic, ref, NULL, len, near_m, 25600U, 24U * 512U, lvls[k], true, &m);
        CHECK(m.ser_cloud_db >= ser_min[k] && m.tail_gt50_frames == 0U &&
              m.ul_open_far_only_ms == 0U && m.diverge_count == 0U,
              "synthetic adaptive male %.0fdB: SER>=+%.0fdB (got %+.1f), tail_gt50=0 (got %zu)",
              lvls[k], ser_min[k], m.ser_cloud_db, m.tail_gt50_frames);
    }

    free(tts_raw); free(ref); free(mic); free(near_m);
}

/* ---- Test 4: Close-Talk Limiter, WS Reconnect reset_transients, M3 Anti-Self-Lock & Divergence ---- */

static void test_reconnect_transients_m3_fix_and_divergence(void)
{
    /* 1. WS reconnect orb_res_reset_transients preserves eta/nu/noise while clearing transients */
    orb_res_t *res = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_init(res);
    for (uint32_t b = 0; b < ORB_RES_BANDS; b++) {
        res->eta[b]    = 0.042f + 0.001f * (float)b;
        res->nu[b]     = 0.0025f;
        res->noise[b]  = 1.2e-8f;
        res->py_env[b] = 0.05f;
        res->px_env[b] = 0.08f;
        res->g_prev[b] = 0.05f;
    }
    res->mic_tail[10] = 0.5f;
    res->ola[20]      = 0.3f;
    res->near_streak_hops  = 9U;
    res->near_confirm_hops = 5U;

    orb_res_reset_transients(res);
    CHECK(res->mic_tail[10] == 0.0f && res->ola[20] == 0.0f &&
          res->py_env[0] == 0.0f && res->px_env[0] == 0.0f &&
          fabsf(res->g_prev[0] - 1.0f) < 1e-5f &&
          res->near_streak_hops == 0U && res->near_confirm_hops == 0U,
          "orb_res_reset_transients must clear tails, envelopes, g_prev, and near streaks");
    CHECK(fabsf(res->eta[5] - 0.047f) < 1e-6f && fabsf(res->nu[5] - 0.0025f) < 1e-6f &&
          fabsf(res->noise[5] - 1.2e-8f) < 1e-12f,
          "orb_res_reset_transients must preserve learned eta, nu, and noise floor");

    /* 2. Cold-start deepens G_min by -6 dB (to -36 dB) */
    int16_t mic[512], ref[512], lin[512], out[512];
    for (int i = 0; i < 512; i++) {
        double s = sin(2.0 * M_PI * 1000.0 * (double)i / 16000.0);
        ref[i] = clamp_i16(6000.0 * s);
        mic[i] = clamp_i16(5000.0 * s);
        lin[i] = clamp_i16(4500.0 * s); /* Unconverged echo */
    }
    orb_res_reset(res);
    orb_res_info_t ri;
    for (int b = 0; b < 4; b++) {
        orb_res_process_512_ex(res, mic, ref, lin, out, false, true, NULL, &ri);
    }
    double in_sq = 0.0, out_sq = 0.0;
    for (int i = 0; i < 512; i++) {
        in_sq  += (double)lin[i] * (double)lin[i];
        out_sq += (double)out[i] * (double)out[i];
    }
    double cold_atten_db = 10.0 * log10((out_sq + 1.0) / (in_sq + 1.0));
    CHECK(!ri.near_present && ri.far_active && ri.mean_gain_db <= -30.0f && cold_atten_db <= -30.0,
          "cold-start must suppress unconverged echo deeper than -30 dB and gate near_present=false (mean=%.1f dB, actual=%.1f dB)",
          (double)ri.mean_gain_db, cold_atten_db);
    orb_res_deinit(res);
    free(res);

    /* 3. M3 anti-self-lock & external-near divergence protection in orb_aec_post */
    orb_aec_post_t post;
    orb_aec_post_init(&post);
    post.cold_start = false;
    orb_aec_post_set_ext_near(&post, false);
    bool div_seen = false;
    uint32_t dtd_hits_on_echo = 0;
    /* Feed high-frequency (1200 Hz, ZERO vocal F0 in 90-320 Hz!) low-ERLE (1 dB) echo:
     * Under old 3521a74 M3 bug, bare erle<=9.5 opened Path A and blinded divergence!
     * With M3 fixed + ext_near=false, Path A must NOT self-lock AND divergence MUST fire! */
    for (int b = 0; b < 16; b++) {
        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * 1200.0 * (double)(b * 512 + i) / 16000.0);
            ref[i] = clamp_i16(6000.0 * s);
            mic[i] = clamp_i16(4000.0 * s);
            lin[i] = clamp_i16(3600.0 * s); /* ERLE = 0.9 dB, zero 90-320 Hz F0 */
        }
        orb_aec_post_info_t pi;
        orb_aec_post_process_512(&post, mic, ref, lin, NULL, true, 0.0f, &pi);
        dtd_hits_on_echo += pi.dtd_subblock_hits;
        if (pi.diverged) div_seen = true;
    }
    CHECK(dtd_hits_on_echo == 0U, "M3 fix: 1200 Hz low-ERLE echo with no F0 must NOT trigger Path A DTD (got %u)", dtd_hits_on_echo);
    CHECK(div_seen && post.diverge_count == 1U, "divergence protection must fire cleanly when ext_near=false (div=%u)", post.diverge_count);

    /* 4. -18 dBFS close-talk speech stays strictly < 29204 (-1.0 dBFS) */
    orb_uplink_dsp_t ul;
    orb_uplink_dsp_reset(&ul);
    int16_t loud[16000];
    gen_voiced_speech(loud, 16000U, -18.0, 145.0, 0xCC030003U);
    uint32_t lim_tot = 0U;
    for (size_t off = 0; off < 16000U; off += 320U) {
        uint32_t lim = 0U;
        orb_uplink_dsp_process_frame_ex(&ul, loud + off, 320U, true, true, &lim);
        lim_tot += lim;
    }
    int32_t pk = 0;
    for (size_t i = 0; i < 16000U; i++) {
        int32_t a = loud[i] < 0 ? -(int32_t)loud[i] : (int32_t)loud[i];
        if (a > pk) pk = a;
    }
    CHECK(pk < ORB_UPLINK_LIMITER_CEILING && lim_tot > 0U,
          "close-talk -18 dBFS peak must stay < 29204 with limiter active (pk=%d, lim=%u)", pk, lim_tot);

    /* 5. Dirty-memory (0xAB-poisoned malloc) orb_res_init -> process -> orb_res_reset -> orb_res_deinit */
    orb_res_t *dirty = (orb_res_t *)malloc(sizeof(orb_res_t));
    CHECK(dirty != NULL, "malloc(sizeof(orb_res_t)) for dirty-memory test must succeed");
    if (dirty) {
        memset(dirty, 0xAB, sizeof(*dirty));
        orb_res_init(dirty);
        CHECK(dirty->fft_io == NULL && dirty->fft_backend == NULL && dirty->hops == 0U && dirty->cold_start,
              "orb_res_init on 0xAB-poisoned memory must zero all fields and never preserve dirty pointers");
        int16_t z_in[512] = {0}, z_out[512] = {0};
        orb_res_info_t dri;
        orb_res_process_512(dirty, z_in, z_in, z_in, z_out, false, &dri);
        CHECK(dirty->hops == 2U && !dri.far_active && !dri.near_present,
              "orb_res_process_512 on dirty-memory-initialized instance must run cleanly");
        orb_res_reset(dirty);
        CHECK(dirty->hops == 0U && dirty->cold_start && dirty->fft_io == NULL && dirty->fft_backend == NULL,
              "orb_res_reset on live initialized instance must clear state cleanly");
        orb_res_deinit(dirty);
        free(dirty);
    }
    printf("[RES-T4 LIFECYCLE/M3/LIMITER] reset_transients=OK, dirty_init=OK, cold_start=%.1fdB, M3_echo_dtd=%u, div=%u, close_pk=%d(<29204)\n",
           (double)ri.mean_gain_db, dtd_hits_on_echo, post.diverge_count, pk);
}

int main(void)
{
    test_wola_perfect_reconstruction_and_silence();
    test_real_175c_voice_female_r1_and_distinct_speakers();
    test_synthetic_adaptive_pbfdaf_distinct_speakers();
    test_reconnect_transients_m3_fix_and_divergence();

    if (s_fail == 0) {
        printf("ALL test_res tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_res FAILED (%d failures).\n", s_fail);
    return 1;
}
