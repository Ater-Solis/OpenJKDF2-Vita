// Native PS Vita hardware H.264/AAC cutscene player (SceAvPlayer).
//
// When OpenJKDF2 requests a cutscene (e.g. "resource/video/01-02a.smk" or
// "resource/video/jkmintro.san"), vitaVideo_TryPlayMp4() checks for a matching
// ".mp4" file in the same folder. If found, it decodes via Vita's hardware
// Media Engine DSP (zero CPU video decode, <0.3s load time, stutter-free audio)
// and renders directly to sceGxm via hardware YVU420 -> RGB texture sampling.
// If no .mp4 exists, returns 0 so jkCutscene falls back to libsmacker/libsmusher.

#ifdef TARGET_VITA

#include <psp2/avplayer.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/gxm.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/stat.h>

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void std3D_VitaDrawYuvFrame(const void* yuvData, uint32_t width, uint32_t height);
extern void std3D_VitaFinishGpu(void);
extern void std3D_VitaSetVideoVblankMode(int enabled);
extern void vita_early_log(const char* msg);
extern int  vitaSound_PushCutscenePcm(const void* pcm, uint32_t bytes, uint32_t sampleRate, int channels);
extern void vitaSound_StopCutscenePcm(void);

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define VITA_AV_MAX_TEX_BLOCKS 16

// SceAvPlayer event IDs (from Vita hardware/Sony headers)
#define VITA_AV_EVENT_STATE_STOP  0x01
#define VITA_AV_EVENT_STATE_READY 0x02
#define VITA_AV_EVENT_STATE_PLAY  0x03
#define VITA_AV_EVENT_WARNING_ID  0x10
#define VITA_AV_EVENT_ERROR       0x09

typedef struct vitaAvTexBlock {
    SceUID uid;
    void*  ptr;
} vitaAvTexBlock;

static vitaAvTexBlock s_avTexBlocks[VITA_AV_MAX_TEX_BLOCKS];
static int s_avModuleLoaded = 0;

typedef struct vitaAvEventState {
    volatile int sawPlay;
    volatile int sawStop;
    volatile int sawError;
    volatile int32_t lastEventId;
} vitaAvEventState;

static void av_event_cb(void* p, int32_t argEventId, int32_t argSourceId, void* argEventData)
{
    (void)argSourceId;
    (void)argEventData;
    vitaAvEventState* st = (vitaAvEventState*)p;
    if (!st)
        return;
    st->lastEventId = argEventId;
    if (argEventId == VITA_AV_EVENT_STATE_PLAY || argEventId == VITA_AV_EVENT_STATE_READY) {
        st->sawPlay = 1;
    } else if (argEventId == VITA_AV_EVENT_STATE_STOP) {
        st->sawStop = 1;
    } else if (argEventId == VITA_AV_EVENT_ERROR) {
        st->sawError = 1;
    }
}

static void* av_alloc(void* arg, uint32_t align, uint32_t size)
{
    (void)arg;
    if (align < 16) align = 16;
    return memalign(align, size);
}

static void av_free(void* arg, void* ptr)
{
    (void)arg;
    free(ptr);
}

static void* av_alloc_tex(void* arg, uint32_t align, uint32_t size)
{
    (void)arg;
    (void)align;
    // Venezia hardware H.264 decoder requires physically contiguous non-cached main RAM
    // (PHYCONT_NC_RW); it cannot DMA decoded video frames into CDRAM!
    size_t allocSize = ALIGN_UP(size, 1024 * 1024);
    SceUID uid = sceKernelAllocMemBlock("jkdf2_avtex", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, allocSize, NULL);
    if (uid < 0) {
        allocSize = ALIGN_UP(size, 4 * 1024);
        uid = sceKernelAllocMemBlock("jkdf2_avtex", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, allocSize, NULL);
    }
    if (uid < 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "vitaVideo: av_alloc_tex failed size=%u uid=0x%08X\n", (unsigned)size, (unsigned)uid);
        vita_early_log(buf);
        return NULL;
    }

    void* mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    int mapRes = sceGxmMapMemory(mem, allocSize, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
    if (mapRes < 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "vitaVideo: sceGxmMapMemory failed 0x%08X\n", (unsigned)mapRes);
        vita_early_log(buf);
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    for (int i = 0; i < VITA_AV_MAX_TEX_BLOCKS; i++) {
        if (!s_avTexBlocks[i].ptr) {
            s_avTexBlocks[i].uid = uid;
            s_avTexBlocks[i].ptr = mem;
            break;
        }
    }
    return mem;
}

