// Custom native sceAudio threaded software mixer for PlayStation Vita.
//
// Runs on a dedicated Vita CPU core (Core 2) so audio mixing, 3D spatialization,
// cutscene ring streaming, and Ogg Vorbis CD soundtrack decoding add near-zero
// load to the main game + sceGxm thread at 333/111 MHz stock clocks.

#include "Win95/stdSound.h"

#ifdef STDSOUND_VITA

#include "Gui/jkGUISound.h"
#include "Main/Main.h"
#include "stdPlatform.h"
#include "General/stdMath.h"
#include "jk.h"

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <vorbis/vorbisfile.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#define VITA_AUDIO_RATE       44100
#define VITA_AUDIO_SAMPLES    1024
#define VITA_MAX_VOICES       64
#define VITA_CUTSCENE_RING    (256 * 1024)

// Refcounted sample data (DirectSound DuplicateSoundBuffer semantics)
typedef struct vitaSample {
    int      refs;
    void*    data;
    int      bufferBytes;
    int      bStereo;
    int      bitsPerSample;
    uint32_t nSamplesPerSec;
} vitaSample;

typedef struct vitaVoice {
    int                 active;
    int                 looping;
    stdSoundVitaBuffer* owner;
    vitaSample*         sample;
    uint64_t            posFp;      // 48.16 fixed-point frame index (avoids 32-bit overflow on >3s clips)
    uint32_t            stepFp;     // 16.16 fixed-point step per output frame
    uint32_t            totalFrames;
    float               gainL;
    float               gainR;
} vitaVoice;

// Mixer thread & state
static int                s_audioReady = 0;
static volatile int       s_audioRun = 0;
static volatile int       s_audioSuspended = 0;
static int                s_audioPort = -1;

void stdSound_VitaSetSuspended(int suspended)
{
    s_audioSuspended = suspended ? 1 : 0;
}
static SceUID             s_audioThd = -1;
static SceKernelLwMutexWork s_audioMtx;
static int                s_mtxInitted = 0;

static vitaVoice          s_voices[VITA_MAX_VOICES];
static int16_t            s_mixOut[2][VITA_AUDIO_SAMPLES * 2] __attribute__((aligned(64)));
static int32_t            s_mixAccum[VITA_AUDIO_SAMPLES * 2];

// 3D listener state
static rdVector3          s_listenerPos  = { 0.0f, 0.0f, 0.0f };
static rdVector3          s_listenerLook = { 0.0f, 1.0f, 0.0f };
static rdVector3          s_listenerUp   = { 0.0f, 0.0f, 1.0f };
static rdVector3          s_listenerRight = { 1.0f, 0.0f, 0.0f };

// Gapless cutscene PCM ring buffer
static uint8_t*           s_csRing = NULL;
static uint32_t           s_csRingW = 0;
static uint32_t           s_csRingR = 0;
static uint32_t           s_csRate = 22050;
static int                s_csStereo = 1;
static int                s_csBits = 16;
static uint32_t           s_csFracFp = 0;
static int16_t            s_csLastL = 0, s_csLastR = 0;
static int                s_csActive = 0;

// Ogg Vorbis CD soundtrack streaming (driven by stdMci.c)
static OggVorbis_File     s_oggFile;
static int                s_oggOpen = 0;
static int                s_oggRate = 44100;
static int                s_oggChans = 2;
static float              s_oggVol = 1.0f;
static int16_t            s_oggPcm[2048];
static int                s_oggPcmFrames = 0;
static int                s_oggPcmPos = 0;
static uint32_t           s_oggFracFp = 0;
static int                s_oggEnded = 0;

static inline void vita_audio_lock(void)
{
    if (s_mtxInitted)
        sceKernelLockLwMutex(&s_audioMtx, 1, NULL);
}

static inline void vita_audio_unlock(void)
{
    if (s_mtxInitted)
        sceKernelUnlockLwMutex(&s_audioMtx, 1);
}

