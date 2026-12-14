/*
 * Offline Full-Duplex Barge-In DSP & Hammerstein Desk Digital-Twin Test Suite
 *
 * Verifies Stages 1-5 and Hard Gates G1-G6 from:
 *   bargein-converged-spec-20261211.md
 *
 * Runs 100% silently on host (zero audio output, zero board interaction).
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

static int s_fail = 0;

#define CHECK(cond, fmt, ...)                                                        \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__,           \
                    ##__VA_ARGS__);                                                  \
            s_fail++;                                                                \
        }                                                                            \
    } while (0)

/* Minimal stubs required to link ui/orb_volume.c standalone */
orb_kv_err_t orb_platform_kv_get_i32_ex(const char *key, int32_t *out_val)
{
    (void)key; (void)out_val;
    return ORB_KV_NOT_FOUND;
}
orb_kv_err_t orb_platform_kv_set_i32_ex(const char *key, int32_t val)
{
    (void)key; (void)val;
    return ORB_KV_OK;
}
orb_kv_err_t orb_platform_kv_erase_ex(const char *key)
{
    (void)key;
    return ORB_KV_OK;
}
void orb_audio_play_set_volume(uint8_t percent) { (void)percent; }
uint8_t orb_audio_play_get_volume(void) { return 70; }

/* ---- Math & PRNG Utilities ---- */

static inline int16_t clamp_i16(double x)
{
    if (x >= 32767.0) return 32767;
    if (x <= -32768.0) return -32768;
    return (int16_t)(x >= 0.0 ? (x + 0.5) : (x - 0.5));
}

static uint32_t rng_next(uint32_t *s)
{
    uint32_t x = *s;
    if (x == 0U) x = 0x12345678U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static double rng_uniform(uint32_t *s)
{
    return ((double)(int32_t)rng_next(s)) / 2147483648.0;
}

static double rng_gauss(uint32_t *s)
{
    /* Sum of 6 uniforms -> smooth unit-variance approximation */
    double acc = 0.0;
    for (int i = 0; i < 6; i++) acc += rng_uniform(s);
    return acc * 0.7071067811865475; /* sqrt(1/2) */
}

static double rms_dbfs_i16(const int16_t *x, size_t n)
{
    if (!x || n == 0) return -100.0;
    double sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)x[i] / 32768.0;
        sq += v * v;
    }
    return 10.0 * log10(sq / (double)n + 1e-12);
}

static double peak_dbfs_i16(const int16_t *x, size_t n, int32_t *out_pk)
{
    int32_t pk = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t a = x[i] < 0 ? -(int32_t)x[i] : (int32_t)x[i];
        if (a > pk) pk = a;
    }
    if (out_pk) *out_pk = pk;
    return 20.0 * log10(((double)pk + 1e-6) / 32768.0);
}

static double pearson_corr_i16(const int16_t *a, const int16_t *b, size_t n)
{
    double ma = 0.0, mb = 0.0;
    for (size_t i = 0; i < n; i++) {
        ma += (double)a[i];
        mb += (double)b[i];
    }
    ma /= (double)n;
    mb /= (double)n;
    double num = 0.0, da = 0.0, db = 0.0;
    for (size_t i = 0; i < n; i++) {
        double xa = (double)a[i] - ma;
        double xb = (double)b[i] - mb;
        num += xa * xb;
        da  += xa * xa;
        db  += xb * xb;
    }
    double den = sqrt(da * db);
    return (den > 1e-12) ? (num / den) : 0.0;
}

/* ---- Radix-2 In-Place Cooley-Tukey FFT / IFFT ---- */

static void fft_radix2(double *re, double *im, size_t n, bool inverse)
{
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    for (size_t len = 2; len <= n; len <<= 1) {
        double ang = (inverse ? 2.0 : -2.0) * M_PI / (double)len;
        double wlen_r = cos(ang);
        double wlen_i = sin(ang);
        size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            for (size_t j = 0; j < half; j++) {
                size_t u = i + j;
                size_t v = u + half;
                double vr = re[v] * wr - im[v] * wi;
                double vi = re[v] * wi + im[v] * wr;
                re[v] = re[u] - vr;
                im[v] = im[u] - vi;
                re[u] += vr;
                im[u] += vi;
                double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }

    if (inverse) {
        double inv_n = 1.0 / (double)n;
        for (size_t i = 0; i < n; i++) {
            re[i] *= inv_n;
            im[i] *= inv_n;
        }
    }
}

/* ---- 4-Second Sliding-Window GCC-PHAT PNR (matches poc05 EstimateAlignmentWindow) ---- */

static double compute_gcc_phat_pnr(const int16_t *near, const int16_t *far, size_t count)
{
    /* Zero-pad to next power of 2 >= 2*count (64000 -> 131072) */
    size_t nfft = 1024;
    while (nfft < count * 2U) nfft <<= 1;

    double *nr = (double *)calloc(nfft, sizeof(double));
    double *ni = (double *)calloc(nfft, sizeof(double));
    double *fr = (double *)calloc(nfft, sizeof(double));
    double *fi = (double *)calloc(nfft, sizeof(double));
    if (!nr || !ni || !fr || !fi) {
        free(nr); free(ni); free(fr); free(fi);
        return 999.0;
    }

    for (size_t i = 0; i < count; i++) {
        nr[i] = (double)near[i] / 32768.0;
        fr[i] = (double)far[i] / 32768.0;
    }

    fft_radix2(nr, ni, nfft, false);
    fft_radix2(fr, fi, nfft, false);

    /* Cross-spectrum with PHAT whitening: (N * conj(F)) / (|N * conj(F)| + eps) */
    for (size_t k = 0; k < nfft; k++) {
        double cr = nr[k] * fr[k] + ni[k] * fi[k];
        double ci = ni[k] * fr[k] - nr[k] * fi[k];
        double mag = sqrt(cr * cr + ci * ci) + 1e-12;
        nr[k] = cr / mag;
        ni[k] = ci / mag;
    }

    fft_radix2(nr, ni, nfft, true);

    /* Search causal acoustic echo lag window [-160 .. +6400] (-10 ms .. +400 ms @ 16 kHz),
     * matching poc05 EstimateAlignmentWindow causal alignment search. */
    const int lag_min = -160;
    const int lag_max =  6400;
    double best_val = 0.0;
    int best_lag = 0;
    for (int lag = lag_min; lag <= lag_max; lag++) {
        size_t idx = (lag >= 0) ? (size_t)lag : (nfft + (size_t)lag);
        double v = fabs(nr[idx]);
        if (v > best_val) {
            best_val = v;
            best_lag = lag;
        }
    }

    double sq_noise = 0.0;
    size_t cnt_noise = 0;
    for (int lag = lag_min; lag <= lag_max; lag++) {
        if (abs(lag - best_lag) <= 16) continue;
        size_t idx = (lag >= 0) ? (size_t)lag : (nfft + (size_t)lag);
        double v = nr[idx];
        sq_noise += v * v;
        cnt_noise++;
    }
    double noise_rms = sqrt(sq_noise / (double)(cnt_noise ? cnt_noise : 1));
    double pnr = (noise_rms > 1e-12) ? (best_val / noise_rms) : 0.0;

    free(nr); free(ni); free(fr); free(fi);
    return pnr;
}

/* ---- Real 4-Partition Constrained PBFDAF (models esp_aec3_dlfft_process flen=4, B=512) ---- */

#define PBFDAF_B  512U
#define PBFDAF_N  1024U
#define PBFDAF_M  4U

typedef struct {
    double x_prev[PBFDAF_B];
    double X_re[PBFDAF_M][PBFDAF_N];
    double X_im[PBFDAF_M][PBFDAF_N];
    double W_re[PBFDAF_M][PBFDAF_N];      /* Shadow adaptive filter (fast tracking) */
    double W_im[PBFDAF_M][PBFDAF_N];
    double Wmain_re[PBFDAF_M][PBFDAF_N];  /* Main foreground filter (protected against DT/noise) */
    double Wmain_im[PBFDAF_M][PBFDAF_N];
    double px[PBFDAF_N];
    double res_ratio_ema;
    double em_ema;
    double es_ema;
} sim_pbfdaf_t;

static void sim_pbfdaf_init(sim_pbfdaf_t *af)
{
    memset(af, 0, sizeof(*af));
    for (size_t k = 0; k < PBFDAF_N; k++) {
        af->px[k] = 1e-4;
    }
    af->res_ratio_ema = 1.0;
    af->em_ema = 1.0;
    af->es_ema = 1.0;
}

static void sim_pbfdaf_process_512(sim_pbfdaf_t *af,
                                   const int16_t *mic_512,
                                   const int16_t *ref_512,
                                   int16_t *lin_512)
{
    double x_re[PBFDAF_N], x_im[PBFDAF_N];
    double ys_re[PBFDAF_N], ys_im[PBFDAF_N];
    double ym_re[PBFDAF_N], ym_im[PBFDAF_N];
    double e_re[PBFDAF_N], e_im[PBFDAF_N];
    double g_re[PBFDAF_N], g_im[PBFDAF_N];

    /* Shift reference frequency-domain delay line */
    for (int m = (int)PBFDAF_M - 1; m >= 1; m--) {
        memcpy(af->X_re[m], af->X_re[m - 1], sizeof(x_re));
        memcpy(af->X_im[m], af->X_im[m - 1], sizeof(x_im));
    }

    for (size_t i = 0; i < PBFDAF_B; i++) {
        x_re[i] = af->x_prev[i];
        x_im[i] = 0.0;
        double r = (double)ref_512[i] / 32768.0;
        x_re[PBFDAF_B + i] = r;
        x_im[PBFDAF_B + i] = 0.0;
        af->x_prev[i] = r;
    }
    fft_radix2(x_re, x_im, PBFDAF_N, false);
    memcpy(af->X_re[0], x_re, sizeof(x_re));
    memcpy(af->X_im[0], x_im, sizeof(x_im));

    /* Convolve both shadow filter W and foreground filter Wmain */
    memset(ys_re, 0, sizeof(ys_re));
    memset(ys_im, 0, sizeof(ys_im));
    memset(ym_re, 0, sizeof(ym_re));
    memset(ym_im, 0, sizeof(ym_im));
    for (size_t m = 0; m < PBFDAF_M; m++) {
        for (size_t k = 0; k < PBFDAF_N; k++) {
            double xr = af->X_re[m][k], xi = af->X_im[m][k];
            ys_re[k] += af->W_re[m][k] * xr - af->W_im[m][k] * xi;
            ys_im[k] += af->W_re[m][k] * xi + af->W_im[m][k] * xr;
            ym_re[k] += af->Wmain_re[m][k] * xr - af->Wmain_im[m][k] * xi;
            ym_im[k] += af->Wmain_re[m][k] * xi + af->Wmain_im[m][k] * xr;
        }
    }
    fft_radix2(ys_re, ys_im, PBFDAF_N, true);
    fft_radix2(ym_re, ym_im, PBFDAF_N, true);

    /* Overlap-save errors in second half */
    memset(e_re, 0, sizeof(e_re));
    memset(e_im, 0, sizeof(e_im));
    double blk_mic = 1e-10, blk_es = 1e-10, blk_em = 1e-10, blk_ref = 1e-10;
    for (size_t i = 0; i < PBFDAF_B; i++) {
        double m = (double)mic_512[i] / 32768.0;
        double es = m - ys_re[PBFDAF_B + i];
        double em = m - ym_re[PBFDAF_B + i];
        e_re[PBFDAF_B + i] = es;
        blk_mic += m * m;
        blk_es  += es * es;
        blk_em  += em * em;
        blk_ref += af->x_prev[i] * af->x_prev[i];
    }

    /* Two-path foreground update (models Ochiai/ESP-SR AEC_MODE_FD_HIGH_PERF shadow filter):
     * Copy shadow weights into main filter ONLY when shadow outperforms main on active far-end,
     * and reset diverged shadow back to main if noise/double-talk perturbs it. */
    if (blk_ref / (double)PBFDAF_B >= 1e-5) {
        af->es_ema = 0.70 * af->es_ema + 0.30 * blk_es;
        af->em_ema = 0.70 * af->em_ema + 0.30 * blk_em;
        if (blk_es < blk_em && af->es_ema < 0.98 * af->em_ema) {
            memcpy(af->Wmain_re, af->W_re, sizeof(af->W_re));
            memcpy(af->Wmain_im, af->W_im, sizeof(af->W_im));
            af->em_ema = af->es_ema;
        } else if (blk_es > 1.35 * blk_em && af->em_ema < 0.05 * blk_mic) {
            memcpy(af->W_re, af->Wmain_re, sizeof(af->W_re));
            memcpy(af->W_im, af->Wmain_im, sizeof(af->W_im));
            af->es_ema = af->em_ema;
        }
    }

    /* Output strictly from the protected foreground linear filter (or shadow if better this block) */
    bool use_shadow = (blk_es < blk_em);
    for (size_t i = 0; i < PBFDAF_B; i++) {
        double m = (double)mic_512[i] / 32768.0;
        double e = use_shadow ? (m - ys_re[PBFDAF_B + i]) : (m - ym_re[PBFDAF_B + i]);
        lin_512[i] = clamp_i16(e * 32768.0);
    }

    /* Skip shadow adaptation when reference is silent */
    if (blk_ref / (double)PBFDAF_B < 1e-6) {
        return;
    }

    double ratio = blk_es / blk_mic;
    double dt_scale = 1.0;
    if (af->res_ratio_ema < 0.08 && ratio > 3.0 * af->res_ratio_ema && ratio > 0.015) {
        dt_scale = 0.005;
    } else if (ratio < af->res_ratio_ema) {
        af->res_ratio_ema = 0.70 * af->res_ratio_ema + 0.30 * ratio;
        if (af->res_ratio_ema < 0.002) af->res_ratio_ema = 0.002;
    } else {
        af->res_ratio_ema = 0.98 * af->res_ratio_ema + 0.02 * ratio;
    }

    fft_radix2(e_re, e_im, PBFDAF_N, false);

    double p_tot_bin[PBFDAF_N];
    double mean_p = 0.0;
    for (size_t k = 0; k < PBFDAF_N; k++) {
        double p_tot = 0.0;
        for (size_t m = 0; m < PBFDAF_M; m++) {
            p_tot += af->X_re[m][k] * af->X_re[m][k] + af->X_im[m][k] * af->X_im[m][k];
        }
        p_tot_bin[k] = p_tot;
        af->px[k] = 0.65 * af->px[k] + 0.35 * p_tot;
        mean_p += af->px[k];
    }
    mean_p /= (double)PBFDAF_N;
    /* Variable-step-size (VSS) per-bin normalization: including |E[k]|^2 in the denominator
     * preserves full convergence speed across 450-8000 Hz while preventing uncorrelated near-end
     * or far-field colleague speech in the <450 Hz HPF stopband from corrupting filter weights. */
    const double reg = 0.0002 * mean_p + 0.008;

    const double mu_base = 0.72 * dt_scale;
    for (size_t m = 0; m < PBFDAF_M; m++) {
        for (size_t k = 0; k < PBFDAF_N; k++) {
            double e_pwr = e_re[k] * e_re[k] + e_im[k] * e_im[k];
            /* Below 280 Hz (deep inside Stage 1 4th-order 450 Hz HPF stopband), far-end reference
             * is -25..-45 dB down; extra VSS error weighting prevents uncorrelated F0 from perturbing W. */
            bool in_hpf_stopband = (k < 18U || k > PBFDAF_N - 18U);
            double e_w = in_hpf_stopband ? 3.5 : 0.6;
            double denom = (af->px[k] > p_tot_bin[k] ? af->px[k] : p_tot_bin[k]) + e_w * e_pwr + reg;
            double mu = mu_base / denom;
            double gr = af->X_re[m][k] * e_re[k] + af->X_im[m][k] * e_im[k];
            double gi = af->X_re[m][k] * e_im[k] - af->X_im[m][k] * e_re[k];
            g_re[k] = mu * gr;
            g_im[k] = mu * gi;
        }
        /* Constrain gradient to first B=512 causal taps */
        fft_radix2(g_re, g_im, PBFDAF_N, true);
        for (size_t i = PBFDAF_B; i < PBFDAF_N; i++) {
            g_re[i] = 0.0;
            g_im[i] = 0.0;
        }
        for (size_t i = 0; i < PBFDAF_B; i++) g_im[i] = 0.0;
        fft_radix2(g_re, g_im, PBFDAF_N, false);
        for (size_t k = 0; k < PBFDAF_N; k++) {
            af->W_re[m][k] += g_re[k];
            af->W_im[m][k] += g_im[k];
        }
    }
}

/* ---- Realistic Human-Like Speech, Far-Field Colleague, Office Noise & Desk Knock Generators ---- */

static void gen_human_speech(int16_t *dst, size_t n, double target_rms_dbfs,
                             double f0_base, uint32_t seed, bool with_pauses, bool lowpass_farfield)
{
    static const double kFormants[6][3] = {
        { 730.0, 1150.0, 2450.0 },
        { 360.0, 2250.0, 2980.0 },
        { 460.0,  980.0, 2220.0 },
        { 560.0, 1820.0, 2500.0 },
        { 620.0,  900.0, 2400.0 },
        { 410.0, 1650.0, 2650.0 },
    };
    static const double kBw[3]   = { 85.0, 125.0, 180.0 };
    static const double kGain[3] = { 1.00, 0.72,  0.42  };

    double *buf = (double *)calloc(n, sizeof(double));
    if (!buf) return;

    uint32_t rng = seed;
    double phase = 0.0;
    double y1[3] = {0}, y2[3] = {0};
    double lp_z1 = 0.0, lp_z2 = 0.0;
    double sq_active = 0.0;
    size_t n_active = 0;

    for (size_t i = 0; i < n; i++) {
        double t = (double)i / 16000.0;
        size_t cyc = 4480U; /* 280 ms syllable cycle */
        size_t pos = i % cyc;
        size_t syl = (i / cyc) % 6U;

        double f0 = f0_base + 32.0 * sin(2.0 * M_PI * 1.4 * t) +
                    14.0 * sin(2.0 * M_PI * 3.7 * t);
        phase += f0 / 16000.0;
        if (phase >= 1.0) phase -= 1.0;

        /* Glottal excitation with strong fundamental + harmonic comb (120-350 Hz + formants) */
        double glot = sin(2.0 * M_PI * phase) * 0.65
                    + ((phase < 0.14) ? sin(M_PI * phase / 0.14) : -0.14) * 0.85;
        double wn = rng_uniform(&rng);

        double exc = 0.0;
        bool is_active = true;
        if (with_pauses) {
            if (pos < 3200U) {
                /* Voiced nucleus (200 ms) */
                double env = 1.0;
                if (pos < 160U) env = (double)pos / 160.0;
                else if (pos > 3040U) env = (double)(3200U - pos) / 160.0;
                exc = (glot + 0.08 * wn) * env;
            } else if (pos < 3760U) {
                /* Unvoiced consonant / fricative burst (35 ms) */
                exc = 0.30 * wn;
            } else {
                is_active = false;
            }
        } else {
            exc = glot + 0.07 * wn;
        }

        double out = 0.0;
        for (int f = 0; f < 3; f++) {
            double r  = exp(-M_PI * kBw[f] / 16000.0);
            double a1 = -2.0 * r * cos(2.0 * M_PI * kFormants[syl][f] / 16000.0);
            double a2 = r * r;
            double y  = (1.0 - r) * exc - a1 * y1[f] - a2 * y2[f];
            y2[f] = y1[f];
            y1[f] = y;
            out += kGain[f] * y;
        }
        /* Normalize resonator output across syllables so every syllable matches target dBFS */
        static const double kSylNorm[6] = { 1.40, 0.72, 0.90, 1.08, 1.15, 0.85 };
        out *= kSylNorm[syl];
        /* Retain natural chest fundamental (120-260 Hz) radiated directly from vocal tract */
        out += 0.42 * (is_active ? sin(2.0 * M_PI * phase) : 0.0);

        if (lowpass_farfield) {
            /* 2.5 m off-axis air/desk attenuation: gentle 1.8 kHz 2nd-order LPF */
            lp_z1 = 0.45 * out + 0.55 * lp_z1;
            lp_z2 = 0.45 * lp_z1 + 0.55 * lp_z2;
            out = lp_z2;
        }

        buf[i] = out;
        if (is_active) {
            sq_active += out * out;
            n_active++;
        }
    }

    double cur_rms = sqrt(sq_active / (double)(n_active ? n_active : n));
    double tgt_rms = 32768.0 * pow(10.0, target_rms_dbfs / 20.0);
    double scale = (cur_rms > 1e-9) ? (tgt_rms / cur_rms) : 0.0;
    for (size_t i = 0; i < n; i++) {
        dst[i] = clamp_i16(buf[i] * scale);
    }
    free(buf);
}

static void gen_office_pink_noise(int16_t *dst, size_t n, double rms_dbfs, uint32_t seed)
{
    uint32_t rng = seed;
    double *buf = (double *)calloc(n, sizeof(double));
    if (!buf) return;
    double z1 = 0.0, sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        double w = rng_gauss(&rng);
        z1 = 0.72 * z1 + 0.693974 * w;
        buf[i] = z1;
        sq += z1 * z1;
    }
    double cur = sqrt(sq / (double)n);
    double tgt = 32768.0 * pow(10.0, rms_dbfs / 20.0);
    double sc  = (cur > 1e-9) ? (tgt / cur) : 0.0;
    for (size_t i = 0; i < n; i++) {
        dst[i] = clamp_i16(buf[i] * sc);
    }
    free(buf);
}

