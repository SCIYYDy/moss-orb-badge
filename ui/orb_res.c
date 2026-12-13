#include "orb_res.h"

#include <math.h>
#include <string.h>

#if defined(ESP_PLATFORM) && defined(ORB_RES_USE_DL_FFT) && (ORB_RES_USE_DL_FFT)
#include "dl_rfft.h"
#include "esp_heap_caps.h"
#endif

/*
 * 22 ERB-like band edges (bin indices for N=512, fs=16000 Hz, df=31.25 Hz/bin):
 *   Hz: 0, 100, 200, 300, 400, 510, 630, 770, 920, 1080, 1270, 1480,
 *       1720, 2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 7700, 8000
 * Each band b covers half-open bin range [k_band_edges[b], k_band_edges[b + 1]),
 * partitioning all 257 bins (0..256) with >= 3 bins per band.
 */
static const uint16_t k_band_edges[ORB_RES_BANDS + 1U] = {
    0U, 3U, 6U, 10U, 13U, 16U, 20U, 25U, 29U, 35U, 41U, 47U,
    55U, 64U, 74U, 86U, 101U, 118U, 141U, 170U, 205U, 246U, 257U
};

static const float k_band_centers[ORB_RES_BANDS] = {
    1.0f, 4.0f, 7.5f, 11.0f, 14.0f, 17.5f, 22.0f, 26.5f, 31.5f, 37.5f, 43.5f,
    50.5f, 59.0f, 68.5f, 79.5f, 93.0f, 109.0f, 129.0f, 155.0f, 187.0f, 225.0f, 251.0f
};

/* Symmetric sqrt-Hann window w[n] = sin(pi * n / 512) for n = 0..256 (w[256+n] = k_win256[256-n]). */
static const float k_win256[257] = {
     0.00000000e+00f,  6.13588465e-03f,  1.22715383e-02f,  1.84067299e-02f,  2.45412285e-02f,  3.06748032e-02f,
     3.68072229e-02f,  4.29382569e-02f,  4.90676743e-02f,  5.51952443e-02f,  6.13207363e-02f,  6.74439196e-02f,
     7.35645636e-02f,  7.96824380e-02f,  8.57973123e-02f,  9.19089565e-02f,  9.80171403e-02f,  1.04121634e-01f,
     1.10222207e-01f,  1.16318631e-01f,  1.22410675e-01f,  1.28498111e-01f,  1.34580709e-01f,  1.40658239e-01f,
     1.46730474e-01f,  1.52797185e-01f,  1.58858143e-01f,  1.64913120e-01f,  1.70961889e-01f,  1.77004220e-01f,
     1.83039888e-01f,  1.89068664e-01f,  1.95090322e-01f,  2.01104635e-01f,  2.07111376e-01f,  2.13110320e-01f,
     2.19101240e-01f,  2.25083911e-01f,  2.31058108e-01f,  2.37023606e-01f,  2.42980180e-01f,  2.48927606e-01f,
     2.54865660e-01f,  2.60794118e-01f,  2.66712757e-01f,  2.72621355e-01f,  2.78519689e-01f,  2.84407537e-01f,
     2.90284677e-01f,  2.96150888e-01f,  3.02005949e-01f,  3.07849640e-01f,  3.13681740e-01f,  3.19502031e-01f,
     3.25310292e-01f,  3.31106306e-01f,  3.36889853e-01f,  3.42660717e-01f,  3.48418680e-01f,  3.54163525e-01f,
     3.59895037e-01f,  3.65612998e-01f,  3.71317194e-01f,  3.77007410e-01f,  3.82683432e-01f,  3.88345047e-01f,
     3.93992040e-01f,  3.99624200e-01f,  4.05241314e-01f,  4.10843171e-01f,  4.16429560e-01f,  4.22000271e-01f,
     4.27555093e-01f,  4.33093819e-01f,  4.38616239e-01f,  4.44122145e-01f,  4.49611330e-01f,  4.55083587e-01f,
     4.60538711e-01f,  4.65976496e-01f,  4.71396737e-01f,  4.76799230e-01f,  4.82183772e-01f,  4.87550160e-01f,
     4.92898192e-01f,  4.98227667e-01f,  5.03538384e-01f,  5.08830143e-01f,  5.14102744e-01f,  5.19355990e-01f,
     5.24589683e-01f,  5.29803625e-01f,  5.34997620e-01f,  5.40171473e-01f,  5.45324988e-01f,  5.50457973e-01f,
     5.55570233e-01f,  5.60661576e-01f,  5.65731811e-01f,  5.70780746e-01f,  5.75808191e-01f,  5.80813958e-01f,
     5.85797857e-01f,  5.90759702e-01f,  5.95699304e-01f,  6.00616479e-01f,  6.05511041e-01f,  6.10382806e-01f,
     6.15231591e-01f,  6.20057212e-01f,  6.24859488e-01f,  6.29638239e-01f,  6.34393284e-01f,  6.39124445e-01f,
     6.43831543e-01f,  6.48514401e-01f,  6.53172843e-01f,  6.57806693e-01f,  6.62415778e-01f,  6.66999922e-01f,
     6.71558955e-01f,  6.76092704e-01f,  6.80600998e-01f,  6.85083668e-01f,  6.89540545e-01f,  6.93971461e-01f,
     6.98376249e-01f,  7.02754744e-01f,  7.07106781e-01f,  7.11432196e-01f,  7.15730825e-01f,  7.20002508e-01f,
     7.24247083e-01f,  7.28464390e-01f,  7.32654272e-01f,  7.36816569e-01f,  7.40951125e-01f,  7.45057785e-01f,
     7.49136395e-01f,  7.53186799e-01f,  7.57208847e-01f,  7.61202385e-01f,  7.65167266e-01f,  7.69103338e-01f,
     7.73010453e-01f,  7.76888466e-01f,  7.80737229e-01f,  7.84556597e-01f,  7.88346428e-01f,  7.92106577e-01f,
     7.95836905e-01f,  7.99537269e-01f,  8.03207531e-01f,  8.06847554e-01f,  8.10457198e-01f,  8.14036330e-01f,
     8.17584813e-01f,  8.21102515e-01f,  8.24589303e-01f,  8.28045045e-01f,  8.31469612e-01f,  8.34862875e-01f,
     8.38224706e-01f,  8.41554977e-01f,  8.44853565e-01f,  8.48120345e-01f,  8.51355193e-01f,  8.54557988e-01f,
     8.57728610e-01f,  8.60866939e-01f,  8.63972856e-01f,  8.67046246e-01f,  8.70086991e-01f,  8.73094978e-01f,
     8.76070094e-01f,  8.79012226e-01f,  8.81921264e-01f,  8.84797098e-01f,  8.87639620e-01f,  8.90448723e-01f,
     8.93224301e-01f,  8.95966250e-01f,  8.98674466e-01f,  9.01348847e-01f,  9.03989293e-01f,  9.06595705e-01f,
     9.09167983e-01f,  9.11706032e-01f,  9.14209756e-01f,  9.16679060e-01f,  9.19113852e-01f,  9.21514039e-01f,
     9.23879533e-01f,  9.26210242e-01f,  9.28506080e-01f,  9.30766961e-01f,  9.32992799e-01f,  9.35183510e-01f,
     9.37339012e-01f,  9.39459224e-01f,  9.41544065e-01f,  9.43593458e-01f,  9.45607325e-01f,  9.47585591e-01f,
     9.49528181e-01f,  9.51435021e-01f,  9.53306040e-01f,  9.55141168e-01f,  9.56940336e-01f,  9.58703475e-01f,
     9.60430519e-01f,  9.62121404e-01f,  9.63776066e-01f,  9.65394442e-01f,  9.66976471e-01f,  9.68522094e-01f,
     9.70031253e-01f,  9.71503891e-01f,  9.72939952e-01f,  9.74339383e-01f,  9.75702130e-01f,  9.77028143e-01f,
     9.78317371e-01f,  9.79569766e-01f,  9.80785280e-01f,  9.81963869e-01f,  9.83105487e-01f,  9.84210092e-01f,
     9.85277642e-01f,  9.86308097e-01f,  9.87301418e-01f,  9.88257568e-01f,  9.89176510e-01f,  9.90058210e-01f,
     9.90902635e-01f,  9.91709754e-01f,  9.92479535e-01f,  9.93211949e-01f,  9.93906970e-01f,  9.94564571e-01f,
     9.95184727e-01f,  9.95767414e-01f,  9.96312612e-01f,  9.96820299e-01f,  9.97290457e-01f,  9.97723067e-01f,
     9.98118113e-01f,  9.98475581e-01f,  9.98795456e-01f,  9.99077728e-01f,  9.99322385e-01f,  9.99529418e-01f,
     9.99698819e-01f,  9.99830582e-01f,  9.99924702e-01f,  9.99981175e-01f,  1.00000000e+00f,
};