static void vita_compute_voice_gains(const stdSoundVitaBuffer* buf, float* outL, float* outR)
{
    float vol = (float)buf->vol;
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.5f) vol = 1.5f;

    float pan = (float)buf->pan; // -1..+1
    if (buf->bIs3D) {
        float dx = (float)(buf->pos.x - s_listenerPos.x);
        float dy = (float)(buf->pos.y - s_listenerPos.y);
        float dz = (float)(buf->pos.z - s_listenerPos.z);
        float distSq = dx * dx + dy * dy + dz * dz;
        float dist = sqrtf(distSq);

        // Smooth inverse-distance rolloff
        float atten = 1.0f / (1.0f + dist * 0.12f);
        vol *= atten;

        if (dist > 1e-4f) {
            float rx = (float)s_listenerRight.x;
            float ry = (float)s_listenerRight.y;
            float rz = (float)s_listenerRight.z;
            pan = (dx * rx + dy * ry + dz * rz) / dist;
        } else {
            pan = 0.0f;
        }
    }

    if (pan < -1.0f) pan = -1.0f;
    if (pan >  1.0f) pan =  1.0f;

    // Constant-power-ish stereo pan
    float gL = (pan <= 0.0f) ? 1.0f : (1.0f - pan);
    float gR = (pan >= 0.0f) ? 1.0f : (1.0f + pan);
    *outL = vol * gL;
    *outR = vol * gR;
}

static void vita_sample_unref_locked(vitaSample* smp)
{
    if (!smp)
        return;
    if (--smp->refs > 0)
        return;
    if (smp->data)
        free(smp->data);
    free(smp);
}

// Mix one voice into s_mixAccum
static void vita_mix_voice(vitaVoice* v)
{
    vitaSample* s = v->sample;
    if (!s || !s->data || v->totalFrames == 0) {
        v->active = 0;
        return;
    }

    int32_t gL = (int32_t)(v->gainL * 32768.0f);
    int32_t gR = (int32_t)(v->gainR * 32768.0f);
    uint64_t pos = v->posFp;
    uint64_t step = (uint64_t)v->stepFp;
    uint64_t totalFp = ((uint64_t)v->totalFrames) << 16;

    // Fast-skip silent voices without reading sample memory
    if (gL == 0 && gR == 0) {
        pos += step * VITA_AUDIO_SAMPLES;
        if (pos >= totalFp) {
            if (v->looping) {
                pos %= totalFp;
            } else {
                v->active = 0;
                if (v->owner) {
                    v->owner->bPlaying = 0;
                    v->owner->voiceIdx = -1;
                }
                vita_sample_unref_locked(v->sample);
                v->sample = NULL;
                v->owner = NULL;
                return;
            }
        }
        v->posFp = pos;
        return;
    }

    const int is16 = (s->bitsPerSample == 16);
    const int isStereo = s->bStereo;

    if (is16 && !isStereo) {
        const int16_t* pcm16 = (const int16_t*)s->data;
        for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
            if (pos >= totalFp) {
                if (v->looping) { pos %= totalFp; }
                else {
                    v->active = 0;
                    if (v->owner) { v->owner->bPlaying = 0; v->owner->voiceIdx = -1; }
                    vita_sample_unref_locked(v->sample); v->sample = NULL; v->owner = NULL;
                    return;
                }
            }
            int32_t smp = pcm16[pos >> 16];
            s_mixAccum[i * 2 + 0] += (smp * gL) >> 15;
            s_mixAccum[i * 2 + 1] += (smp * gR) >> 15;
            pos += step;
        }
    } else if (is16 && isStereo) {
        const int16_t* pcm16 = (const int16_t*)s->data;
        for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
            if (pos >= totalFp) {
                if (v->looping) { pos %= totalFp; }
                else {
                    v->active = 0;
                    if (v->owner) { v->owner->bPlaying = 0; v->owner->voiceIdx = -1; }
                    vita_sample_unref_locked(v->sample); v->sample = NULL; v->owner = NULL;
                    return;
                }
            }
            uint32_t idx = (uint32_t)(pos >> 16);
            s_mixAccum[i * 2 + 0] += ((int32_t)pcm16[idx * 2 + 0] * gL) >> 15;
            s_mixAccum[i * 2 + 1] += ((int32_t)pcm16[idx * 2 + 1] * gR) >> 15;
            pos += step;
        }
    } else if (!is16 && !isStereo) {
        const uint8_t* pcm8 = (const uint8_t*)s->data;
        for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
            if (pos >= totalFp) {
                if (v->looping) { pos %= totalFp; }
                else {
                    v->active = 0;
                    if (v->owner) { v->owner->bPlaying = 0; v->owner->voiceIdx = -1; }
                    vita_sample_unref_locked(v->sample); v->sample = NULL; v->owner = NULL;
                    return;
                }
            }
            int32_t smp = ((int32_t)pcm8[pos >> 16] - 128) << 8;
            s_mixAccum[i * 2 + 0] += (smp * gL) >> 15;
            s_mixAccum[i * 2 + 1] += (smp * gR) >> 15;
            pos += step;
        }
    } else {
        const uint8_t* pcm8 = (const uint8_t*)s->data;
        for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
            if (pos >= totalFp) {
                if (v->looping) { pos %= totalFp; }
                else {
                    v->active = 0;
                    if (v->owner) { v->owner->bPlaying = 0; v->owner->voiceIdx = -1; }
                    vita_sample_unref_locked(v->sample); v->sample = NULL; v->owner = NULL;
                    return;
                }
            }
            uint32_t idx = (uint32_t)(pos >> 16);
            int32_t sL = ((int32_t)pcm8[idx * 2 + 0] - 128) << 8;
            int32_t sR = ((int32_t)pcm8[idx * 2 + 1] - 128) << 8;
            s_mixAccum[i * 2 + 0] += (sL * gL) >> 15;
            s_mixAccum[i * 2 + 1] += (sR * gR) >> 15;
            pos += step;
        }
    }

    v->posFp = pos;
}