/* ---- Hammerstein Nonlinear 1511 Loudspeaker + 64 ms Desk Multipath RIR Digital Twin ---- */

#define DESK_RIR_LEN 1024U /* 64 ms @ 16 kHz */

typedef struct {
    double rir[DESK_RIR_LEN];
    double alpha2;
    double alpha3;
    double dac_gain;        /* +1.5 dB (1.1885) duplex or +6.0 dB (1.9953) legacy */
    double ref_scale;       /* Calibrates MIC3 to ~-16.5 dBFS @ +1.5 dB DAC */
    double rir_delay[DESK_RIR_LEN];
    size_t rir_pos;
    double dc_x1, dc_y1;    /* Speaker acoustic DC blocker (20 Hz) */
    double rc_z1;           /* MIC3 analog RC lead/shape filter */
    double ref_delay[8];
    size_t ref_dpos;
    uint32_t rng;
} desk_twin_t;

static void desk_twin_init(desk_twin_t *tw, double dac_gain_db, double alpha2, double alpha3,
                           double target_mic1_echo_dbfs, double ref_scale)
{
    memset(tw, 0, sizeof(*tw));
    tw->dac_gain  = pow(10.0, dac_gain_db / 20.0);
    tw->alpha2    = alpha2;
    tw->alpha3    = alpha3;
    tw->ref_scale = ref_scale;
    tw->rng       = 0xA1B2C3D4U;

    /* Build 64 ms desk multipath RIR calibrated to real Waveshare 1.75C hardware measurements:
     *   - Direct path @ 1.44 ms (23 samples, measured REF->MIC1/2 best=+0.54..+0.63 @ lag=+23)
     *   - 1.75C watch cavity resonance @ 910 Hz (+13 dB peak, 800-1050 Hz) + 3.45 kHz port mode
     *   - Desk reflection @ 4.2 ms (67 samples, -7 dB)
     *   - Monitor reflection @ 8.5 ms (136 samples, -12 dB)
     *   - Keyboard / chest scatter tail (12..58 ms, T60 ~ 180 ms)
     */
    tw->rir[23]  += 1.00;
    tw->rir[67]  += 0.4467;  /* -7 dB desk first reflection */
    tw->rir[136] += -0.2512; /* -12 dB monitor reflection */

    /* 1.75C cavity damped modal tail (910 Hz dominant cavity resonance & 3450 Hz secondary peak) */
    for (size_t m = 24; m < 224; m++) {
        double dt = (double)(m - 23) / 16000.0;
        tw->rir[m] += 0.34 * exp(-dt / 0.0030) * sin(2.0 * M_PI * 910.0 * dt)
                    + 0.14 * exp(-dt / 0.0018) * sin(2.0 * M_PI * 3450.0 * dt);
    }

    /* Diffuse desk/chest scatter tail (14..58 ms, T60 = 180 ms -> tau = 26 ms) */
    uint32_t r = 0x55AA33CCU;
    for (size_t m = 224; m < 928; m++) {
        double dt = (double)(m - 23) / 16000.0;
        double env = 0.045 * exp(-dt / 0.026);
        if ((m % 5U) == 0U || (m % 7U) == 0U) {
            tw->rir[m] += env * rng_uniform(&r);
        }
    }

    /* Normalize RIR L2 energy so Stage 1 voice DSP + -2.0 dB duplex DAC (~-11.0 dBFS active PA drive)
     * yields the exact hardware-calibrated target_mic1_echo_dbfs (-19.5 dBFS @ vol=100%, MIC=21 dB). */
    double e2 = 0.0;
    for (size_t m = 0; m < DESK_RIR_LEN; m++) e2 += tw->rir[m] * tw->rir[m];
    double target_coupling = pow(10.0, (target_mic1_echo_dbfs - (-11.0)) / 20.0);
    double norm = target_coupling / sqrt(e2);
    for (size_t m = 0; m < DESK_RIR_LEN; m++) {
        tw->rir[m] *= norm;
    }
}

static void desk_twin_step(desk_twin_t *tw, int16_t dac_pre_sample, double duck_gain,
                           int16_t *out_echo_mic, int16_t *out_ref_mic3)
{
    /* PA drive voltage normalized to [-1, +1] full scale (with optional ducking before DAC) */
    double v_pa = ((double)dac_pre_sample / 32768.0) * duck_gain * tw->dac_gain;

    /* Hardware MIC3 loopback taps PA electrical output BEFORE speaker cone nonlinearity */
    tw->rc_z1 = 0.92 * v_pa + 0.08 * tw->rc_z1;
    double ref_clean = tw->ref_scale * tw->rc_z1;
    double ref_n = ref_clean + 0.00025 * rng_gauss(&tw->rng); /* -72 dBFS ADC thermal noise */
    *out_ref_mic3 = clamp_i16(ref_n * 32768.0);

    /*
     * 1511 Speaker Hammerstein nonlinearity (2nd + 3rd harmonic excursion + soft PA clip):
     * Normalize `v_pa` to operating speech peak (~0.52 FS at +1.5 dB, ~0.88 FS at +6 dB)
     * so `alpha2/alpha3` deliver the exact calibrated acoustic THD on real speech waveforms.
     */
    const double u_scale = 0.52;
    double u = v_pa / u_scale;
    if (tw->alpha3 > 0.25) {
        /* Legacy +6 dB overdrive compresses 3.3V NS4150B rails */
        u = tanh(0.95 * u) / 0.95;
    }
    double v_nl = (u + tw->alpha2 * u * u - tw->alpha3 * u * u * u) * u_scale;

    /* Acoustic DC blocker (speaker air coupling cannot radiate DC from u^2) */
    double v_spk = v_nl - tw->dc_x1 + 0.992 * tw->dc_y1;
    tw->dc_x1 = v_nl;
    tw->dc_y1 = v_spk;

    /* Convolve with 64 ms desk multipath RIR */
    tw->rir_delay[tw->rir_pos] = v_spk;
    double echo = 0.0;
    size_t idx = tw->rir_pos;
    for (size_t m = 0; m < DESK_RIR_LEN; m++) {
        echo += tw->rir[m] * tw->rir_delay[idx];
        idx = (idx == 0U) ? (DESK_RIR_LEN - 1U) : (idx - 1U);
    }
    tw->rir_pos = (tw->rir_pos + 1U) % DESK_RIR_LEN;

    *out_echo_mic = clamp_i16(echo * 32768.0);
}