/* Precomputed 512-point twiddle tables: cos(2*pi*k/512) and sin(2*pi*k/512) for k = 0..255. */
static const float k_cos512[256] = {
     1.00000000e+00f,  9.99924702e-01f,  9.99698819e-01f,  9.99322385e-01f,  9.98795456e-01f,  9.98118113e-01f,
     9.97290457e-01f,  9.96312612e-01f,  9.95184727e-01f,  9.93906970e-01f,  9.92479535e-01f,  9.90902635e-01f,
     9.89176510e-01f,  9.87301418e-01f,  9.85277642e-01f,  9.83105487e-01f,  9.80785280e-01f,  9.78317371e-01f,
     9.75702130e-01f,  9.72939952e-01f,  9.70031253e-01f,  9.66976471e-01f,  9.63776066e-01f,  9.60430519e-01f,
     9.56940336e-01f,  9.53306040e-01f,  9.49528181e-01f,  9.45607325e-01f,  9.41544065e-01f,  9.37339012e-01f,
     9.32992799e-01f,  9.28506080e-01f,  9.23879533e-01f,  9.19113852e-01f,  9.14209756e-01f,  9.09167983e-01f,
     9.03989293e-01f,  8.98674466e-01f,  8.93224301e-01f,  8.87639620e-01f,  8.81921264e-01f,  8.76070094e-01f,
     8.70086991e-01f,  8.63972856e-01f,  8.57728610e-01f,  8.51355193e-01f,  8.44853565e-01f,  8.38224706e-01f,
     8.31469612e-01f,  8.24589303e-01f,  8.17584813e-01f,  8.10457198e-01f,  8.03207531e-01f,  7.95836905e-01f,
     7.88346428e-01f,  7.80737229e-01f,  7.73010453e-01f,  7.65167266e-01f,  7.57208847e-01f,  7.49136395e-01f,
     7.40951125e-01f,  7.32654272e-01f,  7.24247083e-01f,  7.15730825e-01f,  7.07106781e-01f,  6.98376249e-01f,
     6.89540545e-01f,  6.80600998e-01f,  6.71558955e-01f,  6.62415778e-01f,  6.53172843e-01f,  6.43831543e-01f,
     6.34393284e-01f,  6.24859488e-01f,  6.15231591e-01f,  6.05511041e-01f,  5.95699304e-01f,  5.85797857e-01f,
     5.75808191e-01f,  5.65731811e-01f,  5.55570233e-01f,  5.45324988e-01f,  5.34997620e-01f,  5.24589683e-01f,
     5.14102744e-01f,  5.03538384e-01f,  4.92898192e-01f,  4.82183772e-01f,  4.71396737e-01f,  4.60538711e-01f,
     4.49611330e-01f,  4.38616239e-01f,  4.27555093e-01f,  4.16429560e-01f,  4.05241314e-01f,  3.93992040e-01f,
     3.82683432e-01f,  3.71317194e-01f,  3.59895037e-01f,  3.48418680e-01f,  3.36889853e-01f,  3.25310292e-01f,
     3.13681740e-01f,  3.02005949e-01f,  2.90284677e-01f,  2.78519689e-01f,  2.66712757e-01f,  2.54865660e-01f,
     2.42980180e-01f,  2.31058108e-01f,  2.19101240e-01f,  2.07111376e-01f,  1.95090322e-01f,  1.83039888e-01f,
     1.70961889e-01f,  1.58858143e-01f,  1.46730474e-01f,  1.34580709e-01f,  1.22410675e-01f,  1.10222207e-01f,
     9.80171403e-02f,  8.57973123e-02f,  7.35645636e-02f,  6.13207363e-02f,  4.90676743e-02f,  3.68072229e-02f,
     2.45412285e-02f,  1.22715383e-02f,  6.12323400e-17f, -1.22715383e-02f, -2.45412285e-02f, -3.68072229e-02f,
    -4.90676743e-02f, -6.13207363e-02f, -7.35645636e-02f, -8.57973123e-02f, -9.80171403e-02f, -1.10222207e-01f,
    -1.22410675e-01f, -1.34580709e-01f, -1.46730474e-01f, -1.58858143e-01f, -1.70961889e-01f, -1.83039888e-01f,
    -1.95090322e-01f, -2.07111376e-01f, -2.19101240e-01f, -2.31058108e-01f, -2.42980180e-01f, -2.54865660e-01f,
    -2.66712757e-01f, -2.78519689e-01f, -2.90284677e-01f, -3.02005949e-01f, -3.13681740e-01f, -3.25310292e-01f,
    -3.36889853e-01f, -3.48418680e-01f, -3.59895037e-01f, -3.71317194e-01f, -3.82683432e-01f, -3.93992040e-01f,
    -4.05241314e-01f, -4.16429560e-01f, -4.27555093e-01f, -4.38616239e-01f, -4.49611330e-01f, -4.60538711e-01f,
    -4.71396737e-01f, -4.82183772e-01f, -4.92898192e-01f, -5.03538384e-01f, -5.14102744e-01f, -5.24589683e-01f,
    -5.34997620e-01f, -5.45324988e-01f, -5.55570233e-01f, -5.65731811e-01f, -5.75808191e-01f, -5.85797857e-01f,
    -5.95699304e-01f, -6.05511041e-01f, -6.15231591e-01f, -6.24859488e-01f, -6.34393284e-01f, -6.43831543e-01f,
    -6.53172843e-01f, -6.62415778e-01f, -6.71558955e-01f, -6.80600998e-01f, -6.89540545e-01f, -6.98376249e-01f,
    -7.07106781e-01f, -7.15730825e-01f, -7.24247083e-01f, -7.32654272e-01f, -7.40951125e-01f, -7.49136395e-01f,
    -7.57208847e-01f, -7.65167266e-01f, -7.73010453e-01f, -7.80737229e-01f, -7.88346428e-01f, -7.95836905e-01f,
    -8.03207531e-01f, -8.10457198e-01f, -8.17584813e-01f, -8.24589303e-01f, -8.31469612e-01f, -8.38224706e-01f,
    -8.44853565e-01f, -8.51355193e-01f, -8.57728610e-01f, -8.63972856e-01f, -8.70086991e-01f, -8.76070094e-01f,
    -8.81921264e-01f, -8.87639620e-01f, -8.93224301e-01f, -8.98674466e-01f, -9.03989293e-01f, -9.09167983e-01f,
    -9.14209756e-01f, -9.19113852e-01f, -9.23879533e-01f, -9.28506080e-01f, -9.32992799e-01f, -9.37339012e-01f,
    -9.41544065e-01f, -9.45607325e-01f, -9.49528181e-01f, -9.53306040e-01f, -9.56940336e-01f, -9.60430519e-01f,
    -9.63776066e-01f, -9.66976471e-01f, -9.70031253e-01f, -9.72939952e-01f, -9.75702130e-01f, -9.78317371e-01f,
    -9.80785280e-01f, -9.83105487e-01f, -9.85277642e-01f, -9.87301418e-01f, -9.89176510e-01f, -9.90902635e-01f,
    -9.92479535e-01f, -9.93906970e-01f, -9.95184727e-01f, -9.96312612e-01f, -9.97290457e-01f, -9.98118113e-01f,
    -9.98795456e-01f, -9.99322385e-01f, -9.99698819e-01f, -9.99924702e-01f,
};