// Mix cutscene streaming ring buffer
static void vita_mix_cutscene(void)
{
    if (!s_csActive || !s_csRing)
        return;

    uint32_t frameBytes = (uint32_t)(s_csStereo ? 2 : 1) * (uint32_t)(s_csBits == 16 ? 2 : 1);
    if (frameBytes == 0)
        return;

    uint32_t stepFp = (uint32_t)(((uint64_t)s_csRate << 16) / VITA_AUDIO_RATE);
    float csVol = (float)jkGuiSound_cutsceneVolume;
    if (csVol < 0.0f) csVol = 0.0f;
    if (csVol > 1.0f) csVol = 1.0f;
    int32_t csVolFp = (int32_t)(csVol * 32768.0f);

    for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
        uint32_t avail = s_csRingW - s_csRingR;
        if (avail < frameBytes) {
            // Brief underrun: output silence without tearing down stream state
            break;
        }

        while (s_csFracFp >= 65536u) {
            s_csFracFp -= 65536u;
            if (s_csRingW - s_csRingR < frameBytes)
                break;
            uint32_t r = s_csRingR % VITA_CUTSCENE_RING;
            uint8_t tmp[4];
            for (uint32_t b = 0; b < frameBytes; b++) {
                tmp[b] = s_csRing[(r + b) % VITA_CUTSCENE_RING];
            }
            s_csRingR += frameBytes;

            if (s_csBits == 16) {
                const int16_t* p16 = (const int16_t*)tmp;
                s_csLastL = p16[0];
                s_csLastR = s_csStereo ? p16[1] : p16[0];
            } else {
                s_csLastL = (int16_t)(((int32_t)tmp[0] - 128) << 8);
                s_csLastR = s_csStereo ? (int16_t)(((int32_t)tmp[1] - 128) << 8) : s_csLastL;
            }
        }

        s_mixAccum[i * 2 + 0] += ((int32_t)s_csLastL * csVolFp) >> 15;
        s_mixAccum[i * 2 + 1] += ((int32_t)s_csLastR * csVolFp) >> 15;
        s_csFracFp += stepFp;
    }
}