/* Measure exact 1 kHz harmonic THD of our Hammerstein polynomial to verify calibration */
static double measure_hammerstein_thd_pct(double alpha2, double alpha3)
{
    const size_t N = 4096;
    double *re = (double *)calloc(N, sizeof(double));
    double *im = (double *)calloc(N, sizeof(double));
    /* Bin 256 @ 16 kHz -> 1000 Hz exact integer cycle */
    const size_t k1 = 256;
    for (size_t i = 0; i < N; i++) {
        double u = sin(2.0 * M_PI * (double)k1 * (double)i / (double)N);
        if (alpha3 > 0.25) u = tanh(1.15 * u) / 1.15;
        re[i] = u + alpha2 * u * u - alpha3 * u * u * u;
    }
    fft_radix2(re, im, N, false);
    double p1 = re[k1] * re[k1] + im[k1] * im[k1];
    double ph = 0.0;
    for (size_t h = 2; h <= 7; h++) {
        size_t kh = k1 * h;
        ph += re[kh] * re[kh] + im[kh] * im[kh];
    }
    free(re); free(im);
    return 100.0 * sqrt(ph / (p1 + 1e-12));
}

/* ---- Stage 2, 3, 4 Focused Unit Tests ---- */

static void test_stage2_m12_combiner(void)
{
    orb_m12_combiner_t comb;
    orb_m12_combiner_reset(&comb);

    int16_t m1[512], m2[512], out[512];
    uint32_t rng = 0x11223344U;

    /* 1. In-phase dual mics with uncorrelated noise -> enables LTI sum after 8 valid blocks */
    bool decided = false;
    for (int b = 0; b < 8; b++) {
        for (int i = 0; i < 512; i++) {
            double sig = 1200.0 * sin(2.0 * M_PI * 500.0 * (double)(b * 512 + i) / 16000.0);
            m1[i] = clamp_i16(sig + 150.0 * rng_gauss(&rng));
            m2[i] = clamp_i16(sig + 150.0 * rng_gauss(&rng));
        }
        bool just = false;
        (void)orb_m12_combiner_process(&comb, m1, m2, out, 512, &just);
        if (b < 7) CHECK(!just, "m12 must not decide before 8th valid block");
        else       decided = just;
    }
    CHECK(decided && comb.decided && comb.use_sum && comb.rho_12 >= 0.90f,
          "in-phase dual mics must enable LTI sum (rho=%.3f)", (double)comb.rho_12);

    /* Verify +3 dB uncorrelated noise reduction with LTI sum active */
    double n1_sq = 0.0, out_sq = 0.0;
    for (int i = 0; i < 512; i++) {
        m1[i] = clamp_i16(400.0 * rng_gauss(&rng));
        m2[i] = clamp_i16(400.0 * rng_gauss(&rng));
        n1_sq += (double)m1[i] * (double)m1[i];
    }
    bool sum_on = orb_m12_combiner_process(&comb, m1, m2, out, 512, NULL);
    for (int i = 0; i < 512; i++) out_sq += (double)out[i] * (double)out[i];
    double nr_db = 10.0 * log10(n1_sq / (out_sq + 1e-6));
    CHECK(sum_on && nr_db > 2.0 && nr_db < 4.2,
          "LTI dual-mic sum gives ~3 dB uncorrelated noise reduction (got %.2f dB)", nr_db);

    /* 2. Inverted / blocked MIC2 -> rho < 0.55 falls back seamlessly to single MIC1 */
    orb_m12_combiner_reset(&comb);
    decided = false;
    for (int b = 0; b < 8; b++) {
        for (int i = 0; i < 512; i++) {
            double sig = 1200.0 * sin(2.0 * M_PI * 500.0 * (double)(b * 512 + i) / 16000.0);
            m1[i] = clamp_i16(sig);
            m2[i] = clamp_i16(-sig); /* inverted polarity */
        }
        bool just = false;
        (void)orb_m12_combiner_process(&comb, m1, m2, out, 512, &just);
        if (b == 7) decided = just;
    }
    CHECK(decided && comb.decided && !comb.use_sum && comb.rho_12 < 0.0f,
          "inverted MIC2 must fall back to single MIC1 (rho=%.3f)", (double)comb.rho_12);
    CHECK(memcmp(out, m1, sizeof(out)) == 0, "fallback output must be exact MIC1 copy");
    printf("[STAGE2] M12 combiner PASS: in_phase_NR=%.2f dB, inverted_fallback=OK\n", nr_db);
}

static void test_stage3_silence_coldstart_and_divergence(void)
{
    orb_aec_post_t post;
    orb_aec_post_init(&post);

    int16_t mic[512], ref[512], lin[512], out[512];
    orb_aec_post_info_t info;

    /* 1. Pure silence playback exemption (P_ref < -52 dBFS) -> bit-exact passthrough, 0 CNG */
    memset(ref, 0, sizeof(ref));
    for (int i = 0; i < 512; i++) {
        lin[i] = (int16_t)(600.0 * sin(2.0 * M_PI * 300.0 * (double)i / 16000.0));
        mic[i] = lin[i];
    }
    orb_aec_post_process_512(&post, mic, ref, lin, out, false, 0.0f, &info);
    CHECK(memcmp(out, lin, sizeof(out)) == 0, "pure silence playback must be 100%% bit-exact passthrough");
    CHECK(fabsf(info.cur_gain - 1.0f) < 1e-4f, "silence gain must be 1.0f");

    /* 2. Cold-start protection: -18 dB (0.125f) floor, exits early after 160 ms of ERLE >= 12 dB */
    orb_aec_post_init(&post);
    CHECK(post.cold_start, "post-filter starts in cold-start protection");
    for (int b = 0; b < 10; b++) {
        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * 1000.0 * (double)(b * 512 + i) / 16000.0);
            ref[i] = clamp_i16(6000.0 * s);  /* ~-18 dBFS */
            mic[i] = clamp_i16(4000.0 * s);  /* ~-21 dBFS */
            lin[i] = clamp_i16(400.0 * s);   /* ERLE = 20 dB >= 12 dB */
        }
        orb_aec_post_process_512(&post, mic, ref, lin, out, true, 0.0f, &info);
        if (b == 1) {
            CHECK(info.cold_start, "still in cold-start before 160 ms ERLE>=12 dB");
        }
    }
    CHECK(!post.cold_start, "cold-start must exit early once ERLE>=12 dB holds for 160 ms");

    /* 3. Divergence protection: ERLE < 8 dB for > 300 ms triggers diverged + -18 dB clamp */
    bool div_seen = false;
    for (int b = 0; b < 15; b++) { /* 15 x 32 ms = 480 ms */
        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * 1200.0 * (double)(b * 512 + i) / 16000.0);
            ref[i] = clamp_i16(6000.0 * s);
            mic[i] = clamp_i16(4000.0 * s);
            lin[i] = clamp_i16(3600.0 * s); /* ERLE = 0.9 dB < 8 dB (diverged!) */
        }
        orb_aec_post_process_512(&post, mic, ref, lin, out, true, 0.0f, &info);
        if (info.diverged) div_seen = true;
    }
    CHECK(div_seen && post.diverge_count == 1U,
          "divergence >300 ms must set diverged=true and increment diverge_count");
    CHECK(post.cur_gain < 0.20f, "diverged far-only gain must clamp toward -18 dB (got %.3f)",
          (double)post.cur_gain);

    /* Recovery notification re-enters cold-start cleanly, clears ref env/hist, preserves diverge_count */
    orb_aec_post_notify_aec_reset(&post);
    CHECK(post.cold_start && !post.diverged && post.diverge_count == 1U,
          "aec reset re-enters cold-start while preserving diverge_count");
    CHECK(post.p_ref_env <= 1e-9f && post.ref_pwr_hist[0] == 0.0f && post.ref_pwr_hist[3] == 0.0f,
          "aec reset must clear stale p_ref_env and ref_pwr_hist (got p_ref_env=%.3e)",
          (double)post.p_ref_env);

    /* 4. Suggestion 3: orb_aec_post_reset_transients clears transient holds while keeping learned trackers */
    post.cold_start = false;
    post.p_noise = 2.5e-6f;
    post.kappa1 = 0.0021f;
    post.p_low_noise = 5.0e-7f;
    post.kappa_low = 0.0004f;
    post.p_ref_env = 0.02f;
    post.ref_pwr_hist[0] = 0.02f;
    post.dtd_hold_subs = 25U;
    post.tier1_streak = 12U;
    post.diverge_subs = 18U;
    post.cur_gain = 0.25f;
    orb_aec_post_reset_transients(&post);
    CHECK(!post.cold_start && post.p_ref_env <= 1e-9f && post.ref_pwr_hist[0] == 0.0f &&
          post.dtd_hold_subs == 0U && post.tier1_streak == 0U && post.diverge_subs == 0U &&
          fabsf(post.cur_gain - 1.0f) < 1e-4f,
          "reset_transients clears envelope/hold/streak/gain and keeps cold_start=false");
    CHECK(fabsf(post.p_noise - 2.5e-6f) < 1e-9f && fabsf(post.kappa1 - 0.0021f) < 1e-6f &&
          fabsf(post.p_low_noise - 5.0e-7f) < 1e-9f && fabsf(post.kappa_low - 0.0004f) < 1e-6f &&
          post.diverge_count == 1U,
          "reset_transients preserves learned p_noise/kappa1/p_low_noise/kappa_low/diverge_count");

    /* 5. Blocker 1 direct numerical reproduction: 1.0 s converged playback (-16.5 dBFS MIC3,
     * ERLE = 25 dB) -> abrupt stop into -58 dBFS silence must NEVER false-trigger divergence,
     * AND quiet/Tier-2-ducked echo near ambient floor must NEVER false-trigger divergence. */
    orb_aec_post_init(&post);
    uint32_t rng = 0x31415926U;
    for (int b = 0; b < 32; b++) { /* 1.024 s converged playback */
        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * 950.0 * (double)(b * 512 + i) / 16000.0);
            ref[i] = clamp_i16(6950.0 * s);  /* -16.5 dBFS RMS */
            mic[i] = clamp_i16(5200.0 * s + 41.0 * rng_gauss(&rng)); /* -19.0 dBFS */
            lin[i] = clamp_i16(290.0 * s + 41.0 * rng_gauss(&rng));  /* ERLE ~25 dB */
        }
        orb_aec_post_process_512(&post, mic, ref, lin, out, true, 0.0f, &info);
    }
    CHECK(!post.cold_start && post.diverge_count == 0U,
          "converged playback exited cold-start with 0 diverge");
    int silent_blocks_to_exempt = -1;
    for (int b = 0; b < 32; b++) { /* 1.024 s abrupt silence (-72 dBFS ref, -58 dBFS mic/lin) */
        for (int i = 0; i < 512; i++) {
            ref[i] = clamp_i16(8.0 * rng_gauss(&rng));
            int16_t amb = clamp_i16(41.0 * rng_gauss(&rng));
            mic[i] = amb;
            lin[i] = amb;
        }
        orb_aec_post_process_512(&post, mic, ref, lin, out, false, 0.0f, &info);
        CHECK(!info.diverged, "abrupt stop into silence must NEVER report diverged (block %d)", b);
        if (silent_blocks_to_exempt < 0 && post.p_ref_env < 6.3095734e-6f) {
            silent_blocks_to_exempt = b + 1;
        }
    }
    CHECK(post.diverge_count == 0U, "abrupt stop must keep diverge_count == 0 (got %u)",
          (unsigned)post.diverge_count);
    CHECK(silent_blocks_to_exempt > 0 && silent_blocks_to_exempt <= 6,
          "p_ref_env must decay to ref_silent (<-52 dBFS) within <= 192 ms (got %d blocks)",
          silent_blocks_to_exempt);

    /* Low-volume / Tier-2-ducked playback where mic echo is near noise floor (p_mic <= 16*p_noise) */
    for (int b = 0; b < 20; b++) { /* 640 ms */
        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * 1000.0 * (double)(b * 512 + i) / 16000.0);
            ref[i] = clamp_i16(700.0 * s); /* ~-36 dBFS (> -38 dBFS) */
            int16_t amb = clamp_i16(41.0 * rng_gauss(&rng));
            mic[i] = clamp_i16(60.0 * s + (double)amb); /* ~-53 dBFS, near ambient floor */
            lin[i] = amb; /* Perfect AEC, yet p_mic/p_lin < +8 dB physically */
        }
        orb_aec_post_process_512(&post, mic, ref, lin, out, true, 0.0f, &info);
        CHECK(!info.diverged, "low-volume playback near noise floor must NOT false-trigger divergence");
    }
    CHECK(post.diverge_count == 0U, "low-volume playback must keep diverge_count == 0");

    printf("[STAGE3] Silence passthrough + cold-start + divergence + abrupt-stop + warm-reuse PASS\n");
}