static const float k_sin512[256] = {
     0.00000000e+00f,  1.22715383e-02f,  2.45412285e-02f,  3.68072229e-02f,  4.90676743e-02f,  6.13207363e-02f,
     7.35645636e-02f,  8.57973123e-02f,  9.80171403e-02f,  1.10222207e-01f,  1.22410675e-01f,  1.34580709e-01f,
     1.46730474e-01f,  1.58858143e-01f,  1.70961889e-01f,  1.83039888e-01f,  1.95090322e-01f,  2.07111376e-01f,
     2.19101240e-01f,  2.31058108e-01f,  2.42980180e-01f,  2.54865660e-01f,  2.66712757e-01f,  2.78519689e-01f,
     2.90284677e-01f,  3.02005949e-01f,  3.13681740e-01f,  3.25310292e-01f,  3.36889853e-01f,  3.48418680e-01f,
     3.59895037e-01f,  3.71317194e-01f,  3.82683432e-01f,  3.93992040e-01f,  4.05241314e-01f,  4.16429560e-01f,
     4.27555093e-01f,  4.38616239e-01f,  4.49611330e-01f,  4.60538711e-01f,  4.71396737e-01f,  4.82183772e-01f,
     4.92898192e-01f,  5.03538384e-01f,  5.14102744e-01f,  5.24589683e-01f,  5.34997620e-01f,  5.45324988e-01f,
     5.55570233e-01f,  5.65731811e-01f,  5.75808191e-01f,  5.85797857e-01f,  5.95699304e-01f,  6.05511041e-01f,
     6.15231591e-01f,  6.24859488e-01f,  6.34393284e-01f,  6.43831543e-01f,  6.53172843e-01f,  6.62415778e-01f,
     6.71558955e-01f,  6.80600998e-01f,  6.89540545e-01f,  6.98376249e-01f,  7.07106781e-01f,  7.15730825e-01f,
     7.24247083e-01f,  7.32654272e-01f,  7.40951125e-01f,  7.49136395e-01f,  7.57208847e-01f,  7.65167266e-01f,
     7.73010453e-01f,  7.80737229e-01f,  7.88346428e-01f,  7.95836905e-01f,  8.03207531e-01f,  8.10457198e-01f,
     8.17584813e-01f,  8.24589303e-01f,  8.31469612e-01f,  8.38224706e-01f,  8.44853565e-01f,  8.51355193e-01f,
     8.57728610e-01f,  8.63972856e-01f,  8.70086991e-01f,  8.76070094e-01f,  8.81921264e-01f,  8.87639620e-01f,
     8.93224301e-01f,  8.98674466e-01f,  9.03989293e-01f,  9.09167983e-01f,  9.14209756e-01f,  9.19113852e-01f,
     9.23879533e-01f,  9.28506080e-01f,  9.32992799e-01f,  9.37339012e-01f,  9.41544065e-01f,  9.45607325e-01f,
     9.49528181e-01f,  9.53306040e-01f,  9.56940336e-01f,  9.60430519e-01f,  9.63776066e-01f,  9.66976471e-01f,
     9.70031253e-01f,  9.72939952e-01f,  9.75702130e-01f,  9.78317371e-01f,  9.80785280e-01f,  9.83105487e-01f,
     9.85277642e-01f,  9.87301418e-01f,  9.89176510e-01f,  9.90902635e-01f,  9.92479535e-01f,  9.93906970e-01f,
     9.95184727e-01f,  9.96312612e-01f,  9.97290457e-01f,  9.98118113e-01f,  9.98795456e-01f,  9.99322385e-01f,
     9.99698819e-01f,  9.99924702e-01f,  1.00000000e+00f,  9.99924702e-01f,  9.99698819e-01f,  9.99322385e-01f,
     9.98795456e-01f,  9.98118113e-01f,  9.97290457e-01f,  9.96312612e-01f,  9.95184727e-01f,  9.93906970e-01f,
     9.92479535e-01f,  9.90902635e-01f,  9.89176510e-01f,  9.87301418e-01f,  9.85277642e-01f,  9.83105487e-01f,
     9.80785280e-01f,  9.78317371e-01f,  9.75702130e-01f,  9.72939952e-01f,  9.70031253e-01f,  9.66976471e-01f,
     9.63776066e-01f,  9.60430519e-01f,  9.56940336e-01f,  9.53306040e-01f,  9.49528181e-01f,  9.45607325e-01f,
     9.41544065e-01f,  9.37339012e-01f,  9.32992799e-01f,  9.28506080e-01f,  9.23879533e-01f,  9.19113852e-01f,
     9.14209756e-01f,  9.09167983e-01f,  9.03989293e-01f,  8.98674466e-01f,  8.93224301e-01f,  8.87639620e-01f,
     8.81921264e-01f,  8.76070094e-01f,  8.70086991e-01f,  8.63972856e-01f,  8.57728610e-01f,  8.51355193e-01f,
     8.44853565e-01f,  8.38224706e-01f,  8.31469612e-01f,  8.24589303e-01f,  8.17584813e-01f,  8.10457198e-01f,
     8.03207531e-01f,  7.95836905e-01f,  7.88346428e-01f,  7.80737229e-01f,  7.73010453e-01f,  7.65167266e-01f,
     7.57208847e-01f,  7.49136395e-01f,  7.40951125e-01f,  7.32654272e-01f,  7.24247083e-01f,  7.15730825e-01f,
     7.07106781e-01f,  6.98376249e-01f,  6.89540545e-01f,  6.80600998e-01f,  6.71558955e-01f,  6.62415778e-01f,
     6.53172843e-01f,  6.43831543e-01f,  6.34393284e-01f,  6.24859488e-01f,  6.15231591e-01f,  6.05511041e-01f,
     5.95699304e-01f,  5.85797857e-01f,  5.75808191e-01f,  5.65731811e-01f,  5.55570233e-01f,  5.45324988e-01f,
     5.34997620e-01f,  5.24589683e-01f,  5.14102744e-01f,  5.03538384e-01f,  4.92898192e-01f,  4.82183772e-01f,
     4.71396737e-01f,  4.60538711e-01f,  4.49611330e-01f,  4.38616239e-01f,  4.27555093e-01f,  4.16429560e-01f,
     4.05241314e-01f,  3.93992040e-01f,  3.82683432e-01f,  3.71317194e-01f,  3.59895037e-01f,  3.48418680e-01f,
     3.36889853e-01f,  3.25310292e-01f,  3.13681740e-01f,  3.02005949e-01f,  2.90284677e-01f,  2.78519689e-01f,
     2.66712757e-01f,  2.54865660e-01f,  2.42980180e-01f,  2.31058108e-01f,  2.19101240e-01f,  2.07111376e-01f,
     1.95090322e-01f,  1.83039888e-01f,  1.70961889e-01f,  1.58858143e-01f,  1.46730474e-01f,  1.34580709e-01f,
     1.22410675e-01f,  1.10222207e-01f,  9.80171403e-02f,  8.57973123e-02f,  7.35645636e-02f,  6.13207363e-02f,
     4.90676743e-02f,  3.68072229e-02f,  2.45412285e-02f,  1.22715383e-02f,
};