static void av_free_tex(void* arg, void* ptr)
{
    (void)arg;
    if (!ptr)
        return;
    for (int i = 0; i < VITA_AV_MAX_TEX_BLOCKS; i++) {
        if (s_avTexBlocks[i].ptr == ptr) {
            sceGxmUnmapMemory(ptr);
            sceKernelFreeMemBlock(s_avTexBlocks[i].uid);
            s_avTexBlocks[i].uid = -1;
            s_avTexBlocks[i].ptr = NULL;
            return;
        }
    }
}

typedef struct vitaAvAudioCtx {
    SceAvPlayerHandle player;
    volatile int      running;
    volatile uint32_t pkts;
    volatile uint32_t rate;
    volatile int      ch;
    volatile int      peak;
} vitaAvAudioCtx;

static int vita_av_audio_thread(SceSize args, void* argp)
{
    (void)args;
    vitaAvAudioCtx* ctx = *(vitaAvAudioCtx**)argp;

    SceAvPlayerFrameInfo aFrame;
    memset(&aFrame, 0, sizeof(aFrame));

    while (ctx->running) {
        if (sceAvPlayerIsActive(ctx->player) && sceAvPlayerGetAudioData(ctx->player, &aFrame)) {
            if (aFrame.pData) {
                uint32_t rate = aFrame.details.audio.sampleRate ? aFrame.details.audio.sampleRate : 44100;
                int ch = (aFrame.details.audio.channelCount == 1) ? 1 : 2;
                ctx->pkts++;
                ctx->rate = rate;
                ctx->ch = ch;
                if (ctx->peak == 0) {
                    const int16_t* s16 = (const int16_t*)aFrame.pData;
                    for (int k = 0; k < 256; k++) {
                        int v = s16[k] < 0 ? -s16[k] : s16[k];
                        if (v > ctx->peak) ctx->peak = v;
                    }
                }
                // SceAvPlayer delivers 1024 samples per audio packet (16-bit PCM)
                uint32_t bytes = 1024u * (uint32_t)ch * 2u;
                while (ctx->running && !vitaSound_PushCutscenePcm(aFrame.pData, bytes, rate, ch)) {
                    sceKernelDelayThread(4000);
                }
            }
        } else {
            sceKernelDelayThread(2000);
        }
    }

    vitaSound_StopCutscenePcm();
    return 0;
}