static void test_stage4_preduck_controller(void)
{
    orb_preduck_ctrl_t ctrl;
    orb_preduck_ctrl_reset(&ctrl);
    bool trig = false, fexp = false;

    /* 1. Trigger local Tier-1 pre-duck (-10 dB = 0.3162278f), expire unconfirmed after 650 ms */
    float g = orb_preduck_ctrl_step(&ctrl, true, true, true, 1000U, &trig, &fexp);
    CHECK(trig && !fexp && fabsf(g - ORB_PREDUCK_LOCAL_GAIN) < 1e-4f,
          "Tier-1 triggers at ORB_PREDUCK_LOCAL_GAIN (-10 dB)");

    /* Still held before 650 ms even if local DTD ends */
    g = orb_preduck_ctrl_step(&ctrl, true, false, false, 1500U, &trig, &fexp);
    CHECK(!trig && !fexp && fabsf(g - ORB_PREDUCK_LOCAL_GAIN) < 1e-4f, "Tier-1 holds until 650 ms");

    /* Restores at 650 ms when local DTD ended without server confirm -> counts false #1 */
    g = orb_preduck_ctrl_step(&ctrl, true, false, false, 1650U, &trig, &fexp);
    CHECK(!trig && fexp && fabsf(g - 1.0f) < 1e-4f && ctrl.false_count == 1U,
          "Tier-1 restores at 650 ms and counts unconfirmed false #1");
    CHECK(fabsf(orb_preduck_ctrl_get_boost_db(&ctrl, 1650U)) < 1e-4f, "no +2 dB boost after 1 false");

    /* 2nd and 3rd unconfirmed within 15 s -> activates +2.0 dB boost for 30 s */
    (void)orb_preduck_ctrl_step(&ctrl, true, true, true, 4000U, &trig, &fexp);
    (void)orb_preduck_ctrl_step(&ctrl, true, false, false, 4700U, &trig, &fexp);
    (void)orb_preduck_ctrl_step(&ctrl, true, true, true, 9000U, &trig, &fexp);
    (void)orb_preduck_ctrl_step(&ctrl, true, false, false, 9700U, &trig, &fexp);
    CHECK(ctrl.false_count == 3U, "3 unconfirmed expirations counted");
    CHECK(fabsf(orb_preduck_ctrl_get_boost_db(&ctrl, 10000U) - 2.0f) < 1e-4f,
          "3 unconfirmed within 15 s activates +2.0 dB Tier-1 threshold boost");
    CHECK(fabsf(orb_preduck_ctrl_get_boost_db(&ctrl, 39600U) - 2.0f) < 1e-4f,
          "+2.0 dB boost stays active for full 30 s");
    CHECK(fabsf(orb_preduck_ctrl_get_boost_db(&ctrl, 39800U)) < 1e-4f,
          "+2.0 dB boost expires after 30 s");

    /* Server confirmation yields ownership cleanly and resets unconfirmed streak */
    g = orb_preduck_ctrl_step(&ctrl, true, true, true, 45000U, &trig, &fexp);
    CHECK(trig && fabsf(g - ORB_PREDUCK_LOCAL_GAIN) < 1e-4f, "new Tier-1 trigger");
    orb_preduck_ctrl_on_server_confirm(&ctrl);
    g = orb_preduck_ctrl_step(&ctrl, true, false, false, 45800U, &trig, &fexp);
    CHECK(!fexp && fabsf(g - 1.0f) < 1e-4f && ctrl.false_count == 3U,
          "server confirmation yields to Tier-2 without incrementing false_count");

    /* Blocker 3 regression: same-turn server_confirm -> server_release (e.g., no_response
     * recovery during ongoing TTS) MUST re-enable Tier-1 local pre-duck (-10 dB) cleanly! */
    g = orb_preduck_ctrl_step(&ctrl, true, true, true, 46200U, &trig, &fexp);
    CHECK(!trig && fabsf(g - 1.0f) < 1e-4f, "while server_confirmed=true, Tier-1 stays yielded");
    orb_preduck_ctrl_on_server_release(&ctrl);
    g = orb_preduck_ctrl_step(&ctrl, true, true, true, 46500U, &trig, &fexp);
    CHECK(trig && !fexp && fabsf(g - ORB_PREDUCK_LOCAL_GAIN) < 1e-4f,
          "after server_release in same playback turn, Tier-1 MUST re-trigger at -10 dB");
    printf("[STAGE4] Pre-duck controller (650 ms timeout, 3x/15s +2dB/30s, confirm/release) PASS\n");
}

/* ---- Full End-to-End Hammerstein Pipeline Runner ---- */

typedef struct {
    double erle_turn1_db;
    double erle_turn2_db;
    double uplink_rms_dbfs;
    double uplink_peak_dbfs;
    double max_gcc_pnr;
    uint32_t gate_open_frames;
    uint32_t preduck_triggers;
    uint32_t dtd_triggers;
    uint32_t diverge_resets;
    double dt_corr;
    double dt_open_latency_ms;
    double dt_first_syl_retention_pct;
    double preduck_latency_ms;
} pipeline_metrics_t;

static void run_full_duplex_sim(double dac_gain_db, double alpha2, double alpha3,
                                double target_echo_dbfs,
                                const int16_t *tts_downlink, size_t total_samples,
                                const int16_t *near_speech, size_t near_start, size_t near_len,
                                const int16_t *colleague,
                                double noise_dbfs,
                                bool enable_closed_loop_preduck,
                                pipeline_metrics_t *out)
{
    memset(out, 0, sizeof(*out));
    out->dt_open_latency_ms = -1.0;
    out->preduck_latency_ms = -1.0;

    orb_voice_dsp_t vdsp;
    orb_voice_dsp_reset(&vdsp);

    desk_twin_t twin;
    /* ref_scale = 0.34 calibrates MIC3 loopback (REF=30 dB PGA) to ~-22.0 dBFS @ -2.0 dB DAC,
     * matching real 1.75C measurements where M12 (-19.5 dBFS) sits ~+2.5 dB above REF (-22.0 dBFS). */
    desk_twin_init(&twin, dac_gain_db, alpha2, alpha3, target_echo_dbfs, 0.34);

    sim_pbfdaf_t af;
    sim_pbfdaf_init(&af);

    orb_aec_post_t post;
    orb_aec_post_init(&post);
    orb_aec_post_set_ext_near(&post, false);

    orb_res_t *res = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_init(res);

    orb_preduck_ctrl_t pd_ctrl;
    orb_preduck_ctrl_reset(&pd_ctrl);

    orb_uplink_dsp_t ul_dsp;
    orb_uplink_dsp_reset(&ul_dsp);

    int16_t *office_noise = (int16_t *)calloc(total_samples, sizeof(int16_t));
    int16_t *uplink_all   = (int16_t *)calloc(total_samples, sizeof(int16_t));
    int16_t *downlink_all = (int16_t *)calloc(total_samples, sizeof(int16_t));
    int16_t *post_all     = (int16_t *)calloc(total_samples, sizeof(int16_t));
    gen_office_pink_noise(office_noise, total_samples, noise_dbfs, 0x99887766U);

    int16_t mic_512[512], ref_512[512], lin_512[512], post_512[512];
    int16_t fifo[2048];
    uint8_t fifo_dtd[2048];
    size_t  fifo_len = 0;
    size_t  ul_pos = 0;

    double duck_gain = 1.0;
    double duck_target = 1.0;
    const double duck_down_step = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 480.0;
    const double duck_up_step   = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 2880.0;

    /* ERLE accumulators for Turn-1 (4..13 s) and Turn-2 (18..29 s) */
    double t1_mic_sq = 0.0, t1_lin_sq = 0.0;
    double t2_mic_sq = 0.0, t2_lin_sq = 0.0;
    /* Steady-state uplink stats (after initial 3.0 s convergence) */
    double ul_sq = 0.0;
    size_t ul_cnt = 0;
    int32_t ul_pk = 0;

    const size_t n_blocks = total_samples / 512U;
    for (size_t b = 0; b < n_blocks; b++) {
        const size_t base = b * 512U;
        bool block_has_play = false;

        for (size_t i = 0; i < 512U; i++) {
            size_t idx = base + i;
            int16_t tts_in = tts_downlink ? tts_downlink[idx] : 0;
            if (tts_in != 0) block_has_play = true;

            /* Stage 1 downlink DSP + C1 soft limiter */
            int16_t dac_pre = (tts_in != 0)
                            ? orb_volume_soft_limit_i16(orb_voice_dsp_process(&vdsp, tts_in))
                            : 0;
            downlink_all[idx] = dac_pre;

            /* Stage 4 smooth ducking ramp before DAC (MIC3 tracks identically) */
            if (duck_gain > duck_target) {
                duck_gain -= duck_down_step;
                if (duck_gain < duck_target) duck_gain = duck_target;
            } else if (duck_gain < duck_target) {
                duck_gain += duck_up_step;
                if (duck_gain > duck_target) duck_gain = duck_target;
            }

            int16_t echo_s = 0, ref_s = 0;
            desk_twin_step(&twin, dac_pre, duck_gain, &echo_s, &ref_s);
            ref_512[i] = ref_s;

            int32_t near_s = 0;
            if (near_speech && idx >= near_start && idx < near_start + near_len) {
                near_s = near_speech[idx - near_start];
            }
            int32_t coll_s = colleague ? colleague[idx] : 0;
            int32_t m_tot  = (int32_t)echo_s + near_s + coll_s + (int32_t)office_noise[idx];
            mic_512[i] = clamp_i16((double)m_tot);
        }

        /* Stage 3a: Pure linear FP32 PBFDAF (NO black-box NLP!) */
        sim_pbfdaf_process_512(&af, mic_512, ref_512, lin_512);

        /* Record linear ERLE in Turn-1 (4..13 s) and Turn-2 (18..29 s) */
        if (base >= 64000U && base < 208000U) {
            for (size_t i = 0; i < 512U; i++) {
                t1_mic_sq += (double)mic_512[i] * (double)mic_512[i];
                t1_lin_sq += (double)lin_512[i] * (double)lin_512[i];
            }
        } else if (base >= 288000U && base < 464000U) {
            for (size_t i = 0; i < 512U; i++) {
                t2_mic_sq += (double)mic_512[i] * (double)mic_512[i];
                t2_lin_sq += (double)lin_512[i] * (double)lin_512[i];
            }
        }

        /* Stage 3b: orb_aec_post pure info mode (NO scalar gate) + Stage 3c: 22-band Wiener RES */
        uint32_t now_ms = (uint32_t)((base * 1000ULL) / 16000ULL);
        float boost_db = orb_preduck_ctrl_get_boost_db(&pd_ctrl, now_ms);
        orb_aec_post_info_t pinfo;
        orb_aec_post_process_512(&post, mic_512, ref_512, lin_512, NULL,
                                 block_has_play, boost_db, &pinfo);

        orb_res_info_t rinfo;
        orb_res_process_512_ex(res, mic_512, ref_512, lin_512, post_512,
                               pinfo.dtd_near_active, pinfo.cold_start, NULL, &rinfo);
        orb_aec_post_set_ext_near(&post, rinfo.near_present);
        memcpy(post_all + base, post_512, sizeof(post_512));

        /* Mirror orb_hal_audio.c divergence recovery faithfully (Blocker 1 anti-blindspot) */
        if (pinfo.diverged) {
            out->diverge_resets++;
            sim_pbfdaf_init(&af);
            orb_aec_post_notify_aec_reset(&post);
            orb_res_reset(res);
        }

        /* Measure double-talk detection latency via RES near_present */
        if (near_speech && out->dt_open_latency_ms < 0.0 &&
            base + 512U > near_start && rinfo.near_present) {
            double lat_ms = ((double)(base + 512U) - (double)near_start) / 16.0;
            if (lat_ms < 0.0) lat_ms = 0.0;
            out->dt_open_latency_ms = lat_ms;
        }

        /* Stage 4: Tier-1 local coherent pre-duck */
        bool pd_trig = false, pd_false = false;
        float loc_g = orb_preduck_ctrl_step(&pd_ctrl, block_has_play,
                                            pinfo.tier1_preduck_req || rinfo.tier1_near_req,
                                            rinfo.near_present || pinfo.dtd_near_active,
                                            now_ms, &pd_trig, &pd_false);
        if (pd_trig) {
            out->preduck_triggers++;
            if (near_speech && out->preduck_latency_ms < 0.0 && base + 512U >= near_start) {
                out->preduck_latency_ms = ((double)(base + 512U) - (double)near_start) / 16.0;
            }
        }
        if (enable_closed_loop_preduck) {
            duck_target = (double)loc_g;
        }

        /* Reframe 512 -> 320 (20 ms) carrying per-hop near_present & far_active into Stage 5 orb_uplink_dsp */
        uint8_t flag_h0 = (uint8_t)((rinfo.hop_near[0] ? 1U : 0U) | (rinfo.hop_far[0] ? 2U : 0U));
        uint8_t flag_h1 = (uint8_t)((rinfo.hop_near[1] ? 1U : 0U) | (rinfo.hop_far[1] ? 2U : 0U));
        memcpy(fifo + fifo_len, post_512, 512U * sizeof(int16_t));
        memset(fifo_dtd + fifo_len, flag_h0, 256U);
        memset(fifo_dtd + fifo_len + 256U, flag_h1, 256U);
        fifo_len += 512U;

        while (fifo_len >= ORB_AUDIO_FRAME_SAMPLES) {
            bool frame_near = false;
            bool frame_far  = false;
            for (size_t k = 0; k < ORB_AUDIO_FRAME_SAMPLES; k++) {
                if (fifo_dtd[k] & 1U) frame_near = true;
                if (fifo_dtd[k] & 2U) frame_far  = true;
            }
            orb_uplink_dsp_process_frame_ex(&ul_dsp, fifo, ORB_AUDIO_FRAME_SAMPLES,
                                            frame_near, frame_far, NULL);
            if (ul_pos + ORB_AUDIO_FRAME_SAMPLES <= total_samples) {
                memcpy(uplink_all + ul_pos, fifo, ORB_AUDIO_FRAME_SAMPLES * sizeof(int16_t));
                if (ul_pos >= 48000U) { /* After 3 s startup */
                    if (ul_dsp.gate_open) out->gate_open_frames++;
                    for (size_t k = 0; k < ORB_AUDIO_FRAME_SAMPLES; k++) {
                        double v = (double)fifo[k] / 32768.0;
                        ul_sq += v * v;
                        int32_t a = fifo[k] < 0 ? -(int32_t)fifo[k] : (int32_t)fifo[k];
                        if (a > ul_pk) ul_pk = a;
                    }
                    ul_cnt += ORB_AUDIO_FRAME_SAMPLES;
                }
                ul_pos += ORB_AUDIO_FRAME_SAMPLES;
            }
            fifo_len -= ORB_AUDIO_FRAME_SAMPLES;
            if (fifo_len > 0U) {
                memmove(fifo, fifo + ORB_AUDIO_FRAME_SAMPLES, fifo_len * sizeof(int16_t));
                memmove(fifo_dtd, fifo_dtd + ORB_AUDIO_FRAME_SAMPLES, fifo_len);
            }
        }
    }

    out->dtd_triggers = post.dtd_trigger_count;
    if (t1_lin_sq > 1.0) out->erle_turn1_db = 10.0 * log10(t1_mic_sq / t1_lin_sq);
    if (t2_lin_sq > 1.0) out->erle_turn2_db = 10.0 * log10(t2_mic_sq / t2_lin_sq);
    if (ul_cnt > 0U) {
        out->uplink_rms_dbfs  = 10.0 * log10(ul_sq / (double)ul_cnt + 1e-12);
        out->uplink_peak_dbfs = 20.0 * log10(((double)ul_pk + 1e-6) / 32768.0);
    }

    /* 4-second sliding-window GCC-PHAT PNR against RAW original tts_downlink
     * (Suggestion 1: aligns verbatim with poc05 EstimateAlignmentWindow reference stream) */
    if (!near_speech && tts_downlink && total_samples >= 128000U) {
        double max_pnr = 0.0;
        for (size_t wstart = 64000U; wstart + 64000U <= ul_pos; wstart += 32000U) {
            /* Skip windows spanning the 2 s Turn-1/Turn-2 silent pause if far energy is low */
            double far_e = 0.0;
            for (size_t i = 0; i < 64000U; i++) {
                double f = (double)tts_downlink[wstart + i] / 32768.0;
                far_e += f * f;
            }
            if (far_e < 1.0) continue;
            double pnr = compute_gcc_phat_pnr(uplink_all + wstart, tts_downlink + wstart, 64000U);
            if (pnr > max_pnr) max_pnr = pnr;
        }
        out->max_gcc_pnr = max_pnr;
    }

    /* Double-talk fidelity & first-syllable energy retention (compensated for +256 WOLA delay) */
    if (near_speech && near_len >= 3200U && near_start + near_len + ORB_RES_HOP <= total_samples) {
        /* Measure waveform correlation over the active near-end utterance (after first 64 ms onset) */
        size_t corr_off = 1024U;
        out->dt_corr = pearson_corr_i16(post_all + near_start + ORB_RES_HOP + corr_off,
                                        near_speech + corr_off,
                                        near_len - corr_off);
        /* First-syllable (first 250 ms = 4000 samples) speech energy retention via projection onto clean ref */
        size_t syl_n = (near_len < 4000U) ? near_len : 4000U;
        double dot = 0.0, ref_sq = 0.0;
        for (size_t i = 0; i < syl_n; i++) {
            double s = (double)near_speech[i];
            double y = (double)post_all[near_start + ORB_RES_HOP + i];
            dot    += y * s;
            ref_sq += s * s;
        }
        double alpha_ret = (ref_sq > 1.0) ? (dot / ref_sq) : 0.0;
        if (alpha_ret < 0.0) alpha_ret = 0.0;
        if (alpha_ret > 1.0) alpha_ret = 1.0;
        out->dt_first_syl_retention_pct = 100.0 * alpha_ret * alpha_ret;
    }

    orb_res_deinit(res);
    free(res);
    free(office_noise);
    free(uplink_all);
    free(downlink_all);
    free(post_all);
}