/* ---- Scratch workspace layout inside st->fft_buf[2 * ORB_RES_N] (ZERO stack arrays) ---- */
#define RES_OFF_BIN_GAIN   512U /* 257 floats: [512..768] */
#define RES_OFF_PL         769U /* 22 floats:  [769..790] */
#define RES_OFF_PY         791U /* 22 floats:  [791..812] */
#define RES_OFF_PX         813U /* 22 floats:  [813..834] */
#define RES_OFF_SHAT       835U /* 22 floats:  [835..856] */
#define RES_OFF_GBAND      857U /* 22 floats:  [857..878] */
#define RES_OFF_CNG        879U /* 22 floats:  [879..900] */

static inline uint32_t res_xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    if (x == 0U) x = 0x517CC1B7U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/* Zero-mean unit-variance TPDF sample for shaped CNG injection */
static inline float res_tpdf_unit(uint32_t *rng)
{
    float u1 = ((float)(int32_t)res_xorshift32(rng)) * (1.0f / 2147483648.0f);
    float u2 = ((float)(int32_t)res_xorshift32(rng)) * (1.0f / 2147483648.0f);
    return (u1 + u2) * 1.22474487f; /* sqrt(3/2) -> Var(u1+u2)=2/3 -> Var=1.0 */
}

static inline int16_t res_clamp_i16(float y)
{
    if (y >= 32767.0f) return 32767;
    if (y <= -32768.0f) return -32768;
    return (int16_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
}

/* ---- Portable 256-pt radix-2 complex FFT + 512-pt packed real FFT / IFFT ----
 * Packed layout matches espressif__dl_fft dl_rfft_f32_run identically:
 *   buf[0]     = Re(X[0])   (DC)
 *   buf[1]     = Re(X[256]) (Nyquist)
 *   buf[2*k]   = Re(X[k]), buf[2*k+1] = Im(X[k]) for k = 1..255
 */
static void cfft_256(float *buf, bool inverse)
{
    /* Bit-reversal permutation over 256 complex elements */
    uint32_t j = 0U;
    for (uint32_t i = 1U; i < 256U; i++) {
        uint32_t bit = 128U;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tr = buf[2U * i];
            float ti = buf[2U * i + 1U];
            buf[2U * i]      = buf[2U * j];
            buf[2U * i + 1U] = buf[2U * j + 1U];
            buf[2U * j]      = tr;
            buf[2U * j + 1U] = ti;
        }
    }

    /* Radix-2 DIT stages: len = 2, 4, 8, 16, 32, 64, 128, 256 */
    for (uint32_t len = 2U; len <= 256U; len <<= 1) {
        uint32_t half = len >> 1;
        uint32_t step = 512U / len; /* W_256^(k*256/len) = W_512^(k * 512/len) */
        for (uint32_t i = 0U; i < 256U; i += len) {
            for (uint32_t k = 0U; k < half; k++) {
                uint32_t idx = k * step;
                float wr = k_cos512[idx];
                float wi = inverse ? k_sin512[idx] : -k_sin512[idx];

                uint32_t p = 2U * (i + k);
                uint32_t q = 2U * (i + k + half);
                float ur = buf[p];
                float ui = buf[p + 1U];
                float vr = buf[q] * wr - buf[q + 1U] * wi;
                float vi = buf[q] * wi + buf[q + 1U] * wr;

                buf[p]      = ur + vr;
                buf[p + 1U] = ui + vi;
                buf[q]      = ur - vr;
                buf[q + 1U] = ui - vi;
            }
        }
    }

    if (inverse) {
        const float inv_m = 1.0f / 256.0f;
        for (uint32_t i = 0U; i < 512U; i++) {
            buf[i] *= inv_m;
        }
    }
}

static void res_rfft_512_portable(float *buf)
{
    cfft_256(buf, false);

    float z0r = buf[0];
    float z0i = buf[1];
    buf[0] = z0r + z0i; /* DC */
    buf[1] = z0r - z0i; /* Nyquist */

    for (uint32_t k = 1U; k < 128U; k++) {
        uint32_t nk = 256U - k;
        float z1r = buf[2U * k];
        float z1i = buf[2U * k + 1U];
        float z2r = buf[2U * nk];
        float z2i = buf[2U * nk + 1U];

        /* Even = 0.5*(Z1 + Z2*), Odd = -0.5j*(Z1 - Z2*) */
        float er = 0.5f * (z1r + z2r);
        float ei = 0.5f * (z1i - z2i);
        float or_ = 0.5f * (z1i + z2i);
        float oi  = -0.5f * (z1r - z2r);

        float c = k_cos512[k];
        float s = k_sin512[k];
        /* W_512^k * Odd = (c - j*s) * (or + j*oi) */
        float tr = c * or_ + s * oi;
        float ti = c * oi  - s * or_;

        buf[2U * k]       = er + tr;
        buf[2U * k + 1U]  = ei + ti;
        buf[2U * nk]      = er - tr;
        buf[2U * nk + 1U] = -(ei - ti);
    }
    /* k = 128: X[128] = conj(Z[128]) */
    buf[2U * 128U + 1U] = -buf[2U * 128U + 1U];
}

