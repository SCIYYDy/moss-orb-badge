#include "sim_audio_vpio.h"

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VPIO_SAMPLE_RATE    16000.0
#define VPIO_FRAME_SAMPLES  320U    /* 20 ms @ 16 kHz */
#define VPIO_MAX_IO_FRAMES  4096U
#define VPIO_FIFO_CAP       2048U

typedef struct {
    AudioComponentInstance unit;
    sim_vpio_render_cb_t   render_cb;
    sim_vpio_capture_cb_t  capture_cb;
    void                  *user_ctx;

    float                 *cap_f32;
    int16_t                cap_fifo[VPIO_FIFO_CAP];
    size_t                 cap_fifo_len;

    atomic_bool            running;
    atomic_bool            bypass_vp;
} vpio_ctx_t;

static vpio_ctx_t s_vpio;

static inline int16_t float_to_i16(float s)
{
    if (s > 1.0f) s = 1.0f;
    else if (s < -1.0f) s = -1.0f;
    int32_t v = (int32_t)lroundf(s * 32767.0f);
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static OSStatus vpio_render_callback(void *inRefCon,
                                     AudioUnitRenderActionFlags *ioActionFlags,
                                     const AudioTimeStamp *inTimeStamp,
                                     UInt32 inBusNumber,
                                     UInt32 inNumberFrames,
                                     AudioBufferList *ioData)
{
    (void)ioActionFlags;
    (void)inTimeStamp;
    (void)inBusNumber;

    vpio_ctx_t *ctx = (vpio_ctx_t *)inRefCon;
    if (!ctx || !ioData || ioData->mNumberBuffers == 0) {
        return noErr;
    }

    float *out = (float *)ioData->mBuffers[0].mData;
    if (!out || inNumberFrames == 0) {
        return noErr;
    }

    if (!atomic_load(&ctx->running) || !ctx->render_cb) {
        memset(out, 0, inNumberFrames * sizeof(float));
        return noErr;
    }

    int16_t tmp[512];
    UInt32 offset = 0;
    while (offset < inNumberFrames) {
        UInt32 chunk = inNumberFrames - offset;
        if (chunk > 512U) chunk = 512U;
        ctx->render_cb(tmp, (size_t)chunk, ctx->user_ctx);
        for (UInt32 i = 0; i < chunk; i++) {
            out[offset + i] = (float)tmp[i] * (1.0f / 32768.0f);
        }
        offset += chunk;
    }

    /* Zero any extra buffers if present */
    for (UInt32 b = 1; b < ioData->mNumberBuffers; b++) {
        if (ioData->mBuffers[b].mData && ioData->mBuffers[b].mDataByteSize > 0) {
            memset(ioData->mBuffers[b].mData, 0, ioData->mBuffers[b].mDataByteSize);
        }
    }
    return noErr;
}

static OSStatus vpio_input_callback(void *inRefCon,
                                    AudioUnitRenderActionFlags *ioActionFlags,
                                    const AudioTimeStamp *inTimeStamp,
                                    UInt32 inBusNumber,
                                    UInt32 inNumberFrames,
                                    AudioBufferList *ioData)
{
    (void)ioData;
    vpio_ctx_t *ctx = (vpio_ctx_t *)inRefCon;
    if (!ctx || !atomic_load(&ctx->running) || !ctx->unit || !ctx->cap_f32 || inNumberFrames == 0) {
        return noErr;
    }
    if (inNumberFrames > VPIO_MAX_IO_FRAMES) {
        inNumberFrames = VPIO_MAX_IO_FRAMES;
    }

    AudioBufferList abl;
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = 1;
    abl.mBuffers[0].mDataByteSize   = inNumberFrames * (UInt32)sizeof(float);
    abl.mBuffers[0].mData           = ctx->cap_f32;

    OSStatus st = AudioUnitRender(ctx->unit, ioActionFlags, inTimeStamp,
                                  inBusNumber, inNumberFrames, &abl);
    if (st != noErr) {
        return st;
    }

    bool aec_on = !atomic_load(&ctx->bypass_vp);
    UInt32 offset = 0;
    while (offset < inNumberFrames) {
        size_t space = VPIO_FIFO_CAP - ctx->cap_fifo_len;
        if (space == 0) {
            ctx->cap_fifo_len = 0;
            space = VPIO_FIFO_CAP;
        }
        size_t take = (size_t)(inNumberFrames - offset);
        if (take > space) take = space;
        for (size_t i = 0; i < take; i++) {
            ctx->cap_fifo[ctx->cap_fifo_len + i] = float_to_i16(ctx->cap_f32[offset + i]);
        }
        ctx->cap_fifo_len += take;
        offset += (UInt32)take;

        while (ctx->cap_fifo_len >= VPIO_FRAME_SAMPLES) {
            if (ctx->capture_cb) {
                ctx->capture_cb(ctx->cap_fifo, VPIO_FRAME_SAMPLES, aec_on, ctx->user_ctx);
            }
            ctx->cap_fifo_len -= VPIO_FRAME_SAMPLES;
            if (ctx->cap_fifo_len > 0) {
                memmove(ctx->cap_fifo, &ctx->cap_fifo[VPIO_FRAME_SAMPLES],
                        ctx->cap_fifo_len * sizeof(int16_t));
            }
        }
    }

    return noErr;
}

static void apply_vp_bypass(AudioComponentInstance unit, bool bypass_vp)
{
    if (!unit) return;
    UInt32 val = bypass_vp ? 1U : 0U;
    OSStatus st = AudioUnitSetProperty(unit,
                                       kAUVoiceIOProperty_BypassVoiceProcessing,
                                       kAudioUnitScope_Global,
                                       1,
                                       &val,
                                       sizeof(val));
    if (st != noErr) {
        (void)AudioUnitSetProperty(unit,
                                   kAUVoiceIOProperty_BypassVoiceProcessing,
                                   kAudioUnitScope_Global,
                                   0,
                                   &val,
                                   sizeof(val));
    }
}

bool sim_audio_vpio_start(sim_vpio_render_cb_t render_cb,
                          sim_vpio_capture_cb_t capture_cb,
                          void *user_ctx)
{
    if (atomic_load(&s_vpio.running)) {
        return true;
    }

    memset(&s_vpio, 0, sizeof(s_vpio));
    s_vpio.render_cb  = render_cb;
    s_vpio.capture_cb = capture_cb;
    s_vpio.user_ctx   = user_ctx;
    atomic_store(&s_vpio.bypass_vp, false);

    s_vpio.cap_f32 = (float *)calloc(VPIO_MAX_IO_FRAMES, sizeof(float));
    if (!s_vpio.cap_f32) {
        return false;
    }

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType         = kAudioUnitType_Output;
    desc.componentSubType      = kAudioUnitSubType_VoiceProcessingIO;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        fprintf(stderr, "[sim-audio] VoiceProcessingIO component not found\n");
        free(s_vpio.cap_f32);
        s_vpio.cap_f32 = NULL;
        return false;
    }

    OSStatus st = AudioComponentInstanceNew(comp, &s_vpio.unit);
    if (st != noErr || !s_vpio.unit) {
        fprintf(stderr, "[sim-audio] VoiceProcessingIO AudioComponentInstanceNew failed (%d)\n",
                (int)st);
        free(s_vpio.cap_f32);
        s_vpio.cap_f32 = NULL;
        return false;
    }

    UInt32 enable = 1U;
    st = AudioUnitSetProperty(s_vpio.unit, kAudioOutputUnitProperty_EnableIO,
                              kAudioUnitScope_Output, 0, &enable, sizeof(enable));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO enable output failed (%d)\n", (int)st);
        goto fail;
    }
    st = AudioUnitSetProperty(s_vpio.unit, kAudioOutputUnitProperty_EnableIO,
                              kAudioUnitScope_Input, 1, &enable, sizeof(enable));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO enable input failed (%d)\n", (int)st);
        goto fail;
    }

    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = VPIO_SAMPLE_RATE;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                             kAudioFormatFlagIsNonInterleaved;
    asbd.mBitsPerChannel   = 32;
    asbd.mChannelsPerFrame = 1;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = sizeof(float);
    asbd.mBytesPerPacket   = sizeof(float);

    st = AudioUnitSetProperty(s_vpio.unit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO set output stream format failed (%d)\n", (int)st);
        goto fail;
    }
    st = AudioUnitSetProperty(s_vpio.unit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Output, 1, &asbd, sizeof(asbd));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO set input stream format failed (%d)\n", (int)st);
        goto fail;
    }

    UInt32 max_frames = VPIO_MAX_IO_FRAMES;
    (void)AudioUnitSetProperty(s_vpio.unit, kAudioUnitProperty_MaximumFramesPerSlice,
                               kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));

    AURenderCallbackStruct rcb;
    rcb.inputProc       = vpio_render_callback;
    rcb.inputProcRefCon = &s_vpio;
    st = AudioUnitSetProperty(s_vpio.unit, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0, &rcb, sizeof(rcb));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO set render callback failed (%d)\n", (int)st);
        goto fail;
    }

    AURenderCallbackStruct icb;
    icb.inputProc       = vpio_input_callback;
    icb.inputProcRefCon = &s_vpio;
    st = AudioUnitSetProperty(s_vpio.unit, kAudioOutputUnitProperty_SetInputCallback,
                              kAudioUnitScope_Global, 1, &icb, sizeof(icb));
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO set input callback failed (%d)\n", (int)st);
        goto fail;
    }

    st = AudioUnitInitialize(s_vpio.unit);
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO AudioUnitInitialize failed (%d)\n", (int)st);
        goto fail;
    }

    apply_vp_bypass(s_vpio.unit, false);
    UInt32 agc = 1U;
    (void)AudioUnitSetProperty(s_vpio.unit, kAUVoiceIOProperty_VoiceProcessingEnableAGC,
                               kAudioUnitScope_Global, 1, &agc, sizeof(agc));

    atomic_store(&s_vpio.running, true);
    st = AudioOutputUnitStart(s_vpio.unit);
    if (st != noErr) {
        fprintf(stderr, "[sim-audio] VPIO AudioOutputUnitStart failed (%d)\n", (int)st);
        atomic_store(&s_vpio.running, false);
        AudioUnitUninitialize(s_vpio.unit);
        goto fail;
    }

    return true;