/* ---- Hard Gates G1 - G6 ---- */

static void test_G1_pure_playback_and_legacy_comparison(void)
{
    /* Verify Hammerstein THD calibrations directly */
    double thd_nom = measure_hammerstein_thd_pct(0.030, 0.056);
    double thd_wst = measure_hammerstein_thd_pct(0.052, 0.100);
    double thd_old = measure_hammerstein_thd_pct(0.210, 0.420);
    CHECK(thd_nom > 1.9 && thd_nom < 2.5, "Stage 1 nominal THD must be ~2.2%% (got %.2f%%)", thd_nom);
    CHECK(thd_wst > 3.7 && thd_wst < 4.3, "Worst-case THD must be ~4.0%% (got %.2f%%)", thd_wst);
    CHECK(thd_old > 13.0 && thd_old < 18.0, "Legacy +6 dB THD must be ~15%% (got %.2f%%)", thd_old);

    /* 30 s TTS playback: Turn-1 (0..14 s) + 2 s pause (14..16 s) + Turn-2 (16..30 s) */
    const size_t total = 30U * 16000U;
    int16_t *tts = (int16_t *)calloc(total, sizeof(int16_t));
    gen_human_speech(tts, 14U * 16000U, -20.0, 210.0, 0xCAFE1111U, true, false);
    gen_human_speech(tts + 16U * 16000U, 14U * 16000U, -20.0, 195.0, 0xCAFE2222U, true, false);

    /* Legacy +6 dB / 15% THD baseline (proves why old firmware hit ~16 dB linear ERLE ceiling) */
    pipeline_metrics_t leg;
    run_full_duplex_sim(6.0, 0.210, 0.420, -14.5, tts, total, NULL, 0, 0, NULL, -58.0, false, &leg);

    /* G1 Nominal: Hardware-calibrated Stage 1 (vol=100% -> -2.0 dB DAC, MIC=21 dB, REF=30 dB,
     * post-DRC -8 dB @ 910 Hz notch, 4th-order 450 Hz HPF, THD = 2.2%, real quiet floor -63.8 dBFS) */
    pipeline_metrics_t nom;
    run_full_duplex_sim(-2.0, 0.030, 0.056, -19.5, tts, total, NULL, 0, 0, NULL, -63.8, true, &nom);

    /* G1 Stress: Worst-case THD = 4.0% + office murmur -58 dBFS */
    pipeline_metrics_t wst;
    run_full_duplex_sim(-2.0, 0.052, 0.100, -19.5, tts, total, NULL, 0, 0, NULL, -58.0, true, &wst);

    printf("[G1-LEGACY] +6.0dB THD=%.1f%%: Turn1_ERLE=%.2f dB, Turn2_ERLE=%.2f dB\n",
           thd_old, leg.erle_turn1_db, leg.erle_turn2_db);
    printf("[G1-NOM   ] -2.0dB THD=%.1f%%: Turn1_ERLE=%.2f dB, Turn2_ERLE=%.2f dB, "
           "UL_RMS=%.2f dBFS, UL_PK=%.2f dBFS, max_GCC_PNR(raw)=%.2f, gate_open=%u, preduck_false=%u, div=%u\n",
           thd_nom, nom.erle_turn1_db, nom.erle_turn2_db,
           nom.uplink_rms_dbfs, nom.uplink_peak_dbfs, nom.max_gcc_pnr,
           nom.gate_open_frames, nom.preduck_triggers, nom.diverge_resets);
    printf("[G1-STRESS] -2.0dB THD=%.1f%%: Turn1_ERLE=%.2f dB, Turn2_ERLE=%.2f dB, "
           "UL_RMS=%.2f dBFS, UL_PK=%.2f dBFS, max_GCC_PNR(raw)=%.2f, gate_open=%u, preduck_false=%u, div=%u\n",
           thd_wst, wst.erle_turn1_db, wst.erle_turn2_db,
           wst.uplink_rms_dbfs, wst.uplink_peak_dbfs, wst.max_gcc_pnr,
           wst.gate_open_frames, wst.preduck_triggers, wst.diverge_resets);

    CHECK(leg.erle_turn1_db < 19.0, "Legacy 15%% THD baseline must reproduce <19 dB ERLE cap (got %.2f)",
          leg.erle_turn1_db);
    CHECK(nom.erle_turn1_db >= 21.0 && nom.erle_turn2_db >= 21.0,
          "G1 nominal Turn-1 & Turn-2 ERLE_lin must be >= 21.0 dB (got %.2f / %.2f)",
          nom.erle_turn1_db, nom.erle_turn2_db);
    CHECK(nom.uplink_rms_dbfs <= -54.0,
          "G1 nominal pure-playback uplink RMS must be <= -54.0 dBFS (got %.2f)", nom.uplink_rms_dbfs);
    CHECK(nom.uplink_peak_dbfs <= -43.0,
          "G1 nominal pure-playback uplink peak must be <= -43.0 dBFS (got %.2f)", nom.uplink_peak_dbfs);
    CHECK(nom.max_gcc_pnr < 5.2,
          "G1 nominal 4s GCC-PHAT PNR (raw TTS) must be < 5.2 (got %.2f)", nom.max_gcc_pnr);
    CHECK(nom.gate_open_frames == 0U && nom.preduck_triggers == 0U && nom.diverge_resets == 0U,
          "G1 nominal 30s playback must have 0 gate opens, 0 preducks, 0 diverge_resets (div=%u)",
          nom.diverge_resets);

    CHECK(wst.uplink_rms_dbfs <= -54.0,
          "G1 4%% THD stress uplink RMS must be <= -54.0 dBFS (got %.2f)", wst.uplink_rms_dbfs);
    CHECK(wst.uplink_peak_dbfs <= -43.0,
          "G1 4%% THD stress uplink peak must be <= -43.0 dBFS (got %.2f)", wst.uplink_peak_dbfs);
    CHECK(wst.max_gcc_pnr < 5.2,
          "G1 4%% THD stress 4s GCC-PHAT PNR (raw TTS) must be < 5.2 (got %.2f)", wst.max_gcc_pnr);
    CHECK(wst.gate_open_frames == 0U && wst.preduck_triggers == 0U && wst.diverge_resets == 0U,
          "G1 4%% THD stress must have 0 gate opens, 0 preducks, 0 diverge_resets (div=%u)",
          wst.diverge_resets);

    free(tts);
}