static void res_irfft_512_portable(float *buf)
{
    float x0   = buf[0];
    float x256 = buf[1];
    buf[0] = 0.5f * (x0 + x256);
    buf[1] = 0.5f * (x0 - x256);

    for (uint32_t k = 1U; k < 128U; k++) {
        uint32_t nk = 256U - k;
        float x1r = buf[2U * k];
        float x1i = buf[2U * k + 1U];
        float x2r = buf[2U * nk];
        float x2i = buf[2U * nk + 1U];

        /* E = 0.5*(X1 + X2*), W_O = 0.5*(X1 - X2*) */
        float er  = 0.5f * (x1r + x2r);
        float ei  = 0.5f * (x1i - x2i);
        float wor = 0.5f * (x1r - x2r);
        float woi = 0.5f * (x1i + x2i);

        float c = k_cos512[k];
        float s = k_sin512[k];
        /* O = conj(W_512^k) * W_O = (c + j*s) * (wor + j*woi) */
        float or_ = c * wor - s * woi;
        float oi  = c * woi + s * wor;

        /* Z[k] = E + j*O, Z[256-k] = (E - j*O)* */
        buf[2U * k]       = er - oi;
        buf[2U * k + 1U]  = ei + or_;
        buf[2U * nk]      = er + oi;
        buf[2U * nk + 1U] = -(ei - or_);
    }
    /* k = 128: Z[128] = conj(X[128]) */
    buf[2U * 128U + 1U] = -buf[2U * 128U + 1U];

    cfft_256(buf, true);
}

static inline void res_rfft_512(orb_res_t *st, float *buf)
{
#if defined(ESP_PLATFORM) && defined(ORB_RES_USE_DL_FFT) && (ORB_RES_USE_DL_FFT)
    if (st && st->fft_backend && (((uintptr_t)buf & 15U) == 0U)) {
        (void)dl_rfft_f32_run((dl_fft_f32_t *)st->fft_backend, buf);
        return;
    }
#else
    (void)st;
#endif
    res_rfft_512_portable(buf);
}

static inline void res_irfft_512(orb_res_t *st, float *buf)
{
#if defined(ESP_PLATFORM) && defined(ORB_RES_USE_DL_FFT) && (ORB_RES_USE_DL_FFT)
    if (st && st->fft_backend && (((uintptr_t)buf & 15U) == 0U)) {
        (void)dl_irfft_f32_run((dl_fft_f32_t *)st->fft_backend, buf);
        return;
    }
#else
    (void)st;
#endif
    res_irfft_512_portable(buf);
}

/* Compute exact Parseval band powers: sum_b P[b] == windowed time-domain mean-square power E[x^2] */
static float compute_band_powers(const float *spec, float *band_p)
{
    /* Parseval normalization for N=512, sum(w^2)=256: 1 / (512 * 256) */
    static const float k_scale = 1.0f / 131072.0f;
    float total = 0.0f;

    for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
        uint32_t k0 = k_band_edges[b];
        uint32_t k1 = k_band_edges[b + 1U];
        float acc = 0.0f;
        for (uint32_t k = k0; k < k1; k++) {
            if (k == 0U) {
                acc += spec[0] * spec[0];
            } else if (k == 256U) {
                acc += spec[1] * spec[1];
            } else {
                float re = spec[2U * k];
                float im = spec[2U * k + 1U];
                acc += 2.0f * (re * re + im * im);
            }
        }
        float p = acc * k_scale;
        band_p[b] = p;
        total += p;
    }
    return total;
}

/* Linearly interpolate 22 band gains at band centers to 257 FFT bins (0..256) */
static void interp_band_gains(const float *g_band, float *bin_gain)
{
    uint32_t k = 0U;
    while (k < ORB_RES_BINS && (float)k <= k_band_centers[0]) {
        bin_gain[k++] = g_band[0];
    }
    for (uint32_t b = 0U; b < ORB_RES_BANDS - 1U; b++) {
        float c0 = k_band_centers[b];
        float c1 = k_band_centers[b + 1U];
        float inv_span = 1.0f / (c1 - c0);
        float g0 = g_band[b];
        float dg = g_band[b + 1U] - g0;
        while (k < ORB_RES_BINS && (float)k <= c1) {
            float t = ((float)k - c0) * inv_span;
            bin_gain[k++] = g0 + t * dg;
        }
    }
    while (k < ORB_RES_BINS) {
        bin_gain[k++] = g_band[ORB_RES_BANDS - 1U];
    }
}

/* ---- Public Lifecycle ---- */