int vitaVideo_FindMp4(const char* srcPath, char* outPath, size_t outSize)
{
    if (!srcPath || !outPath || outSize < 32)
        return 0;

    char rel[256];
    strncpy(rel, srcPath, sizeof(rel) - 1);
    rel[sizeof(rel) - 1] = '\0';

    for (char* p = rel; *p; p++) {
        if (*p == '\\') *p = '/';
    }

    // Replace extension (.smk / .san / .mp4) with no extension
    char* dot = strrchr(rel, '.');
    if (dot)
        *dot = '\0';

#ifdef VITA_MOTS_BUILD
    const char* baseDir = "ux0:/data/openjkmots";
#else
    const char* baseDir = "ux0:/data/openjkdf2";
#endif

    const char* slash = strrchr(rel, '/');
    const char* baseName = slash ? (slash + 1) : rel;

    const char* candidates[6];
    char candBuf[6][512];
    int nCand = 0;

    if (strncmp(rel, "ux0:", 4) == 0) {
        snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s.mp4", rel);
        candidates[nCand] = candBuf[nCand];
        nCand++;
    } else {
        snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s/%s.mp4", baseDir, rel);
        candidates[nCand] = candBuf[nCand];
        nCand++;
    }

    snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s/resource/video/%s.mp4", baseDir, baseName);
    candidates[nCand] = candBuf[nCand];
    nCand++;

    snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s/video/%s.mp4", baseDir, baseName);
    candidates[nCand] = candBuf[nCand];
    nCand++;

    snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s/gamedata/resource/video/%s.mp4", baseDir, baseName);
    candidates[nCand] = candBuf[nCand];
    nCand++;

    snprintf(candBuf[nCand], sizeof(candBuf[0]), "%s/gamedata/video/%s.mp4", baseDir, baseName);
    candidates[nCand] = candBuf[nCand];
    nCand++;

    SceIoStat st;
    for (int i = 0; i < nCand; i++) {
        if (sceIoGetstat(candidates[i], &st) >= 0) {
            strncpy(outPath, candidates[i], outSize - 1);
            outPath[outSize - 1] = '\0';
            return 1;
        }
    }
    return 0;
}