static void test_G2_G3_double_talk_and_desk_knock(void)
{
    const size_t total = 10U * 16000U; /* 10 s: 5 s convergence + 3 s double-talk + 2 s tail */
    const size_t dt_start = 5U * 16000U;
    const size_t dt_len   = 3U * 16000U;

    int16_t *tts  = (int16_t *)calloc(total, sizeof(int16_t));
    int16_t *near = (int16_t *)calloc(dt_len, sizeof(int16_t));
    gen_human_speech(tts, total, -20.0, 215.0, 0xBEEF0001U, true, false);

    /* G2: Soft natural desk double-talk (-44 / -42 / -40 / -38 dBFS @ MIC1/2=21 dB) */
    const double soft_levels[4]   = { -44.0, -42.0, -40.0, -38.0 };
    const double soft_min_corr[4] = {  0.85,  0.90,  0.92,  0.95 };
    for (int k = 0; k < 4; k++) {
        gen_human_speech(near, dt_len, soft_levels[k], 150.0, 0xFACE1001U + (uint32_t)k, false, false);
        pipeline_metrics_t m;
        run_full_duplex_sim(-2.0, 0.032, 0.060, -19.5, tts, total, near, dt_start, dt_len, NULL, -63.8, true, &m);
        printf("[G2 %.0fdBFS SER=%.1fdB] r=%.3f, open_lat=%.1f ms, first_syl_ret=%.1f%%, preduck=%u(%.1f ms), div=%u\n",
               soft_levels[k], soft_levels[k] - (-19.5), m.dt_corr, m.dt_open_latency_ms,
               m.dt_first_syl_retention_pct, m.preduck_triggers, m.preduck_latency_ms, m.diverge_resets);
        CHECK(m.dt_corr >= soft_min_corr[k] && m.diverge_resets == 0U,
              "G2 (%.0f dBFS) corr must be >= %.2f & 0 diverge (got %.3f, div=%u)",
              soft_levels[k], soft_min_corr[k], m.dt_corr, m.diverge_resets);
        CHECK(m.dt_open_latency_ms >= 0.0 && m.dt_open_latency_ms <= 80.0,
              "G2 (%.0f dBFS) DTD open latency must be <= 80 ms (got %.1f ms)",
              soft_levels[k], m.dt_open_latency_ms);
        CHECK(m.preduck_triggers >= 1U && m.preduck_latency_ms >= 96.0 && m.preduck_latency_ms <= 200.0,
              "G2 (%.0f dBFS) Tier-1 -10 dB pre-duck must engage in 96..200 ms (got %.1f ms, trig=%u)",
              soft_levels[k], m.preduck_latency_ms, m.preduck_triggers);
    }

    /* G2 Stress: -38 dBFS @ SER=-20 dB + -58 dBFS office murmur */
    gen_human_speech(near, dt_len, -38.0, 150.0, 0xFACE1001U, false, false);
    pipeline_metrics_t g2_20;
    run_full_duplex_sim(-2.0, 0.032, 0.060, -18.0, tts, total, near, dt_start, dt_len, NULL, -58.0, true, &g2_20);
    printf("[G2 -38dBFS SER=-20dB] r=%.3f, open_lat=%.1f ms, first_syl_ret=%.1f%%, preduck=%u(%.1f ms)\n",
           g2_20.dt_corr, g2_20.dt_open_latency_ms, g2_20.dt_first_syl_retention_pct,
           g2_20.preduck_triggers, g2_20.preduck_latency_ms);
    CHECK(g2_20.dt_corr >= 0.90 && g2_20.dt_open_latency_ms >= 0.0 && g2_20.dt_open_latency_ms <= 64.0 &&
          g2_20.dt_first_syl_retention_pct >= 35.0 && g2_20.diverge_resets == 0U &&
          g2_20.preduck_triggers >= 1U && g2_20.preduck_latency_ms <= 200.0,
          "G2 (-38 dBFS, SER=-20 dB stress) pass (r=%.3f, lat=%.1f, syl=%.1f%%, pd=%.1f, div=%u)",
          g2_20.dt_corr, g2_20.dt_open_latency_ms, g2_20.dt_first_syl_retention_pct,
          g2_20.preduck_latency_ms, g2_20.diverge_resets);

    /* G3: Normal double-talk at -34 / -30 / -26 dBFS (SER_in = -15 / -11 / -7 dB) */
    const double levels[3]   = { -34.0, -30.0, -26.0 };
    const double min_corr[3] = {  0.88,  0.93,  0.96 };
    for (int k = 0; k < 3; k++) {
        gen_human_speech(near, dt_len, levels[k], 155.0 + 10.0 * k, 0xFACE2000U + (uint32_t)k, false, false);
        pipeline_metrics_t m;
        run_full_duplex_sim(-2.0, 0.032, 0.060, -19.5, tts, total, near, dt_start, dt_len, NULL, -63.8, true, &m);
        printf("[G3 %.0fdBFS SER=%.0fdB] r=%.3f, open_lat=%.1f ms, first_syl_ret=%.1f%%, preduck=%u(%.1f ms), div=%u\n",
               levels[k], levels[k] - (-19.0), m.dt_corr, m.dt_open_latency_ms,
               m.dt_first_syl_retention_pct, m.preduck_triggers, m.preduck_latency_ms, m.diverge_resets);
        CHECK(m.dt_corr >= min_corr[k] && m.diverge_resets == 0U,
              "G3 (%.0f dBFS) corr must be >= %.2f & 0 diverge (got %.3f, div=%u)",
              levels[k], min_corr[k], m.dt_corr, m.diverge_resets);
        CHECK(m.preduck_triggers >= 1U && m.preduck_latency_ms >= 96.0 && m.preduck_latency_ms <= 200.0,
              "G3 (%.0f dBFS) Tier-1 -10 dB pre-duck must engage in 96..200 ms (got %.1f ms, trig=%u)",
              levels[k], m.preduck_latency_ms, m.preduck_triggers);
    }

    /* G3 Desk Knocks (< 80 ms transients: 50 ms & 75 ms must trigger 0 pre-ducks) */
    const size_t knock_lens[2] = { 800U, 1200U }; /* 50 ms, 75 ms */
    for (int kl = 0; kl < 2; kl++) {
        memset(near, 0, dt_len * sizeof(int16_t));
        uint32_t rng = 0xDEAD5555U + (uint32_t)kl;
        for (size_t i = 0; i < knock_lens[kl]; i++) {
            double env = exp(-(double)i / (kl == 0 ? 180.0 : 260.0));
            near[i] = clamp_i16(3800.0 * env * rng_uniform(&rng));
        }
        pipeline_metrics_t knock;
        run_full_duplex_sim(-2.0, 0.032, 0.060, -19.5, tts, total, near, dt_start, knock_lens[kl], NULL, -63.8, true, &knock);
        printf("[G3-KNOCK %ums] preduck_triggers=%u (must be 0), div=%u\n",
               (unsigned)(knock_lens[kl] / 16U), knock.preduck_triggers, knock.diverge_resets);
        CHECK(knock.preduck_triggers == 0U && knock.diverge_resets == 0U,
              "G3 <80 ms desk knock (%u ms) must trigger 0 pre-ducks & 0 diverge (got pd=%u, div=%u)",
              (unsigned)(knock_lens[kl] / 16U), knock.preduck_triggers, knock.diverge_resets);
    }

    free(tts);
    free(near);
}

static void test_G4_soft_sentence_tail_anti_S02(void)
{
    /*
     * 15 dB dynamic-span two-word phrases ("深圳的。嗯。"):
     *   Case A: Word 1 (500 ms @ -27.0 dBFS) + 250 ms silence + steady soft tail (300 ms @ -41.5 dBFS,
     *           >= -42.5 dBFS close hysteresis -> renews 360 ms hold indefinitely)
     *   Case B: Word 1 (500 ms @ -30.0 dBFS) + 250 ms silence + ultra-soft whisper tail (100 ms @ -45.0 dBFS,
     *           < -42.5 dBFS but 250+100=350 ms <= 360 ms hold window!)
     * In BOTH cases, orb_uplink_dsp gain fluctuation across the entire sentence MUST be 0.000 dB!
     */
    orb_uplink_dsp_t dsp;
    orb_uplink_dsp_reset(&dsp);

    const size_t word1_n = 8000U;  /* 500 ms */
    const size_t pause_n = 4000U;  /* 250 ms */
    const size_t tail_n  = 4800U;  /* 300 ms */
    const size_t tot_n   = word1_n + pause_n + tail_n;
    int16_t *pcm = (int16_t *)calloc(tot_n, sizeof(int16_t));

    /* Case A: -27 dBFS main word + 250 ms pause + -41.5 dBFS tail (14.5-15 dB span) */
    gen_human_speech(pcm, word1_n, -27.0, 160.0, 0x44441111U, false, false);
    for (size_t i = 0; i < tail_n; i++) {
        /* Steady voiced nasal "嗯" @ -41.8 dBFS RMS (amp = 377 -> RMS = 266.6 = -41.8 dBFS) */
        double t = (double)i / 16000.0;
        double s = 290.0 * sin(2.0 * M_PI * 165.0 * t)
                 + 210.0 * sin(2.0 * M_PI * 330.0 * t + 0.4)
                 + 120.0 * sin(2.0 * M_PI * 820.0 * t + 1.1);
        pcm[word1_n + pause_n + i] = clamp_i16(s);
    }

    double min_gain_a = 999.0, max_gain_a = -999.0;
    size_t frames_a = tot_n / ORB_AUDIO_FRAME_SAMPLES;
    for (size_t f = 0; f < frames_a; f++) {
        orb_uplink_dsp_process_frame(&dsp, pcm + f * ORB_AUDIO_FRAME_SAMPLES,
                                     ORB_AUDIO_FRAME_SAMPLES, NULL);
        if (f >= 1U) {
            double g_db = 20.0 * log10((double)dsp.cur_gain);
            if (g_db < min_gain_a) min_gain_a = g_db;
            if (g_db > max_gain_a) max_gain_a = g_db;
        }
    }
    double fluct_a = max_gain_a - min_gain_a;

    /* Case B: -30 dBFS main word + 250 ms pause + 100 ms ultra-soft -45 dBFS whisper tail (exact 15 dB span) */
    orb_uplink_dsp_reset(&dsp);
    memset(pcm, 0, tot_n * sizeof(int16_t));
    const size_t tail_b_n = 1600U; /* 100 ms: 250 + 100 = 350 ms <= 360 ms hold */
    gen_human_speech(pcm, word1_n, -30.0, 160.0, 0x44443333U, false, false);
    gen_human_speech(pcm + word1_n + pause_n, tail_b_n, -45.0, 150.0, 0x44444444U, false, false);

    double min_gain_b = 999.0, max_gain_b = -999.0;
    size_t frames_b = (word1_n + pause_n + tail_b_n) / ORB_AUDIO_FRAME_SAMPLES;
    for (size_t f = 0; f < frames_b; f++) {
        orb_uplink_dsp_process_frame(&dsp, pcm + f * ORB_AUDIO_FRAME_SAMPLES,
                                     ORB_AUDIO_FRAME_SAMPLES, NULL);
        if (f >= 1U) {
            double g_db = 20.0 * log10((double)dsp.cur_gain);
            if (g_db < min_gain_b) min_gain_b = g_db;
            if (g_db > max_gain_b) max_gain_b = g_db;
        }
    }
    double fluct_b = max_gain_b - min_gain_b;

    printf("[G4-TAIL 15dB span] CaseA(-27->-41.8dBFS+250ms) fluct=%.4f dB | CaseB(-30->-45dBFS+250ms) fluct=%.4f dB\n",
           fluct_a, fluct_b);
    CHECK(fluct_a < 0.001, "G4 Case A gain fluctuation must be 0.0 dB (got %.4f)", fluct_a);
    CHECK(fluct_b < 0.001, "G4 Case B gain fluctuation must be 0.0 dB (got %.4f)", fluct_b);
    free(pcm);
}

static void test_G5_distant_office_colleague_rejection(void)
{
    const size_t total = 12U * 16000U; /* 12 s */
    int16_t *tts  = (int16_t *)calloc(total, sizeof(int16_t));
    int16_t *coll = (int16_t *)calloc(total, sizeof(int16_t));
    gen_human_speech(tts, total, -20.0, 210.0, 0x55550001U, true, false);

    /* 2.5-3 m distant office colleague @ MIC1/2=21 dB corresponds to -51..-48 dBFS,
     * plus -47 dBFS stress point — ALL MUST have 0% gate opens and 0 pre-ducks! */
    const double coll_levels[3] = { -51.0, -48.0, -47.0 };
    for (int k = 0; k < 3; k++) {
        gen_human_speech(coll, total, coll_levels[k], 175.0, 0x55551000U + (uint32_t)k, true, true);

        /* 1. Silence period + 2.5-3 m colleague */
        pipeline_metrics_t sil;
        run_full_duplex_sim(-2.0, 0.032, 0.060, -19.5, NULL, total, NULL, 0, 0, coll, -63.8, true, &sil);
        /* 2. Playback period + 2.5-3 m colleague */
        pipeline_metrics_t play;
        run_full_duplex_sim(-2.0, 0.032, 0.060, -19.5, tts, total, NULL, 0, 0, coll, -63.8, true, &play);

        printf("[G5-COLL %.0fdBFS] silence(open=%u, ul=%.2fdBFS) | playback(open=%u, ul=%.2fdBFS, preduck=%u)\n",
               coll_levels[k], sil.gate_open_frames, sil.uplink_rms_dbfs,
               play.gate_open_frames, play.uplink_rms_dbfs, play.preduck_triggers);

        CHECK(sil.gate_open_frames == 0U && sil.uplink_rms_dbfs <= -47.0,
              "G5 colleague %.0f dBFS in silence must have 0%% gate opens and <= -47 dBFS (open=%u, rms=%.2f)",
              coll_levels[k], sil.gate_open_frames, sil.uplink_rms_dbfs);
        CHECK(play.gate_open_frames == 0U && play.uplink_rms_dbfs <= -47.0 &&
              play.preduck_triggers == 0U && play.diverge_resets == 0U,
              "G5 colleague %.0f dBFS in playback must have 0%% gate opens, <= -47 dBFS, 0 preduck, 0 diverge (open=%u, rms=%.2f, pd=%u, div=%u)",
              coll_levels[k], play.gate_open_frames, play.uplink_rms_dbfs,
              play.preduck_triggers, play.diverge_resets);
    }

    free(tts);
    free(coll);
}

static void test_G6_close_talk_non_clipping(void)
{
    orb_uplink_dsp_t dsp;
    orb_uplink_dsp_reset(&dsp);

    const size_t n = 32000U; /* 2.0 s of loud -18 dBFS close-talk speech */
    int16_t *pcm = (int16_t *)calloc(n, sizeof(int16_t));
    gen_human_speech(pcm, n, -18.0, 155.0, 0x66660001U, false, false);

    uint32_t lim_tot = 0;
    for (size_t off = 0; off < n; off += ORB_AUDIO_FRAME_SAMPLES) {
        uint32_t lim = 0;
        orb_uplink_dsp_process_frame(&dsp, pcm + off, ORB_AUDIO_FRAME_SAMPLES, &lim);
        lim_tot += lim;
    }

    int32_t pk = 0;
    double pk_db  = peak_dbfs_i16(pcm, n, &pk);
    double rms_db = rms_dbfs_i16(pcm, n);
    printf("[G6-CLOSE -18dBFS] out_rms=%.2f dBFS, out_pk=%d (%.2f dBFS), limited=%u\n",
           rms_db, (int)pk, pk_db, lim_tot);

    CHECK(pk <= ORB_UPLINK_LIMITER_CEILING && pk < 29204,
          "G6 close-talk peak must be strictly <= 29204 (-1.00 dBFS), got %d", (int)pk);
    CHECK(lim_tot > 0U, "G6 close-talk engages smooth C1 soft limiter");
    free(pcm);
}