static void res_init_backend_and_defaults(orb_res_t *st)
{
#if defined(ESP_PLATFORM) && defined(ORB_RES_USE_DL_FFT) && (ORB_RES_USE_DL_FFT)
    if (!st->fft_backend) {
        /* Keep 512-pt RFFT tables in internal SRAM (~4 KB) for lowest PIE SIMD latency; fall back to PSRAM */
        st->fft_backend = (void *)dl_rfft_f32_init((int)ORB_RES_N, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!st->fft_backend) {
            st->fft_backend = (void *)dl_rfft_f32_init((int)ORB_RES_N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
    }
    if (!st->fft_io) {
        /* Symmetric 16-byte-aligned FFT I/O scratch: internal SRAM preferred, PSRAM fallback */
        st->fft_io = (float *)heap_caps_aligned_alloc(
            16U, ORB_RES_N * sizeof(float), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!st->fft_io) {
            st->fft_io = (float *)heap_caps_aligned_alloc(
                16U, ORB_RES_N * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
    }
#endif

    st->delta           = ORB_RES_DEFAULT_DELTA;
    st->beta            = ORB_RES_DEFAULT_BETA;
    st->g_min           = ORB_RES_DEFAULT_GMIN;
    st->g_min_cold      = ORB_RES_DEFAULT_GMIN_COLD;
    st->far_pwr_thresh  = ORB_RES_DEFAULT_FAR_PWR_THRESH;
    st->near_phi_thresh = ORB_RES_DEFAULT_NEAR_PHI_THRESH;
    st->near_min_bands  = ORB_RES_DEFAULT_NEAR_MIN_BANDS;
    st->cold_start      = true;
    st->prng            = 0x517CC1B7U;

    /* Initial per-band ambient floor summing to -66 dBFS (~2.5e-7), proportional to band width */
    for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
        float frac = (float)(k_band_edges[b + 1U] - k_band_edges[b]) / (float)ORB_RES_BINS;
        st->eta[b]    = 0.1f;
        st->nu[b]     = 1.0e-3f;
        st->py_env[b] = 0.0f;
        st->px_env[b] = 0.0f;
        st->noise[b]  = 2.5e-7f * frac;
        st->g_prev[b] = 1.0f;
    }
}

void orb_res_init(orb_res_t *st)
{
    if (!st) return;
    /* Pure first-time init: NEVER read any field of *st before zeroing */
    memset(st, 0, sizeof(*st));
    res_init_backend_and_defaults(st);
}

void orb_res_reset(orb_res_t *st)
{
    if (!st) return;
    /* Full state reset of an already-initialized live instance: preserve backend handles */
    void  *existing_backend = st->fft_backend;
    float *existing_io      = st->fft_io;
    memset(st, 0, sizeof(*st));
    st->fft_backend = existing_backend;
    st->fft_io      = existing_io;
    res_init_backend_and_defaults(st);
}

void orb_res_deinit(orb_res_t *st)
{
    if (!st) return;
#if defined(ESP_PLATFORM) && defined(ORB_RES_USE_DL_FFT) && (ORB_RES_USE_DL_FFT)
    if (st->fft_backend) {
        dl_rfft_f32_deinit((dl_fft_f32_t *)st->fft_backend);
        st->fft_backend = NULL;
    }
    if (st->fft_io) {
        heap_caps_free(st->fft_io);
        st->fft_io = NULL;
    }
#endif
}

void orb_res_reset_transients(orb_res_t *st)
{
    if (!st) return;
    /* Clear WOLA tails, envelopes & gain history across WS reconnect; keep eta/nu/noise */
    memset(st->mic_tail, 0, sizeof(st->mic_tail));
    memset(st->lin_tail, 0, sizeof(st->lin_tail));
    memset(st->ref_tail, 0, sizeof(st->ref_tail));
    memset(st->ola,      0, sizeof(st->ola));
    memset(st->py_env,   0, sizeof(st->py_env));
    memset(st->px_env,   0, sizeof(st->px_env));
    for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
        st->g_prev[b] = 1.0f;
    }
    st->near_confirm_hops = 0U;
    st->near_streak_hops  = 0U;
}

void orb_res_set_cold_start(orb_res_t *st, bool cold_start)
{
    if (!st) return;
    st->cold_start = cold_start;
}

/* ---- Single 256-sample (16 ms) WOLA Hop Processor (safe for out_256 == lin_256) ---- */

static void res_process_hop(orb_res_t *st,
                            const int16_t *mic_256,
                            const int16_t *ref_256,
                            const int16_t *lin_256,
                            int16_t *out_256,
                            bool dtd_hint,
                            bool cold_start,
                            float *out_bin_gain_257,
                            bool *out_near,
                            bool *out_far,
                            float *out_gain_db,
                            float *out_echo_pwr,
                            float *out_out_pwr)
{
    static const float k_inv_32768   = 1.0f / 32768.0f;
    static const float k_cng_max_tot = 1.0e-6f;     /* -60.0 dBFS strict total CNG cap */
    static const float k_cng_min_tot = 1.58489e-7f; /* -68.0 dBFS gentle CNG floor */
    static const float k_eps         = 1.0e-12f;

    float *fft_buf  = st->fft_io ? st->fft_io : st->fft_buf;
    float *bin_gain = st->fft_buf + RES_OFF_BIN_GAIN;
    float *p_l      = st->fft_buf + RES_OFF_PL;
    float *p_y      = st->fft_buf + RES_OFF_PY;
    float *p_x      = st->fft_buf + RES_OFF_PX;
    float *s_hat    = st->fft_buf + RES_OFF_SHAT;
    float *g_band   = st->fft_buf + RES_OFF_GBAND;
    float *cng_bin  = st->fft_buf + RES_OFF_CNG;

    /* 1a. Y = FFT(w * (mic - lin)) -> P_Y[22] */
    for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
        fft_buf[n] = k_win256[n] * (st->mic_tail[n] - st->lin_tail[n]);
        float y2 = ((float)mic_256[n] - (float)lin_256[n]) * k_inv_32768;
        fft_buf[ORB_RES_HOP + n] = k_win256[ORB_RES_HOP - n] * y2;
    }
    res_rfft_512(st, fft_buf);
    (void)compute_band_powers(fft_buf, p_y);

    /* 1b. X = FFT(w * ref) -> P_X[22] */
    for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
        fft_buf[n] = k_win256[n] * st->ref_tail[n];
        fft_buf[ORB_RES_HOP + n] = k_win256[ORB_RES_HOP - n] * ((float)ref_256[n] * k_inv_32768);
    }
    res_rfft_512(st, fft_buf);
    float tot_px = compute_band_powers(fft_buf, p_x);

    /* 1c. L = FFT(w * lin) -> P_L[22] (kept in fft_buf[0..511] for in-place gain & IFFT) */
    for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
        fft_buf[n] = k_win256[n] * st->lin_tail[n];
        fft_buf[ORB_RES_HOP + n] = k_win256[ORB_RES_HOP - n] * ((float)lin_256[n] * k_inv_32768);
    }
    res_rfft_512(st, fft_buf);
    float tot_pl = compute_band_powers(fft_buf, p_l);

    /* Save current 256 samples to analysis tails BEFORE writing out_256 (enables out == lin) */
    for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
        st->mic_tail[n] = (float)mic_256[n] * k_inv_32768;
        st->ref_tail[n] = (float)ref_256[n] * k_inv_32768;
        st->lin_tail[n] = (float)lin_256[n] * k_inv_32768;
    }

    /* 2. Reverberation tail envelopes P_tilde_Y, P_tilde_X (flush subnormals to avoid Xtensa FPU traps) */
    float tot_px_env = 0.0f;
    float tot_s_hat  = 0.0f;
    for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
        float dy = st->delta * st->py_env[b];
        float dx = st->delta * st->px_env[b];
        float py = (p_y[b] > dy) ? p_y[b] : dy;
        float px = (p_x[b] > dx) ? p_x[b] : dx;
        if (py < 1.0e-20f) py = 0.0f;
        if (px < 1.0e-20f) px = 0.0f;
        st->py_env[b] = py;
        st->px_env[b] = px;
        tot_px_env += px;
        s_hat[b] = st->eta[b] * py + st->nu[b] * px;
        tot_s_hat += s_hat[b];
    }

    /* 3. Far-end active detection (uses tail envelope so T60 reverberation is suppressed too) */
    bool far_active = (tot_px >= st->far_pwr_thresh) || (tot_px_env >= st->far_pwr_thresh);
    bool near_present = false;
    float mean_gain_db = 0.0f;
    st->hops++;

    if (!far_active) {
        /* Far-end silence exemption: track per-band ambient floor, ramp G -> 1 (<= +6 dB/hop), no CNG */
        if (tot_pl < 3.1622777e-5f) { /* < -45 dBFS: ambient only, ignore near speech */
            for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
                float a = (p_l[b] < st->noise[b]) ? 0.15f : 0.008f;
                st->noise[b] += a * (p_l[b] - st->noise[b]);
                if (st->noise[b] < 1.0e-10f) st->noise[b] = 1.0e-10f;
                if (st->noise[b] > 2.0e-6f)  st->noise[b] = 2.0e-6f;
            }
        }
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            float g = st->g_prev[b] * 2.0f;
            if (g > 1.0f) g = 1.0f;
            st->g_prev[b] = g;
            g_band[b] = g;
            cng_bin[b] = 0.0f;
        }
        st->near_confirm_hops = 0U;
        st->near_streak_hops  = 0U;
    } else {
        st->far_hops++;

        /* 4. Learning freeze:
         *   - broadband: >= 4 bands unexplained by echo+noise (+6 dB), OR
         *   - low-band vocal F0 (bands 1..3 = 100-400 Hz, echo-free below 450 Hz speaker HPF):
         *     protects narrowband female/male vocal F0 from poisoning eta/nu, OR
         *   - external dtd_hint from orb_aec_post. */
        uint32_t unexpl = 0U;
        float phi_low_pre = 0.0f;
        uint32_t low_unexpl = 0U;
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            float floor_b = s_hat[b] + st->noise[b] + 1.0e-10f;
            if (p_l[b] > 4.0f * floor_b) {
                unexpl++;
                if (b >= 1U && b <= 3U) {
                    low_unexpl++;
                    phi_low_pre += (p_l[b] - floor_b);
                }
            }
        }
        bool dt_freeze = cold_start ||
                         (unexpl >= 4U) ||
                         (low_unexpl >= 1U && phi_low_pre >= 3.1622777e-6f) || /* -55 dBFS F0 */
                         dtd_hint;
        if (dt_freeze) {
            st->dt_hops++;
        } else {
            /* Pure far-end update of eta[b] and nu[b] (guarded against noise-dominated bands) */
            for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
                float pl_ex = p_l[b] - st->noise[b];
                if (pl_ex < 0.0f) pl_ex = 0.0f;

                if (st->py_env[b] > 4.0f * st->noise[b] && st->py_env[b] > 1.0e-9f) {
                    float r_eta = pl_ex / (st->py_env[b] + 1.0e-10f);
                    float a = (r_eta > st->eta[b]) ? 0.25f : 0.01f;
                    st->eta[b] += a * (r_eta - st->eta[b]);
                    if (st->eta[b] < 1.0e-4f) st->eta[b] = 1.0e-4f;
                    if (st->eta[b] > 2.0f)    st->eta[b] = 2.0f;
                }

                if (st->px_env[b] > 4.0f * st->noise[b] && st->px_env[b] > 1.0e-9f) {
                    float rem = pl_ex - st->eta[b] * st->py_env[b];
                    if (rem < 0.0f) rem = 0.0f;
                    float r_nu = rem / (st->px_env[b] + 1.0e-10f);
                    float a = (r_nu > st->nu[b]) ? 0.10f : 0.01f;
                    st->nu[b] += a * (r_nu - st->nu[b]);
                    if (st->nu[b] < 1.0e-6f) st->nu[b] = 1.0e-6f;
                    if (st->nu[b] > 0.3f)    st->nu[b] = 0.3f;
                }
            }
        }

        /* Recompute S_hat after potential eta/nu update */
        tot_s_hat = 0.0f;
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            s_hat[b] = st->eta[b] * st->py_env[b] + st->nu[b] * st->px_env[b];
            tot_s_hat += s_hat[b];
        }

        /* 5. Near-end presence detection:
         *   - Broadband path: excess speech energy phi >= thresh across >= min_bands (3)
         *   - Vocal F0 path (100-400 Hz, bands 1..3): catches female/male vowels whose F0
         *     concentrates energy in 1-2 echo-free low bands while higher harmonics are masked
         *   - 2-hop (32 ms) confirmation eliminates isolated 1-hop echo onset transients
         *     (strong speech >= +6 dB above thresh confirms in 1 hop; zero hangover on offset). */
        float phi = 0.0f;
        float phi_low = 0.0f;
        uint32_t near_bands = 0U;
        uint32_t low_bands = 0U;
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            float echo_thresh = st->beta * s_hat[b] + 2.0f * st->noise[b];
            float ex = p_l[b] - echo_thresh;
            if (ex > 0.0f) {
                phi += ex;
                if (ex > 1.5e-7f && p_l[b] > 1.5f * echo_thresh) {
                    near_bands++;
                }
                if (b >= 1U && b <= 3U) {
                    phi_low += ex;
                    if (p_l[b] > 4.0f * (s_hat[b] + st->noise[b] + 1.0e-10f)) {
                        low_bands++;
                    }
                }
            }
        }
        bool raw_broad = (phi >= st->near_phi_thresh) && (near_bands >= st->near_min_bands);
        bool raw_low   = (phi_low >= (1.5849f * st->near_phi_thresh)) && (low_bands >= 1U); /* >= -45.0 dBFS in 100-400 Hz */
        /* Single-hop fast confirm ONLY on unmistakable loud vocal F0 (>= -38 dBFS in 100-400 Hz)
         * so isolated 1-hop broadband echo/click transients can NEVER false-trigger near_present. */
        bool strong_near = (phi_low >= (7.9433f * st->near_phi_thresh) && low_bands >= 1U);
        bool raw_near  = (!cold_start) && (raw_broad || raw_low);
        if (raw_near) {
            if (st->near_confirm_hops < 255U) st->near_confirm_hops++;
            if (st->near_confirm_hops >= 2U || strong_near) {
                near_present = true;
                st->near_hops++;
                if (st->near_streak_hops < 255U) st->near_streak_hops++;
            }
        } else {
            st->near_confirm_hops = 0U;
            st->near_streak_hops  = 0U;
        }

        /* 6. Per-band Wiener gain with instant attack and <= +6 dB/hop release */
        float g_min_eff = cold_start ? st->g_min_cold : st->g_min;
        float g_lin_sum = 0.0f;
        float g_w_num   = 0.0f;
        float g_w_den   = 0.0f;
        float tot_noise = 0.0f;
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            float g;
            if (cold_start) {
                /* During linear AEC cold-start (before ERLE >= 12 dB), clamp all bands to
                 * g_min_cold (-36 dB) so unconverged echo never leaks before Y = mic - lin forms. */
                g = g_min_eff;
            } else {
                float ratio = (st->beta * s_hat[b]) / (p_l[b] + k_eps);
                g = (ratio < 1.0f) ? sqrtf(1.0f - ratio) : 0.0f;
                if (g < g_min_eff) g = g_min_eff;
            }
            float g_cap = st->g_prev[b] * 2.0f;
            if (g_cap < g_min_eff) g_cap = g_min_eff;
            if (g > g_cap) g = g_cap;
            st->g_prev[b] = g;
            g_band[b] = g;
            g_lin_sum += g;
            g_w_num   += s_hat[b] * g;
            g_w_den   += s_hat[b];
            tot_noise += st->noise[b];
        }
        float g_mean = (g_w_den > 1.0e-11f)
                     ? (g_w_num / g_w_den)
                     : (g_lin_sum * (1.0f / (float)ORB_RES_BANDS));
        mean_gain_db = 20.0f * log10f(g_mean + 1.0e-6f);

        /* Shaped comfort noise per-bin variance (total capped strictly <= -60.0 dBFS) */
        float cng_scale = 1.0f;
        if (tot_noise > k_cng_max_tot) {
            cng_scale = k_cng_max_tot / tot_noise;
        } else if (tot_noise < k_cng_min_tot && tot_noise > 1.0e-12f) {
            cng_scale = k_cng_min_tot / tot_noise;
        }
        for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
            uint32_t k0 = k_band_edges[b];
            uint32_t k1 = k_band_edges[b + 1U];
            uint32_t c0 = (k0 == 0U) ? 1U : k0;
            uint32_t c1 = (k1 > 256U) ? 256U : k1;
            uint32_t n_cng_bins = (c1 > c0) ? (c1 - c0) : 1U;
            cng_bin[b] = (st->noise[b] * cng_scale) / (float)n_cng_bins;
        }
    }

    /* 7. Interpolate per-band gains to 257 FFT bins and optionally export for exact decomposition */
    interp_band_gains(g_band, bin_gain);
    if (out_bin_gain_257) {
        memcpy(out_bin_gain_257, bin_gain, ORB_RES_BINS * sizeof(float));
    }

    /* Apply spectral gains & per-band shaped CNG (skipping DC=0 and Nyquist=256 for CNG) */
    fft_buf[0] *= bin_gain[0];
    fft_buf[1] *= bin_gain[256];
    uint32_t rng = st->prng;
    for (uint32_t b = 0U; b < ORB_RES_BANDS; b++) {
        uint32_t k0 = k_band_edges[b];
        uint32_t k1 = k_band_edges[b + 1U];
        float gb = g_band[b];
        float p_bin_cng = cng_bin[b];
        float sig = 0.0f;
        if (far_active && gb < 0.99f && p_bin_cng > 0.0f) {
            float comp = 1.0f - gb * gb;
            if (comp > 0.0f) {
                /* Exact Parseval CNG std hoisted to band rate: sigma = (N/2) * sqrt(p_k * (1 - G_b^2)) */
                sig = 256.0f * sqrtf(p_bin_cng * comp);
            }
        }
        for (uint32_t k = k0; k < k1; k++) {
            if (k == 0U || k == 256U) continue;
            float gk = bin_gain[k];
            float re = fft_buf[2U * k] * gk;
            float im = fft_buf[2U * k + 1U] * gk;
            if (sig > 0.0f) {
                re += sig * res_tpdf_unit(&rng);
                im += sig * res_tpdf_unit(&rng);
            }
            fft_buf[2U * k]      = re;
            fft_buf[2U * k + 1U] = im;
        }
    }
    st->prng = rng;

    /* 8. Inverse 512-pt real FFT + sqrt-Hann WOLA synthesis */
    res_irfft_512(st, fft_buf);
    float out_sq = 0.0f;
    for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
        float y = st->ola[n] + k_win256[n] * fft_buf[n];
        st->ola[n] = k_win256[ORB_RES_HOP - n] * fft_buf[ORB_RES_HOP + n];
        out_sq += y * y;
        out_256[n] = res_clamp_i16(y * 32768.0f);
    }
    float out_pwr = out_sq * (1.0f / (float)ORB_RES_HOP);

    if (far_active) {
        st->stat_gain_db_sum += mean_gain_db;
        st->stat_echo_db_sum += 10.0f * log10f(tot_s_hat + 1.0e-12f);
        st->stat_out_db_sum  += 10.0f * log10f(out_pwr + 1.0e-12f);
    }

    if (out_near)     *out_near     = near_present;
    if (out_far)      *out_far      = far_active;
    if (out_gain_db)  *out_gain_db  = mean_gain_db;
    if (out_echo_pwr) *out_echo_pwr = tot_s_hat;
    if (out_out_pwr)  *out_out_pwr  = out_pwr;
}