// Mix Ogg Vorbis CD soundtrack
static void vita_mix_music(void)
{
    if (!s_oggOpen || s_oggEnded)
        return;

    int32_t volFp = (int32_t)(s_oggVol * 32768.0f);
    uint32_t stepFp = (uint32_t)(((uint64_t)s_oggRate << 16) / VITA_AUDIO_RATE);

    for (int i = 0; i < VITA_AUDIO_SAMPLES; i++) {
        while (s_oggPcmPos >= s_oggPcmFrames) {
            int section = 0;
            long bytes = ov_read(&s_oggFile, (char*)s_oggPcm, sizeof(s_oggPcm), 0, 2, 1, &section);
            if (bytes == 0) {
                // Seamless Ogg soundtrack loop
                if (ov_pcm_seek(&s_oggFile, 0) == 0) {
                    bytes = ov_read(&s_oggFile, (char*)s_oggPcm, sizeof(s_oggPcm), 0, 2, 1, &section);
                }
            }
            if (bytes <= 0) {
                s_oggEnded = 1;
                return;
            }
            s_oggPcmFrames = (int)(bytes / (s_oggChans * 2));
            s_oggPcmPos = 0;
        }

        int32_t sL, sR;
        if (s_oggChans == 2) {
            sL = s_oggPcm[s_oggPcmPos * 2 + 0];
            sR = s_oggPcm[s_oggPcmPos * 2 + 1];
        } else {
            sL = sR = s_oggPcm[s_oggPcmPos];
        }

        s_mixAccum[i * 2 + 0] += (sL * volFp) >> 15;
        s_mixAccum[i * 2 + 1] += (sR * volFp) >> 15;

        s_oggFracFp += stepFp;
        while (s_oggFracFp >= 65536u) {
            s_oggFracFp -= 65536u;
            s_oggPcmPos++;
        }
    }
}

static int vita_audio_thread(SceSize args, void* argp)
{
    (void)args;
    (void)argp;
    int bufIdx = 0;

    while (s_audioRun) {
        if (s_audioSuspended) {
            sceKernelDelayThread(20000);
            continue;
        }
        memset(s_mixAccum, 0, sizeof(s_mixAccum));

        vita_audio_lock();
        for (int v = 0; v < VITA_MAX_VOICES; v++) {
            if (s_voices[v].active) {
                vita_mix_voice(&s_voices[v]);
            }
        }
        vita_mix_cutscene();
        vita_mix_music();
        vita_audio_unlock();

        // Soft-clamp 32-bit accumulator -> double-buffered 16-bit stereo DMA output
        int16_t* outBuf = s_mixOut[bufIdx];
        for (int i = 0; i < VITA_AUDIO_SAMPLES * 2; i++) {
            int32_t s = s_mixAccum[i];
            if (s >  32767) s =  32767;
            if (s < -32768) s = -32768;
            outBuf[i] = (int16_t)s;
        }

        sceAudioOutOutput(s_audioPort, outBuf);
        bufIdx ^= 1;
    }

    return 0;
}