static void test_blocker1_abrupt_stop_vowel_phases_and_turn2_dt(void)
{
    /*
     * Adversarial Blocker 1 regression:
     * Sweep 10 truncation phases across the 280 ms (4480-sample) syllable cycle, explicitly
     * cutting playback mid-vowel peak (simulating utterance-end or `response.audio.stop` flush),
     * followed by a 450 ms silent pause and immediate Turn-2 playback + -34 dBFS double-talk.
     * Every single phase MUST incur 0 false divergence resets (preserving persistent AEC weights
     * without re-entering cold-start) AND keep Turn-2 immediate double-talk fast (<= 64 ms, r >= 0.88).
     */
    const size_t total     = 8U * 16000U; /* 8.0 s */
    const size_t base_cut  = 4U * 16000U; /* ~4.0 s converged Turn-1 */
    const size_t pause_len = 7200U;       /* 450 ms (> 304 ms diverge threshold!) */
    const size_t dt_len    = 2U * 16000U; /* 2.0 s immediate Turn-2 double-talk */

    int16_t *tts  = (int16_t *)calloc(total, sizeof(int16_t));
    int16_t *near = (int16_t *)calloc(dt_len, sizeof(int16_t));
    gen_human_speech(near, dt_len, -34.0, 155.0, 0xABCD1234U, false, false);

    uint32_t total_false_div = 0U;
    double worst_lat = 0.0;
    double worst_corr = 1.0;

    for (size_t ph = 0; ph < 10U; ph++) {
        memset(tts, 0, total * sizeof(int16_t));
        /* Offset Turn-1 length across 10 phases of the 4480-sample syllable (0, 448, ..., 4032) */
        size_t t1_len = base_cut + ph * 448U;
        size_t t2_start = t1_len + pause_len;
        size_t t2_len   = total - t2_start;

        gen_human_speech(tts, t1_len, -20.0, 205.0, 0xCAFE7000U + (uint32_t)ph, true, false);
        gen_human_speech(tts + t2_start, t2_len, -20.0, 198.0, 0xCAFE8000U + (uint32_t)ph, true, false);

        /* Start -34 dBFS double-talk 96 ms into Turn-2 (would be killed if cold-start re-entered!) */
        size_t dt_start = t2_start + 1536U;
        pipeline_metrics_t m;
        run_full_duplex_sim(-2.0, 0.030, 0.056, -19.5, tts, total, near, dt_start, dt_len,
                            NULL, -63.8, true, &m);
        total_false_div += m.diverge_resets;
        if (m.dt_open_latency_ms > worst_lat) worst_lat = m.dt_open_latency_ms;
        if (m.dt_corr < worst_corr) worst_corr = m.dt_corr;

        CHECK(m.diverge_resets == 0U,
              "Blocker1 phase=%u (cut=%u) abrupt stop + 450 ms pause must have 0 diverge_resets (got %u)",
              (unsigned)ph, (unsigned)(t1_len % 4480U), m.diverge_resets);
        CHECK(m.dt_open_latency_ms >= 0.0 && m.dt_open_latency_ms <= 64.0 && m.dt_corr >= 0.88,
              "Blocker1 phase=%u Turn-2 immediate DT must open <= 64 ms with r >= 0.88 (got %.1f ms, r=%.3f)",
              (unsigned)ph, m.dt_open_latency_ms, m.dt_corr);
    }

    printf("[BLOCKER1-PHASE-SWEEP 10/10] total_diverge_resets=%u, worst_Turn2_DT_lat=%.1f ms, worst_r=%.3f\n",
           total_false_div, worst_lat, worst_corr);
    free(tts);
    free(near);
}

static void test_hw_cal_175c_cavity_resonance_and_delay_alignment(void)
{
    /*
     * Real 1.75C Hardware Calibration Regression (Stage A/B 2026-12-11):
     *   1. Cavity-resonance frequency swing (M12 - REF jumping from -6 dB @ 2.5 kHz to
     *      +10 dB @ 910 Hz with real 22 dB linear ERLE) must NOT pin kappa1, must NOT
     *      trigger false DTD / pre-duck / uplink gate, and must keep UL_RMS <= -54 dBFS.
     *   2. Exact +512-sample (1-block) ESP-SR FD_HIGH_PERF pipeline delay alignment:
     *      passing time-aligned (prev_mic_512, prev_ref_512, lin_512) preserves exact ERLE
     *      and 0 false DTDs across abrupt syllable onsets/offsets.
     */
    orb_aec_post_t post;
    orb_aec_post_init(&post);
    orb_uplink_dsp_t ul;
    orb_uplink_dsp_reset(&ul);

    int16_t mic[512], ref[512], lin[512], post_out[512];
    int16_t prev_mic[512] = {0}, prev_ref[512] = {0};
    int16_t fifo[1024];
    size_t  fifo_len = 0;
    uint32_t rng = 0x175C2026U;
    uint32_t gate_opens = 0;
    double ul_sq = 0.0;
    size_t ul_n  = 0;

    /* 160 blocks = 5.12 s: alternate 480 ms non-resonant (2500 Hz, M-R=-5 dB) and
     * 320 ms cavity-resonant (910 Hz, M-R=+9.5 dB), with 1-block delayed linear residual */
    int16_t pending_lin[512] = {0};
    for (int b = 0; b < 160; b++) {
        int phase = b % 25; /* 25 x 32 ms = 800 ms cycle */
        bool resonant = (phase >= 15);
        double freq   = resonant ? 910.0 : 2500.0;
        double ref_a  = resonant ? 3600.0 : 4200.0; /* ~-22 dBFS */
        double mic_a  = resonant ? (ref_a * 2.98) : (ref_a * 0.56); /* +9.5 dB vs -5.0 dB */
        /* Real 1.75C hardware linear ERLE: ~23 dB steady (lin = mic / 14.1) */
        double lin_a  = mic_a / 14.1;

        for (int i = 0; i < 512; i++) {
            double s = sin(2.0 * M_PI * freq * (double)(b * 512 + i) / 16000.0);
            double n = 22.0 * rng_gauss(&rng); /* -63.5 dBFS real 1.75C quiet desk floor */
            ref[i] = clamp_i16(ref_a * s);
            mic[i] = clamp_i16(mic_a * s + n);
            lin[i] = clamp_i16(lin_a * s + n);
        }

        /* Simulate exact +512-sample pipeline delay of esp_aec3_dlfft_process */
        orb_aec_post_info_t info;
        orb_aec_post_process_512(&post, prev_mic, prev_ref, pending_lin, post_out,
                                 true, 0.0f, &info);
        memcpy(prev_mic, mic, sizeof(mic));
        memcpy(prev_ref, ref, sizeof(ref));
        memcpy(pending_lin, lin, sizeof(lin));

        if (b >= 20) { /* Steady-state after cold-start */
            CHECK(info.dtd_subblock_hits == 0U && !info.dtd_near_active,
                  "1.75C 910 Hz resonant swing block %d must not false-trigger DTD (snrA=%.1f, k1=%.1f)",
                  b, (double)info.snr_near_db, 10.0 * log10((double)post.kappa1 + 1e-12));
            CHECK(!info.diverged && !info.tier1_preduck_req,
                  "1.75C 910 Hz resonant swing block %d must not false-diverge or pre-duck", b);
        }

        memcpy(fifo + fifo_len, post_out, sizeof(post_out));
        fifo_len += 512U;
        while (fifo_len >= ORB_AUDIO_FRAME_SAMPLES) {
            orb_uplink_dsp_process_frame_ex(&ul, fifo, ORB_AUDIO_FRAME_SAMPLES,
                                            info.dtd_near_active,
                                            info.far_only_active || info.dtd_near_active,
                                            NULL);
            if (b >= 20) {
                if (ul.gate_open) gate_opens++;
                for (size_t k = 0; k < ORB_AUDIO_FRAME_SAMPLES; k++) {
                    double v = (double)fifo[k] / 32768.0;
                    ul_sq += v * v;
                }
                ul_n += ORB_AUDIO_FRAME_SAMPLES;
            }
            fifo_len -= ORB_AUDIO_FRAME_SAMPLES;
            if (fifo_len > 0U) {
                memmove(fifo, fifo + ORB_AUDIO_FRAME_SAMPLES, fifo_len * sizeof(int16_t));
            }
        }
    }

    double ul_rms_db = 10.0 * log10(ul_sq / (double)(ul_n ? ul_n : 1) + 1e-12);
    printf("[HW-CAL-1.75C] 910Hz resonant swing (+9.5/-5.0dB, +512-sample aligned): "
           "dtd=%u, gate_open=%u, div=%u, k1=%.1fdB, UL_RMS=%.2fdBFS\n",
           post.dtd_trigger_count, gate_opens, post.diverge_count,
           10.0 * log10((double)post.kappa1 + 1e-12), ul_rms_db);
    CHECK(post.dtd_trigger_count == 0U && gate_opens == 0U && post.diverge_count == 0U,
          "1.75C resonant swing must yield 0 DTD, 0 gate_open, 0 diverge (got %u/%u/%u)",
          post.dtd_trigger_count, gate_opens, post.diverge_count);
    CHECK(ul_rms_db <= -51.5, "1.75C continuous resonant-sine stress UL_RMS must be <= -51.5 dBFS (got %.2f)", ul_rms_db);
}

/* ---- Offline Real 1.75C Hardware Capture Regression (final_cal_vol70/100_t2_4s + soft speech) ---- */