fail:
    if (s_vpio.unit) {
        AudioComponentInstanceDispose(s_vpio.unit);
        s_vpio.unit = NULL;
    }
    free(s_vpio.cap_f32);
    s_vpio.cap_f32 = NULL;
    return false;
}

void sim_audio_vpio_stop(void)
{
    if (!s_vpio.unit && !atomic_load(&s_vpio.running)) {
        return;
    }
    atomic_store(&s_vpio.running, false);
    if (s_vpio.unit) {
        AudioOutputUnitStop(s_vpio.unit);
        AudioUnitUninitialize(s_vpio.unit);
        AudioComponentInstanceDispose(s_vpio.unit);
        s_vpio.unit = NULL;
    }
    free(s_vpio.cap_f32);
    s_vpio.cap_f32 = NULL;
    s_vpio.cap_fifo_len = 0;
}

bool sim_audio_vpio_is_running(void)
{
    return atomic_load(&s_vpio.running);
}

void sim_audio_vpio_set_bypass(bool bypass_vp)
{
    atomic_store(&s_vpio.bypass_vp, bypass_vp);
    if (s_vpio.unit) {
        apply_vp_bypass(s_vpio.unit, bypass_vp);
    }
}

bool sim_audio_vpio_is_aec_active(void)
{
    return atomic_load(&s_vpio.running) && !atomic_load(&s_vpio.bypass_vp);
}

#else

bool sim_audio_vpio_start(sim_vpio_render_cb_t render_cb,
                          sim_vpio_capture_cb_t capture_cb,
                          void *user_ctx)
{
    (void)render_cb;
    (void)capture_cb;
    (void)user_ctx;
    return false;
}

void sim_audio_vpio_stop(void) {}
bool sim_audio_vpio_is_running(void) { return false; }
void sim_audio_vpio_set_bypass(bool bypass_vp) { (void)bypass_vp; }
bool sim_audio_vpio_is_aec_active(void) { return false; }

#endif