// -----------------------------------------------------------------------------
// Public stdSound API
// -----------------------------------------------------------------------------
int stdSound_Startup()
{
    if (s_audioReady)
        return 1;

    memset(s_voices, 0, sizeof(s_voices));

    if (!s_mtxInitted) {
        sceKernelCreateLwMutex(&s_audioMtx, "jkdf2_aud_mtx", 0, 0, NULL);
        s_mtxInitted = 1;
    }

    s_audioPort = sceAudioOutOpenPort(
        SCE_AUDIO_OUT_PORT_TYPE_BGM,
        VITA_AUDIO_SAMPLES,
        VITA_AUDIO_RATE,
        SCE_AUDIO_OUT_MODE_STEREO);
    if (s_audioPort < 0)
        return 0;

    int vols[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(s_audioPort, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);

    s_audioRun = 1;
    // High real-time audio priority (0x40) on Core 2 so game/IO spikes never starve audio DMA
    s_audioThd = sceKernelCreateThread("jkdf2_audio", vita_audio_thread, 0x40, 0x10000, 0, 0x00040000, NULL);
    if (s_audioThd < 0) {
        s_audioThd = sceKernelCreateThread("jkdf2_audio", vita_audio_thread, 0x40, 0x10000, 0, 0, NULL);
    }
    if (s_audioThd >= 0) {
        sceKernelStartThread(s_audioThd, 0, NULL);
    }

    s_audioReady = 1;
    return 1;
}

void stdSound_Shutdown()
{
    if (!s_audioReady)
        return;

    s_audioRun = 0;
    if (s_audioThd >= 0) {
        sceKernelWaitThreadEnd(s_audioThd, NULL, NULL);
        sceKernelDeleteThread(s_audioThd);
        s_audioThd = -1;
    }

    vita_audio_lock();
    for (int i = 0; i < VITA_MAX_VOICES; i++) {
        if (s_voices[i].active) {
            vita_sample_unref_locked(s_voices[i].sample);
            s_voices[i].active = 0;
            s_voices[i].sample = NULL;
            s_voices[i].owner = NULL;
        }
    }
    if (s_oggOpen) {
        ov_clear(&s_oggFile);
        s_oggOpen = 0;
    }
    if (s_csRing) {
        free(s_csRing);
        s_csRing = NULL;
    }
    vita_audio_unlock();

    if (s_audioPort >= 0) {
        sceAudioOutReleasePort(s_audioPort);
        s_audioPort = -1;
    }

    s_audioReady = 0;
}

void stdSound_SetMenuVolume(flex_t a1)
{
    stdSound_fMenuVolume = a1;
}

stdSound_buffer_t* stdSound_BufferCreate(int bStereo, uint32_t nSamplesPerSec, uint16_t bitsPerSample, int bufferLen)
{
    stdSoundVitaBuffer* buf = (stdSoundVitaBuffer*)STD_ALLOC(sizeof(stdSoundVitaBuffer));
    if (!buf)
        return NULL;
    memset(buf, 0, sizeof(*buf));

    vitaSample* smp = (vitaSample*)malloc(sizeof(vitaSample));
    if (!smp) {
        STD_FREE(buf);
        return NULL;
    }
    memset(smp, 0, sizeof(*smp));
    smp->refs = 1;
    smp->bStereo = bStereo ? 1 : 0;
    smp->bitsPerSample = bitsPerSample ? bitsPerSample : 16;
    smp->nSamplesPerSec = nSamplesPerSec ? nSamplesPerSec : 22050;
    smp->bufferBytes = bufferLen;
    if (bufferLen > 0) {
        smp->data = calloc(1, (size_t)bufferLen);
    }

    buf->pSample = smp;
    buf->data = smp->data;
    buf->bStereo = smp->bStereo;
    buf->bitsPerSample = smp->bitsPerSample;
    buf->nSamplesPerSec = smp->nSamplesPerSec;
    buf->freqHz = smp->nSamplesPerSec;
    buf->bufferBytes = bufferLen;
    buf->bufferLen = bufferLen;
    buf->vol = 1.0f;
    buf->pan = 0.0f;
    buf->refcnt = 1;
    buf->voiceIdx = -1;
    return buf;
}

void* stdSound_BufferSetData(stdSound_buffer_t* sound, int bufferBytes, int32_t* bufferMaxSize)
{
    if (!sound || !sound->pSample)
        return NULL;

    vita_audio_lock();
    vitaSample* smp = (vitaSample*)sound->pSample;
    if (bufferBytes > smp->bufferBytes) {
        void* newData = realloc(smp->data, (size_t)bufferBytes);
        if (!newData) {
            vita_audio_unlock();
            return NULL;
        }
        smp->data = newData;
        smp->bufferBytes = bufferBytes;
        sound->data = newData;
        sound->bufferBytes = bufferBytes;
        sound->bufferLen = bufferBytes;
    }

    void* ret = smp->data;
    if (bufferMaxSize)
        *bufferMaxSize = smp->bufferBytes;
    vita_audio_unlock();
    return ret;
}

int stdSound_BufferUnlock(stdSound_buffer_t* sound, void* buffer, int bufferRead)
{
    (void)sound;
    (void)buffer;
    (void)bufferRead;
    return 1;
}

void stdSound_BufferRelease(stdSound_buffer_t* sound)
{
    if (!sound)
        return;

    stdSound_BufferStop(sound);

    vita_audio_lock();
    if (sound->pSample) {
        vita_sample_unref_locked((vitaSample*)sound->pSample);
        sound->pSample = NULL;
    }
    vita_audio_unlock();

    STD_FREE(sound);
}

int stdSound_BufferReset(stdSound_buffer_t* sound)
{
    if (!sound)
        return 0;
    vita_audio_lock();
    if (sound->voiceIdx >= 0 && sound->voiceIdx < VITA_MAX_VOICES && s_voices[sound->voiceIdx].owner == sound) {
        s_voices[sound->voiceIdx].posFp = 0;
    }
    vita_audio_unlock();
    return 1;
}

int stdSound_BufferPlay(stdSound_buffer_t* buf, int loop)
{
    if (!s_audioReady || !buf || !buf->pSample)
        return 0;

    vitaSample* smp = (vitaSample*)buf->pSample;
    if (!smp->data || smp->bufferBytes <= 0)
        return 0;

    uint32_t frameBytes = (uint32_t)(smp->bStereo ? 2 : 1) * (uint32_t)(smp->bitsPerSample == 16 ? 2 : 1);
    if (frameBytes == 0)
        return 0;
    uint32_t totalFrames = (uint32_t)smp->bufferBytes / frameBytes;
    if (totalFrames == 0)
        return 0;

    vita_audio_lock();

    // Reuse existing voice if already playing, else find a free slot
    int slot = -1;
    if (buf->voiceIdx >= 0 && buf->voiceIdx < VITA_MAX_VOICES && s_voices[buf->voiceIdx].owner == buf) {
        slot = buf->voiceIdx;
    } else {
        for (int i = 0; i < VITA_MAX_VOICES; i++) {
            if (!s_voices[i].active) {
                slot = i;
                break;
            }
        }
        // Steal oldest non-looping voice if full
        if (slot < 0) {
            for (int i = 0; i < VITA_MAX_VOICES; i++) {
                if (!s_voices[i].looping) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) slot = 0;
            if (s_voices[slot].owner) {
                s_voices[slot].owner->bPlaying = 0;
                s_voices[slot].owner->voiceIdx = -1;
            }
            vita_sample_unref_locked(s_voices[slot].sample);
            s_voices[slot].sample = NULL;
        }
    }

    vitaVoice* v = &s_voices[slot];
    if (v->sample != smp) {
        if (v->sample)
            vita_sample_unref_locked(v->sample);
        smp->refs++;
        v->sample = smp;
    }
    v->owner       = buf;
    v->active      = 1;
    v->looping     = loop ? 1 : 0;
    v->posFp       = 0;
    v->totalFrames = totalFrames;
    uint32_t hz    = buf->freqHz ? buf->freqHz : smp->nSamplesPerSec;
    v->stepFp      = (uint32_t)(((uint64_t)hz << 16) / VITA_AUDIO_RATE);
    vita_compute_voice_gains(buf, &v->gainL, &v->gainR);

    buf->bPlaying = 1;
    buf->bLooping = loop ? 1 : 0;
    buf->voiceIdx = slot;

    vita_audio_unlock();
    return 1;
}

int stdSound_BufferQueueAfterAnother(stdSound_buffer_t* bufPrev, stdSound_buffer_t* bufNext)
{
    (void)bufPrev;
    if (!s_audioReady || !bufNext || !bufNext->pSample)
        return 0;

    vitaSample* smp = (vitaSample*)bufNext->pSample;
    if (!smp->data || smp->bufferBytes <= 0)
        return 0;

    vita_audio_lock();
    if (!s_csRing) {
        s_csRing = (uint8_t*)malloc(VITA_CUTSCENE_RING);
        s_csRingW = 0;
        s_csRingR = 0;
        s_csFracFp = 0;
    }
    if (s_csRing) {
        s_csRate = smp->nSamplesPerSec ? smp->nSamplesPerSec : 22050;
        s_csStereo = smp->bStereo;
        s_csBits = smp->bitsPerSample;

        uint32_t used = s_csRingW - s_csRingR;
        uint32_t space = (used < VITA_CUTSCENE_RING) ? (VITA_CUTSCENE_RING - used) : 0;
        uint32_t toWrite = ((uint32_t)smp->bufferBytes < space) ? (uint32_t)smp->bufferBytes : space;
        uint32_t w = s_csRingW % VITA_CUTSCENE_RING;
        uint32_t first = (toWrite < VITA_CUTSCENE_RING - w) ? toWrite : (VITA_CUTSCENE_RING - w);
        if (first)
            memcpy(s_csRing + w, smp->data, first);
        if (toWrite > first)
            memcpy(s_csRing, (const uint8_t*)smp->data + first, toWrite - first);
        s_csRingW += toWrite;
        s_csActive = 1;
    }
    vita_audio_unlock();
    return 1;
}

void stdSound_BufferUnqueueProcessed(stdSound_buffer_t* buf)
{
    (void)buf;
}

void stdSound_BufferSetPan(stdSound_buffer_t* a1, flex_t a2)
{
    if (!a1)
        return;
    a1->pan = a2;
    vita_audio_lock();
    if (a1->voiceIdx >= 0 && a1->voiceIdx < VITA_MAX_VOICES && s_voices[a1->voiceIdx].owner == a1) {
        vita_compute_voice_gains(a1, &s_voices[a1->voiceIdx].gainL, &s_voices[a1->voiceIdx].gainR);
    }
    vita_audio_unlock();
}

void stdSound_BufferSetFrequency(stdSound_buffer_t* a1, int a2)
{
    if (!a1 || a2 <= 0)
        return;
    a1->freqHz = (uint32_t)a2;
    vita_audio_lock();
    if (a1->voiceIdx >= 0 && a1->voiceIdx < VITA_MAX_VOICES && s_voices[a1->voiceIdx].owner == a1) {
        s_voices[a1->voiceIdx].stepFp = (uint32_t)(((uint64_t)a1->freqHz << 16) / VITA_AUDIO_RATE);
    }
    vita_audio_unlock();
}

stdSound_buffer_t* stdSound_BufferDuplicate(stdSound_buffer_t* sound)
{
    if (!sound || !sound->pSample)
        return NULL;

    stdSoundVitaBuffer* dup = (stdSoundVitaBuffer*)STD_ALLOC(sizeof(stdSoundVitaBuffer));
    if (!dup)
        return NULL;

    memcpy(dup, sound, sizeof(*dup));
    dup->bIsCopy = 1;
    dup->bPlaying = 0;
    dup->voiceIdx = -1;

    vita_audio_lock();
    ((vitaSample*)sound->pSample)->refs++;
    vita_audio_unlock();

    return dup;
}

void stdSound_IA3D_idk(flex_t a) { (void)a; }

int stdSound_BufferStop(stdSound_buffer_t* a1)
{
    if (!a1)
        return 0;

    vita_audio_lock();
    if (a1->voiceIdx >= 0 && a1->voiceIdx < VITA_MAX_VOICES && s_voices[a1->voiceIdx].owner == a1) {
        vitaVoice* v = &s_voices[a1->voiceIdx];
        v->active = 0;
        v->owner = NULL;
        vita_sample_unref_locked(v->sample);
        v->sample = NULL;
    }
    a1->bPlaying = 0;
    a1->voiceIdx = -1;
    vita_audio_unlock();
    return 1;
}

void stdSound_BufferSetVolume(stdSound_buffer_t* a1, flex_t a2)
{
    if (!a1)
        return;
    a1->vol = a2;
    vita_audio_lock();
    if (a1->voiceIdx >= 0 && a1->voiceIdx < VITA_MAX_VOICES && s_voices[a1->voiceIdx].owner == a1) {
        vita_compute_voice_gains(a1, &s_voices[a1->voiceIdx].gainL, &s_voices[a1->voiceIdx].gainR);
    }
    vita_audio_unlock();
}

int stdSound_3DSetMode(stdSound_3dBuffer_t* a1, int a2)
{
    if (!a1)
        return 0;
    a1->bIs3D = (a2 == 0) ? 1 : 0; // DS3DMODE_NORMAL == 0
    return 1;
}

stdSound_3dBuffer_t* stdSound_BufferQueryInterface(stdSound_buffer_t* a1)
{
    if (a1)
        a1->bIs3D = 1;
    return a1;
}

void stdSound_CommitDeferredSettings()
{
    vita_audio_lock();
    for (int i = 0; i < VITA_MAX_VOICES; i++) {
        if (s_voices[i].active && s_voices[i].owner && s_voices[i].owner->bIs3D) {
            vita_compute_voice_gains(s_voices[i].owner, &s_voices[i].gainL, &s_voices[i].gainR);
        }
    }
    vita_audio_unlock();
}

void stdSound_SetPositionOrientation(rdVector3* pos, rdVector3* lvec, rdVector3* uvec)
{
    vita_audio_lock();
    if (pos)  s_listenerPos = *pos;
    if (lvec) s_listenerLook = *lvec;
    if (uvec) s_listenerUp = *uvec;
    // right = look x up
    s_listenerRight.x = s_listenerLook.y * s_listenerUp.z - s_listenerLook.z * s_listenerUp.y;
    s_listenerRight.y = s_listenerLook.z * s_listenerUp.x - s_listenerLook.x * s_listenerUp.z;
    s_listenerRight.z = s_listenerLook.x * s_listenerUp.y - s_listenerLook.y * s_listenerUp.x;
    vita_audio_unlock();
}

void stdSound_SetPosition(stdSound_buffer_t* sound, rdVector3* pos)
{
    if (!sound || !pos)
        return;
    sound->pos = *pos;
}

void stdSound_SetVelocity(stdSound_buffer_t* sound, rdVector3* vel)
{
    if (!sound || !vel)
        return;
    sound->vel = *vel;
}

int stdSound_IsPlaying(stdSound_buffer_t* a1, rdVector3* pos)
{
    (void)pos;
    if (!a1)
        return 0;
    return a1->bPlaying;
}

void stdSound_3DBufferRelease(stdSound_3dBuffer_t* p3DBuffer)
{
    (void)p3DBuffer;
}

// -----------------------------------------------------------------------------
// Ogg Vorbis CD Music Hooks (called from src/Win95/stdMci.c)
// -----------------------------------------------------------------------------
int vitaMusic_PlayFile(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f)
        return 0;

    OggVorbis_File vf;
    if (ov_open_callbacks(f, &vf, NULL, 0, OV_CALLBACKS_DEFAULT) != 0) {
        fclose(f);
        return 0;
    }

    vorbis_info* vi = ov_info(&vf, -1);
    int rate = vi ? (int)vi->rate : 44100;
    int chans = vi ? vi->channels : 2;

    vita_audio_lock();
    if (s_oggOpen) {
        ov_clear(&s_oggFile);
        s_oggOpen = 0;
    }
    s_oggFile = vf;
    s_oggOpen = 1;
    s_oggRate = rate;
    s_oggChans = chans;
    s_oggPcmFrames = 0;
    s_oggPcmPos = 0;
    s_oggFracFp = 0;
    s_oggEnded = 0;
    vita_audio_unlock();
    return 1;
}