static int16_t *load_pcm16_wav(const char *path, size_t *out_n)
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
            if (!buf || fread(buf, sizeof(int16_t), n, f) != n) {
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

/*
 * Offline Real 1.75C Hardware Capture Regression (NO oracle Wiener! Online adaptive PBFDAF
 * + 22-band Wiener RES + exact echo/speech decomposition + distinct-speaker double-talk).
 * Replaces legacy oracle-Wiener & `gate >= 30` checks to prevent false-green regressions.
 */
static bool load_real_capture_m12_ref(const char *dir, const char *prefix,
                                      int16_t **out_mic, int16_t **out_ref, size_t *out_n)
{
    char p1[256], p2[256], pr[256];
    snprintf(p1, sizeof(p1), "%s/%s_mic1.wav", dir, prefix);
    snprintf(p2, sizeof(p2), "%s/%s_mic2.wav", dir, prefix);
    snprintf(pr, sizeof(pr), "%s/%s_ref.wav",  dir, prefix);
    size_t n1 = 0, n2 = 0, nr = 0;
    int16_t *m1 = load_pcm16_wav(p1, &n1);
    int16_t *m2 = load_pcm16_wav(p2, &n2);
    int16_t *rf = load_pcm16_wav(pr, &nr);
    if (!m1 || !m2 || !rf) {
        free(m1); free(m2); free(rf);
        return false;
    }
    size_t n = n1 < n2 ? n1 : n2;
    if (nr < n) n = nr;
    const size_t off = 5120U; /* Skip 320 ms legacy pre-RC4 PA warmup */
    if (n <= off + 1024U) {
        free(m1); free(m2); free(rf);
        return false;
    }
    size_t len = (n - off) & ~511ULL;
    int16_t *mic = (int16_t *)malloc(len * sizeof(int16_t));
    int16_t *ref = (int16_t *)malloc(len * sizeof(int16_t));
    for (size_t i = 0; i < len; i++) {
        mic[i] = (int16_t)(((int32_t)m1[off + i] + (int32_t)m2[off + i] + 1) >> 1);
        ref[i] = rf[off + i];
    }
    free(m1); free(m2); free(rf);
    *out_mic = mic; *out_ref = ref; *out_n = len;
    return true;
}

static void run_real_capture_res_eval(const char *tag,
                                      const int16_t *mic, const int16_t *ref, size_t n,
                                      const int16_t *near, size_t near_len,
                                      uint32_t *out_pd, uint32_t *out_div,
                                      size_t *out_pure_gt50, size_t *out_tail_gt50,
                                      size_t *out_ul_far_only_ms,
                                      double *out_ser_db, double *out_ul_db)
{
    sim_pbfdaf_t af;
    sim_pbfdaf_init(&af);
    orb_aec_post_t post;
    orb_aec_post_init(&post);
    orb_aec_post_set_ext_near(&post, false);
    orb_res_t *res = (orb_res_t *)calloc(1, sizeof(orb_res_t));
    orb_res_init(res);
    orb_preduck_ctrl_t pdc;
    orb_preduck_ctrl_reset(&pdc);
    orb_uplink_dsp_t ul;
    orb_uplink_dsp_reset(&ul);

    const size_t nb = n / 512U;
    int16_t m5[512], r5[512], l5[512], e5[512], n5[512], p5[512], eo5[512], no5[512];
    int16_t fifo_full[2048], fifo_echo[2048], fifo_near[2048];
    uint8_t fifo_flag[2048];
    float gains[2 * ORB_RES_BINS];
    float e_tail[ORB_RES_HOP] = {0}, e_ola[ORB_RES_HOP] = {0}, e_fft[ORB_RES_N];
    float n_tail[ORB_RES_HOP] = {0}, n_ola[ORB_RES_HOP] = {0}, n_fft[ORB_RES_N];

    /* 2 warmup passes on pure far-end playback to converge adaptive PBFDAF + RES */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t b = 0; b < nb; b++) {
            sim_pbfdaf_process_512(&af, mic + b * 512U, ref + b * 512U, l5);
            orb_aec_post_info_t pi;
            orb_aec_post_process_512(&post, mic + b * 512U, ref + b * 512U, l5, NULL, true, 0.0f, &pi);
            orb_res_info_t ri;
            orb_res_process_512_ex(res, mic + b * 512U, ref + b * 512U, l5, p5,
                                   pi.dtd_near_active, pi.cold_start, NULL, &ri);
            orb_aec_post_set_ext_near(&post, ri.near_present);
        }
    }
    post.diverge_count = 0U;
    orb_preduck_ctrl_reset(&pdc);
    orb_uplink_dsp_reset(&ul);
    memset(e_tail, 0, sizeof(e_tail)); memset(e_ola, 0, sizeof(e_ola));
    memset(n_tail, 0, sizeof(n_tail)); memset(n_ola, 0, sizeof(n_ola));

    const size_t ns = 15U * 512U;
    const size_t ne = ns + (near ? near_len : 0U);
    double dg = 1.0, dtgt = 1.0;
    const double d_dn = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 480.0;
    const double d_up = (1.0 - (double)ORB_PREDUCK_LOCAL_GAIN) / 2880.0;
    size_t fl = 0, ul_idx = 0, pure_gt50 = 0, tail_gt50 = 0, ul_far_only_ms = 0, all_fr = 0, dt_fr = 0;
    uint32_t pds = 0U;
    double all_sq = 0.0, dt_sp_sq = 0.0, dt_ec_sq = 0.0;

    for (size_t b = 0; b < nb; b++) {
        size_t base = b * 512U;
        for (size_t i = 0; i < 512U; i++) {
            if (dg > dtgt) { dg -= d_dn; if (dg < dtgt) dg = dtgt; }
            else if (dg < dtgt) { dg += d_up; if (dg > dtgt) dg = dtgt; }
            int16_t nv = (near && base + i >= ns && base + i < ne) ? near[base + i - ns] : 0;
            n5[i] = nv;
            m5[i] = clamp_i16((double)mic[base + i] * dg + (double)nv);
            r5[i] = clamp_i16((double)ref[base + i] * dg);
        }
        sim_pbfdaf_process_512(&af, m5, r5, l5);
        for (size_t i = 0; i < 512U; i++) e5[i] = clamp_i16((double)l5[i] - (double)n5[i]);

        uint32_t nms = (uint32_t)(((b + 2U * nb) * 512ULL * 1000ULL) / 16000ULL);
        orb_aec_post_info_t pi;
        orb_aec_post_process_512(&post, m5, r5, l5, NULL, true,
                                 orb_preduck_ctrl_get_boost_db(&pdc, nms), &pi);
        orb_res_info_t ri;
        orb_res_process_512_ex(res, m5, r5, l5, p5, pi.dtd_near_active, pi.cold_start, gains, &ri);
        orb_aec_post_set_ext_near(&post, ri.near_present);
        orb_res_apply_gains_512(e5, eo5, gains, e_tail, e_ola, e_fft);
        orb_res_apply_gains_512(n5, no5, gains, n_tail, n_ola, n_fft);

        bool tr = false, fe = false;
        float lg = orb_preduck_ctrl_step(&pdc, true,
                                         pi.tier1_preduck_req || ri.tier1_near_req,
                                         ri.near_present || pi.dtd_near_active,
                                         nms, &tr, &fe);
        if (tr) pds++;
        dtgt = (double)lg;

        uint8_t f0 = (uint8_t)((ri.hop_near[0] ? 1U : 0U) | (ri.hop_far[0] ? 2U : 0U));
        uint8_t f1 = (uint8_t)((ri.hop_near[1] ? 1U : 0U) | (ri.hop_far[1] ? 2U : 0U));
        memcpy(fifo_full + fl, p5, 512U * 2U);
        memcpy(fifo_echo + fl, eo5, 512U * 2U);
        memcpy(fifo_near + fl, no5, 512U * 2U);
        memset(fifo_flag + fl, f0, 256U);
        memset(fifo_flag + fl + 256U, f1, 256U);
        fl += 512U;

        while (fl >= ORB_AUDIO_FRAME_SAMPLES) {
            bool fn = false, ff = false;
            for (size_t k = 0; k < ORB_AUDIO_FRAME_SAMPLES; k++) {
                if (fifo_flag[k] & 1U) fn = true;
                if (fifo_flag[k] & 2U) ff = true;
            }
            float g_before = ul.cur_gain;
            int16_t tmp_f[320];
            memcpy(tmp_f, fifo_full, sizeof(tmp_f));
            orb_uplink_dsp_process_frame_ex(&ul, tmp_f, ORB_AUDIO_FRAME_SAMPLES, fn, ff, NULL);
            if (ff && !fn && ul.gate_open) ul_far_only_ms += 20U;

            float g_cur = g_before;
            float tgt = ul.gate_open ? ORB_UPLINK_ACTIVE_GAIN_LIN : 1.0f;
            float rel = (ff && !fn) ? 0.9979188f : 0.9996528f;
            const float att = (ORB_UPLINK_ACTIVE_GAIN_LIN - 1.0f) / 160.0f;
            double fsq = 0.0, esq = 0.0, nsq = 0.0;
            for (size_t k = 0; k < ORB_AUDIO_FRAME_SAMPLES; k++) {
                if (tgt > g_cur) { g_cur += att; if (g_cur > tgt) g_cur = tgt; }
                else if (tgt < g_cur) { g_cur = tgt + rel * (g_cur - tgt); if (g_cur < 1.0001f) g_cur = 1.0f; }
                double fv = (double)tmp_f[k] / 32768.0;
                double ev = ((double)fifo_echo[k] * g_cur) / 32768.0;
                double nvo = ((double)fifo_near[k] * g_cur) / 32768.0;
                fsq += fv * fv; esq += ev * ev; nsq += nvo * nvo;
            }
            fsq /= 320.0; esq /= 320.0; nsq /= 320.0;
            if (ul_idx >= 512U) {
                double fdb = 10.0 * log10(fsq + 1e-14);
                double edb = 10.0 * log10(esq + 1e-14);
                all_sq += fsq; all_fr++;
                if (!near && fdb > -50.0) pure_gt50++;
                if (near && ul_idx >= ns + ORB_RES_HOP && ul_idx + 320U <= ne + ORB_RES_HOP) {
                    dt_sp_sq += nsq; dt_ec_sq += esq; dt_fr++;
                }
                if (near && ul_idx >= ne + ORB_RES_HOP + 1280U && edb > -50.0) tail_gt50++;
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

    double ul_db = 10.0 * log10(all_sq / (double)(all_fr ? all_fr : 1U) + 1e-14);
    double ser_db = (dt_fr > 0U)
                  ? (10.0 * log10(dt_sp_sq / (double)dt_fr + 1e-14) -
                     10.0 * log10(dt_ec_sq / (double)dt_fr + 1e-14))
                  : 0.0;
    printf("[REAL-1.75C-RES %-18s] pd=%u div=%u pure_gt50=%zu tail_gt50=%zu ul_far_only=%zums SER=%+.1fdB UL=%.1fdBFS\n",
           tag, pds, post.diverge_count, pure_gt50, tail_gt50, ul_far_only_ms, ser_db, ul_db);
    if (out_pd)             *out_pd             = pds;
    if (out_div)            *out_div            = post.diverge_count;
    if (out_pure_gt50)      *out_pure_gt50      = pure_gt50;
    if (out_tail_gt50)      *out_tail_gt50      = tail_gt50;
    if (out_ul_far_only_ms) *out_ul_far_only_ms = ul_far_only_ms;
    if (out_ser_db)         *out_ser_db         = ser_db;
    if (out_ul_db)          *out_ul_db          = ul_db;
    orb_res_deinit(res);
    free(res);
}

static void test_real_175c_hw_captures_and_soft_bargein(void)
{
    const char *art_root = getenv("ORB_ARTIFACTS_DIR");
    const char *home_dir = getenv("HOME");
    char hw_dir[512];
    if (art_root && art_root[0]) {
        snprintf(hw_dir, sizeof(hw_dir), "%s/bringup/hw-cal-20261211", art_root);
    } else if (home_dir && home_dir[0]) {
        snprintf(hw_dir, sizeof(hw_dir), "%s/self/orb-badge-artifacts/bringup/hw-cal-20261211", home_dir);
    } else {
        snprintf(hw_dir, sizeof(hw_dir), "bringup/hw-cal-20261211");
    }
    int16_t *m70 = NULL, *r70 = NULL, *m100 = NULL, *r100 = NULL;
    size_t n70 = 0, n100 = 0;

    if (!load_real_capture_m12_ref(hw_dir, "final_cal_vol70_t2_4s", &m70, &r70, &n70) ||
        !load_real_capture_m12_ref(hw_dir, "final_cal_vol100_t2_4s", &m100, &r100, &n100)) {
        printf("[REAL-1.75C] archived hardware WAVs not found in %s -> skipped\n", hw_dir);
        free(m70); free(r70); free(m100); free(r100);
        return;
    }

    uint32_t pd = 0, div = 0;
    size_t pure_gt50 = 0, tail_gt50 = 0, ul_far_only = 0;
    double ser = 0.0, uldb = 0.0;

    /* 1. Pure playback on real 1.75C vol=70% & vol=100% -> 0 frames>-50, ul_far_only=0, UL<=-58 dBFS */
    run_real_capture_res_eval("vol70 PURE", m70, r70, n70, NULL, 0,
                              &pd, &div, &pure_gt50, &tail_gt50, &ul_far_only, &ser, &uldb);
    CHECK(pd == 0U && div == 0U && pure_gt50 == 0U && ul_far_only == 0U && uldb <= -58.0,
          "real 1.75C vol70 PURE must have 0 pd/div/gt50/ul_far_only & UL <= -58 dBFS");

    run_real_capture_res_eval("vol100 PURE", m100, r100, n100, NULL, 0,
                              &pd, &div, &pure_gt50, &tail_gt50, &ul_far_only, &ser, &uldb);
    CHECK(pd == 0U && div == 0U && pure_gt50 == 0U && ul_far_only == 0U && uldb <= -58.0,
          "real 1.75C vol100 PURE must have 0 pd/div/gt50/ul_far_only & UL <= -58 dBFS");

    /* 2. Real vol=100% playback + DISTINCT male speaker (Eddy) @ -44 / -40 / -36 dBFS (exact decomposition!) */
    size_t mn = 0;
    char male_wav[512];
    if (art_root && art_root[0]) {
        snprintf(male_wav, sizeof(male_wav), "%s/bringup/res-cal-20261213/male_barge1.wav", art_root);
    } else if (home_dir && home_dir[0]) {
        snprintf(male_wav, sizeof(male_wav), "%s/self/orb-badge-artifacts/bringup/res-cal-20261213/male_barge1.wav", home_dir);
    } else {
        snprintf(male_wav, sizeof(male_wav), "bringup/res-cal-20261213/male_barge1.wav");
    }
    int16_t *male = load_pcm16_wav(male_wav, &mn);
    if (male && mn > 20000U) {
        size_t trim = 128U, tlen = 19200U;
        double pk = 1.0;
        for (size_t i = 0; i < tlen; i++) { double a = fabs((double)male[trim + i]); if (a > pk) pk = a; }
        double sq = 0; size_t ac = 0;
        for (size_t i = 0; i + 320U <= tlen; i += 320U) {
            double fs = 0; for (size_t j = 0; j < 320U; j++) fs += (double)male[trim + i + j] * male[trim + i + j];
            if (sqrt(fs / 320.0) > pk * 0.05) { sq += fs; ac += 320U; }
        }
        double base_rms = sqrt(sq / (double)(ac ? ac : tlen)) / 32768.0 + 1e-12;
        const double lvls[3]    = { -44.0, -40.0, -36.0 };
        const double min_ser[3] = {  12.0,  15.0,  18.0 };
        for (int k = 0; k < 3; k++) {
            int16_t *cp = (int16_t *)malloc(tlen * sizeof(int16_t));
            double g = pow(10.0, lvls[k] / 20.0) / base_rms;
            for (size_t i = 0; i < tlen; i++) cp[i] = clamp_i16((double)male[trim + i] * g);
            char lbl[32];
            snprintf(lbl, sizeof(lbl), "v100+male %.0fdB", lvls[k]);
            run_real_capture_res_eval(lbl, m100, r100, n100, cp, tlen,
                                      &pd, &div, &pure_gt50, &tail_gt50, &ul_far_only, &ser, &uldb);
            CHECK(ser >= min_ser[k] && tail_gt50 == 0U && ul_far_only == 0U && div == 0U,
                  "real 1.75C %s adaptive RES must achieve SER>=+%.0fdB (got %+.1f), tail_gt50=0 (%zu), ul_far_only=0",
                  lbl, min_ser[k], ser, tail_gt50);
            free(cp);
        }
        free(male);
    }

    /* 3. Real vol=100% playback + 2.5-3 m distant colleague (-48 & -47 dBFS) -> 0 pd/div/ul_far_only */
    int16_t *col = (int16_t *)calloc(n100, sizeof(int16_t));
    const double clvls[2] = { -48.0, -47.0 };
    for (int k = 0; k < 2; k++) {
        gen_human_speech(col, n100, clvls[k], 175.0, 0x55551001U + (uint32_t)k, true, true);
        char lbl[32];
        snprintf(lbl, sizeof(lbl), "v100+COL %.0fdB", clvls[k]);
        run_real_capture_res_eval(lbl, m100, r100, n100, col, n100 - 15U * 512U,
                                  &pd, &div, &pure_gt50, &tail_gt50, &ul_far_only, &ser, &uldb);
        CHECK(pd == 0U && div == 0U && ul_far_only == 0U,
              "real 1.75C %s must have 0 pd/div/ul_far_only (got %u/%u/%zu)",
              lbl, pd, div, ul_far_only);
    }
    free(col);
    free(m70); free(r70); free(m100); free(r100);
}

int main(void)
{
    test_stage2_m12_combiner();
    test_stage3_silence_coldstart_and_divergence();
    test_stage4_preduck_controller();
    test_blocker1_abrupt_stop_vowel_phases_and_turn2_dt();
    test_hw_cal_175c_cavity_resonance_and_delay_alignment();
    test_real_175c_hw_captures_and_soft_bargein();
    test_G1_pure_playback_and_legacy_comparison();
    test_G2_G3_double_talk_and_desk_knock();
    test_G4_soft_sentence_tail_anti_S02();
    test_G5_distant_office_colleague_rejection();
    test_G6_close_talk_non_clipping();

    if (s_fail == 0) {
        printf("ALL test_bargein_dsp tests (Stages 1-5 & G1-G6) PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_bargein_dsp FAILED (%d failures).\n", s_fail);
    return 1;
}