void orb_res_process_512_ex(orb_res_t *st,
                            const int16_t *mic_512,
                            const int16_t *ref_512,
                            const int16_t *lin_512,
                            int16_t *out_512,
                            bool dtd_hint,
                            bool cold_start,
                            float *out_hop_gains_2x257,
                            orb_res_info_t *info)
{
    if (!lin_512 || !out_512) return;
    if (!st || !mic_512 || !ref_512) {
        if (out_512 != lin_512) {
            memcpy(out_512, lin_512, ORB_RES_N * sizeof(int16_t));
        }
        if (info) memset(info, 0, sizeof(*info));
        return;
    }

    st->cold_start = cold_start;

    bool near0 = false, far0 = false;
    bool near1 = false, far1 = false;
    float gdb0 = 0.0f, gdb1 = 0.0f;
    float ep0 = 0.0f, ep1 = 0.0f;
    float op0 = 0.0f, op1 = 0.0f;

    res_process_hop(st, mic_512, ref_512, lin_512, out_512,
                    dtd_hint, cold_start,
                    out_hop_gains_2x257,
                    &near0, &far0, &gdb0, &ep0, &op0);
    bool t1_0 = (st->near_streak_hops >= ORB_RES_TIER1_NEAR_HOPS);

    res_process_hop(st, mic_512 + ORB_RES_HOP, ref_512 + ORB_RES_HOP,
                    lin_512 + ORB_RES_HOP, out_512 + ORB_RES_HOP,
                    dtd_hint, cold_start,
                    out_hop_gains_2x257 ? (out_hop_gains_2x257 + ORB_RES_BINS) : NULL,
                    &near1, &far1, &gdb1, &ep1, &op1);
    bool t1_1 = (st->near_streak_hops >= ORB_RES_TIER1_NEAR_HOPS);

    if (info) {
        info->hop_near[0]    = near0;
        info->hop_near[1]    = near1;
        info->near_present   = near0 || near1;
        info->hop_far[0]     = far0;
        info->hop_far[1]     = far1;
        info->far_active     = far0 || far1;
        info->tier1_near_req = t1_0 || t1_1;
        if (far0 && far1) {
            info->mean_gain_db = 0.5f * (gdb0 + gdb1);
        } else if (far0) {
            info->mean_gain_db = gdb0;
        } else if (far1) {
            info->mean_gain_db = gdb1;
        } else {
            info->mean_gain_db = 0.0f;
        }
        info->echo_est_dbfs = 10.0f * log10f(0.5f * (ep0 + ep1) + 1.0e-12f);
        info->out_dbfs      = 10.0f * log10f(0.5f * (op0 + op1) + 1.0e-12f);
    }
}

