#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_asr_file.h
 * @brief Short-utterance file transcription client (POST /v1/audio/transcriptions).
 *
 * Wraps raw 16kHz mono s16le PCM into a 44-byte RIFF/WAV header in PSRAM and
 * uploads via multipart/form-data. Recommended for 3-5s push-to-talk prompts.
 */

#define SVC_ASR_FILE_DEFAULT_URL   "https://api.mosi.cn/v1/audio/transcriptions"
#define SVC_ASR_FILE_DEFAULT_MODEL "moss-transcribe-diarize-flash-2026-09-02"

typedef struct {
    const char *url;               /**< NULL -> SVC_ASR_FILE_DEFAULT_URL */
    const char *model;             /**< NULL -> SVC_ASR_FILE_DEFAULT_MODEL */
    const char *api_key;           /**< NULL -> read via orb_net_get_api_key() */
    uint32_t    sample_rate;       /**< Default 16000 */
    uint16_t    channels;          /**< Default 1 */
    uint32_t    connect_timeout_ms;/**< Default 10000 */
    uint32_t    read_timeout_ms;   /**< Default 60000 */
} svc_asr_file_config_t;

typedef struct {
    int      http_status;
    int      err;
    uint32_t elapsed_ms;
    double   audio_duration_s;
    char    *text;        /**< Allocated with orb_net_malloc; free with svc_asr_file_result_free */
    char    *error_msg;   /**< Optional API error message */
} svc_asr_file_result_t;

/** Wrap raw s16le PCM into a WAV and transcribe synchronously. */
int svc_asr_file_transcribe_pcm(
    const svc_asr_file_config_t *cfg,
    const uint8_t               *pcm_data,
    size_t                       pcm_len,
    svc_asr_file_result_t       *out_res
);

/** Upload an already-formatted WAV buffer and transcribe synchronously. */
int svc_asr_file_transcribe_wav(
    const svc_asr_file_config_t *cfg,
    const uint8_t               *wav_data,
    size_t                       wav_len,
    svc_asr_file_result_t       *out_res
);

/** Free heap strings inside svc_asr_file_result_t. */
void svc_asr_file_result_free(svc_asr_file_result_t *res);

#ifdef __cplusplus
}
#endif