// Returns 1 if a matching .mp4 was found and played (or skipped), 0 to fall back to .smk/.san.
int vitaVideo_TryPlayMp4(const char* srcPath)
{
    char mp4Path[512];
    if (!vitaVideo_FindMp4(srcPath, mp4Path, sizeof(mp4Path)))
        return 0;

    {
        char logBuf[256];
        snprintf(logBuf, sizeof(logBuf), "vitaVideo: play %.220s\n", mp4Path);
        vita_early_log(logBuf);
    }

    if (!s_avModuleLoaded) {
        if (sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER) < 0)
            return 0;
        s_avModuleLoaded = 1;
    }

    memset(s_avTexBlocks, 0, sizeof(s_avTexBlocks));

    vitaAvEventState evState;
    memset(&evState, 0, sizeof(evState));

    SceAvPlayerInitData initData;
    memset(&initData, 0, sizeof(initData));
    initData.memoryReplacement.allocate          = av_alloc;
    initData.memoryReplacement.deallocate        = av_free;
    initData.memoryReplacement.allocateTexture   = av_alloc_tex;
    initData.memoryReplacement.deallocateTexture = av_free_tex;
    initData.eventReplacement.objectPointer      = &evState;
    initData.eventReplacement.eventCallback      = av_event_cb;
    initData.basePriority                        = 0x60;
    initData.numOutputVideoFrameBuffers          = 4;
    initData.autoStart                           = SCE_TRUE;

    SceAvPlayerHandle player = sceAvPlayerInit(&initData);
    if (player == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "vitaVideo: sceAvPlayerInit failed (0x%08X) for %.80s\n", (unsigned)player, mp4Path);
        vita_early_log(buf);
        return 0;
    }

    int addRes = sceAvPlayerAddSource(player, mp4Path);
    if (addRes < 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "vitaVideo: sceAvPlayerAddSource failed (0x%08X) for %.80s\n", (unsigned)addRes, mp4Path);
        vita_early_log(buf);
        sceAvPlayerClose(player);
        return 0;
    }

    // Debounce buttons held from the menu click that triggered this cutscene
    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t prevButtons = pad.buttons;

    // Wait up to 3 seconds for SceAvPlayer's async background thread to open the MP4
    // and transition to active state (sceAvPlayerIsActive returns SCE_FALSE right after AddSource).
    int skipped = 0;
    int waitTicks = 0;
    while (!sceAvPlayerIsActive(player) && !evState.sawError && waitTicks < 300) {
        sceKernelDelayThread(10000);
        waitTicks++;
        if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0) {
            uint32_t pressed = pad.buttons & ~prevButtons;
            prevButtons = pad.buttons;
            if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_START)) {
                skipped = 1;
                break;
            }
        }
    }

    if (!skipped && !sceAvPlayerIsActive(player)) {
        char buf[192];
        snprintf(buf, sizeof(buf), "vitaVideo: inactive (ticks=%d err=%d ev=%ld) for %.80s\n",
                 waitTicks, evState.sawError, (long)evState.lastEventId, mp4Path);
        vita_early_log(buf);
        sceAvPlayerStop(player);
        sceAvPlayerClose(player);
        for (int i = 0; i < VITA_AV_MAX_TEX_BLOCKS; i++) {
            if (s_avTexBlocks[i].ptr) {
                sceGxmUnmapMemory(s_avTexBlocks[i].ptr);
                sceKernelFreeMemBlock(s_avTexBlocks[i].uid);
                s_avTexBlocks[i].ptr = NULL;
                s_avTexBlocks[i].uid = -1;
            }
        }
        return 0;
    }

    vitaAvAudioCtx audioCtx;
    memset(&audioCtx, 0, sizeof(audioCtx));
    audioCtx.player  = player;
    audioCtx.running = !skipped;
    vitaAvAudioCtx* pAudioCtx = &audioCtx;

    SceUID audioThd = -1;
    if (!skipped) {
        audioThd = sceKernelCreateThread("jkdf2_av_audio", vita_av_audio_thread, 0x40, 0x10000, 0, 0, NULL);
        if (audioThd >= 0) {
            sceKernelStartThread(audioThd, sizeof(pAudioCtx), &pAudioCtx);
        }
    }

    SceAvPlayerFrameInfo vFrame;
    SceAvPlayerFrameInfo lastFrame;
    memset(&vFrame, 0, sizeof(vFrame));
    memset(&lastFrame, 0, sizeof(lastFrame));
    int hasFrame = 0;
    uint32_t framesDrawn = 0;

    std3D_VitaSetVideoVblankMode(1);
    while (!skipped && sceAvPlayerIsActive(player)) {
        if (sceAvPlayerGetVideoData(player, &vFrame)) {
            if (vFrame.pData && vFrame.details.video.width > 0 && vFrame.details.video.height > 0) {
                lastFrame = vFrame;
                hasFrame = 1;
                framesDrawn++;
            }
        }

        if (hasFrame) {
            // Present on every 60 Hz VBlank (standard SceAvPlayer cadence) so 15 fps frames
            // land cleanly on exact VBlank boundaries with zero judder.
            std3D_VitaDrawYuvFrame(lastFrame.pData, lastFrame.details.video.width, lastFrame.details.video.height);
        } else {
            sceKernelDelayThread(4000);
        }

        if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0) {
            uint32_t pressed = pad.buttons & ~prevButtons;
            prevButtons = pad.buttons;
            if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_START)) {
                break;
            }
        }
    }
    std3D_VitaSetVideoVblankMode(0);

    {
        char buf[192];
        snprintf(buf, sizeof(buf), "vitaVideo: done (frames=%u audio=%u rate=%u ch=%d peak=%d skipped=%d ev=%ld)\n",
                 framesDrawn, audioCtx.pkts, audioCtx.rate, audioCtx.ch, audioCtx.peak, skipped, (long)evState.lastEventId);
        vita_early_log(buf);
    }

    audioCtx.running = 0;
    sceAvPlayerStop(player);
    if (audioThd >= 0) {
        sceKernelWaitThreadEnd(audioThd, NULL, NULL);
        sceKernelDeleteThread(audioThd);
    }
    std3D_VitaFinishGpu();
    sceAvPlayerClose(player);

    // Ensure any remaining texture blocks are released
    for (int i = 0; i < VITA_AV_MAX_TEX_BLOCKS; i++) {
        if (s_avTexBlocks[i].ptr) {
            sceGxmUnmapMemory(s_avTexBlocks[i].ptr);
            sceKernelFreeMemBlock(s_avTexBlocks[i].uid);
            s_avTexBlocks[i].ptr = NULL;
            s_avTexBlocks[i].uid = -1;
        }
    }

    return 1;
}

#endif // TARGET_VITA