void vitaMusic_Stop(void)
{
    vita_audio_lock();
    if (s_oggOpen) {
        ov_clear(&s_oggFile);
        s_oggOpen = 0;
    }
    s_oggEnded = 0;
    vita_audio_unlock();
}

void vitaMusic_SetVolume(float vol)
{
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    s_oggVol = vol;
}

int vitaMusic_IsPlaying(void)
{
    return (s_oggOpen && !s_oggEnded) ? 1 : 0;
}

// Direct PCM push for SceAvPlayer hardware MP4 cutscenes (avoids opening a 2nd audio port)
int vitaSound_PushCutscenePcm(const void* pcm, uint32_t bytes, uint32_t sampleRate, int channels)
{
    if (!s_audioReady || !pcm || bytes == 0)
        return 0;

    vita_audio_lock();
    if (!s_csRing) {
        s_csRing = (uint8_t*)malloc(VITA_CUTSCENE_RING);
        s_csRingW = 0;
        s_csRingR = 0;
        s_csFracFp = 0;
    }
    if (!s_csRing) {
        vita_audio_unlock();
        return 0;
    }

    // Keep max ~70 ms buffered (~3 packets @ 44.1 kHz stereo) so SceAvPlayer's A/V clock advances smoothly
    const uint32_t maxQueued = 12288u;
    uint32_t used = s_csRingW - s_csRingR;
    if (used + bytes > maxQueued) {
        vita_audio_unlock();
        return 0; // caller will delay briefly to maintain A/V sync
    }

    s_csRate = sampleRate ? sampleRate : 44100;
    s_csStereo = (channels == 1) ? 0 : 1;
    s_csBits = 16;

    uint32_t w = s_csRingW % VITA_CUTSCENE_RING;
    uint32_t first = (bytes < VITA_CUTSCENE_RING - w) ? bytes : (VITA_CUTSCENE_RING - w);
    if (first)
        memcpy(s_csRing + w, pcm, first);
    if (bytes > first)
        memcpy(s_csRing, (const uint8_t*)pcm + first, bytes - first);
    s_csRingW += bytes;
    s_csActive = 1;
    vita_audio_unlock();
    return 1;
}

void vitaSound_StopCutscenePcm(void)
{
    vita_audio_lock();
    s_csRingW = 0;
    s_csRingR = 0;
    s_csFracFp = 0;
    s_csLastL = 0;
    s_csLastR = 0;
    s_csActive = 0;
    vita_audio_unlock();
}

#endif // STDSOUND_VITA