void orb_res_process_512(orb_res_t *st,
                         const int16_t *mic_512,
                         const int16_t *ref_512,
                         const int16_t *lin_512,
                         int16_t *out_512,
                         bool dtd_hint,
                         orb_res_info_t *info)
{
    bool cold = st ? st->cold_start : false;
    orb_res_process_512_ex(st, mic_512, ref_512, lin_512, out_512, dtd_hint, cold, NULL, info);
}

void orb_res_apply_gains_512(const int16_t *in_512,
                             int16_t *out_512,
                             const float *hop_gains_2x257,
                             float *in_tail_256,
                             float *ola_256,
                             float *fft_scratch_512)
{
    if (!in_512 || !out_512 || !hop_gains_2x257 || !in_tail_256 || !ola_256 || !fft_scratch_512) {
        return;
    }
    static const float k_inv_32768 = 1.0f / 32768.0f;

    for (uint32_t h = 0U; h < 2U; h++) {
        const int16_t *in_h  = in_512  + h * ORB_RES_HOP;
        int16_t       *out_h = out_512 + h * ORB_RES_HOP;
        const float   *g     = hop_gains_2x257 + h * ORB_RES_BINS;

        for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
            fft_scratch_512[n] = k_win256[n] * in_tail_256[n];
            float v = (float)in_h[n] * k_inv_32768;
            fft_scratch_512[ORB_RES_HOP + n] = k_win256[ORB_RES_HOP - n] * v;
            in_tail_256[n] = v;
        }
        res_rfft_512_portable(fft_scratch_512);
        fft_scratch_512[0] *= g[0];
        fft_scratch_512[1] *= g[256];
        for (uint32_t k = 1U; k < 256U; k++) {
            float gk = g[k];
            fft_scratch_512[2U * k]      *= gk;
            fft_scratch_512[2U * k + 1U] *= gk;
        }
        res_irfft_512_portable(fft_scratch_512);
        for (uint32_t n = 0U; n < ORB_RES_HOP; n++) {
            float y = ola_256[n] + k_win256[n] * fft_scratch_512[n];
            ola_256[n] = k_win256[ORB_RES_HOP - n] * fft_scratch_512[ORB_RES_HOP + n];
            out_h[n] = res_clamp_i16(y * 32768.0f);
        }
    }
}
