// Native PS Vita sceGxm std3D renderer for OpenJKDF2 (DF2 & Mysteries of the Sith).
//
// Targets stock 333/111 MHz PS Vita clocks at native 960x544 (1x MSAA) with:
//   - Offline-compiled .gxp shaders (vita_shaders_gxp.h, zero runtime shader compiler)
//   - Hardware perspective-correct screen-space D3DVERTEX reconstruction
//   - Hardware 8-bit paletted textures (SCE_GXM_TEXTURE_FORMAT_P8_ABGR)
//   - Native 16-bit textures (R5G6B5 / A1R5G5B5 / A4R4G4B4)
//   - Triple-buffered swapchain & per-frame ring-buffered vertex/index pools
//   - Draw-call batching by (texture, pipeline state) to minimize CPU/GPU overhead

#ifdef TARGET_VITA

#include "Platform/std3D.h"

#include "Main/Main.h"
#include "Win95/Video.h"
#include "Win95/stdDisplay.h"
#include "Win95/Window.h"
#include "Raster/rdZRaster.h"
#include "Engine/rdColormap.h"
#include "Engine/rdCamera.h"
#include "World/sithWorld.h"
#include "World/jkPlayer.h"
#include "jk.h"

#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/common_dialog.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

extern int stdControl_VitaIsImeActive(void);

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>

#include "vita_shaders_gxp.h"

// -----------------------------------------------------------------------------
// Display & Ring Buffer Configuration
// -----------------------------------------------------------------------------
#define VITA_DISPLAY_WIDTH          960
#define VITA_DISPLAY_HEIGHT         544
#define VITA_DISPLAY_STRIDE         960
#define VITA_DISPLAY_COLOR_FORMAT   SCE_GXM_COLOR_FORMAT_A8B8G8R8
#define VITA_DISPLAY_PIXEL_FORMAT   SCE_DISPLAY_PIXELFORMAT_A8B8G8R8
#define VITA_DISPLAY_BUFFER_COUNT   3
#define VITA_DISPLAY_MAX_PENDING    (VITA_DISPLAY_BUFFER_COUNT - 1)

#define VITA_FRAME_VTX_POOL_BYTES   (2 * 1024 * 1024)
#define VITA_FRAME_IDX_POOL_BYTES   (512 * 1024)

#define VITA_MENU_TEX_W             960
#define VITA_MENU_TEX_H             544

// Tri flag bits (from OpenJKDF2 rdCache)
#define STD3D_TRI_DEPTHTEST         0x800
#define STD3D_TRI_BLEND             0x600
#define STD3D_TRI_DEPTHWRITE        0x1000
#define STD3D_TRI_CULLBACK          0x10000

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

// Convert 0xAARRGGBB -> 0xAABBGGRR (SCE_GXM_ATTRIBUTE_FORMAT_U8N RGBA order)
static inline uint32_t argb_to_abgr(uint32_t c)
{
    return (c & 0xFF00FF00u) | ((c & 0x00FF0000u) >> 16) | ((c & 0x000000FFu) << 16);
}

// -----------------------------------------------------------------------------
// Vertex Layouts
// -----------------------------------------------------------------------------
typedef struct vitaWorldVertex {
    float x, y, z, w;
    float u, v;
    uint32_t abgr;
} vitaWorldVertex; // 28 bytes

typedef struct vitaMenuVertex {
    float x, y;
    float u, v;
    uint32_t abgr;
} vitaMenuVertex; // 20 bytes

// -----------------------------------------------------------------------------
// GPU Memory Allocation Helpers
// -----------------------------------------------------------------------------
typedef struct vitaGpuMem {
    SceUID uid;
    void*  ptr;
    size_t size;
} vitaGpuMem;

static void* vita_gpu_alloc(SceKernelMemBlockType type, size_t size, size_t align, SceGxmMemoryAttribFlags attribs, SceUID* outUid)
{
    if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) {
        size = ALIGN_UP(size, 256 * 1024);
    } else if (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW) {
        size = ALIGN_UP(size, 1024 * 1024);
    } else {
        size = ALIGN_UP(size, 4 * 1024);
    }
    (void)align;

    SceUID uid = sceKernelAllocMemBlock("openjkdf2_gpu", type, (SceSize)size, NULL);
    if (uid < 0)
        return NULL;

    void* mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    if (attribs != 0) {
        if (sceGxmMapMemory(mem, (SceSize)size, attribs) < 0) {
            sceKernelFreeMemBlock(uid);
            return NULL;
        }
    }

    *outUid = uid;
    return mem;
}

static void vita_gpu_free(SceUID uid, void* mem, int mapped)
{
    if (uid < 0 || !mem)
        return;
    if (mapped)
        sceGxmUnmapMemory(mem);
    sceKernelFreeMemBlock(uid);
}

static void* vita_vertex_usse_alloc(size_t size, SceUID* outUid, unsigned int* outUsseOffset)
{
    size = ALIGN_UP(size, 4 * 1024);
    SceUID uid = sceKernelAllocMemBlock("openjkdf2_vusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, (SceSize)size, NULL);
    if (uid < 0)
        return NULL;

    void* mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    if (sceGxmMapVertexUsseMemory(mem, (SceSize)size, outUsseOffset) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    *outUid = uid;
    return mem;
}

static void* vita_fragment_usse_alloc(size_t size, SceUID* outUid, unsigned int* outUsseOffset)
{
    size = ALIGN_UP(size, 4 * 1024);
    SceUID uid = sceKernelAllocMemBlock("openjkdf2_fusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, (SceSize)size, NULL);
    if (uid < 0)
        return NULL;

    void* mem = NULL;
    if (sceKernelGetMemBlockBase(uid, &mem) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    if (sceGxmMapFragmentUsseMemory(mem, (SceSize)size, outUsseOffset) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    *outUid = uid;
    return mem;
}

static void* patcher_host_alloc(void* userData, uint32_t size)
{
    (void)userData;
    return malloc(size);
}

static void patcher_host_free(void* userData, void* mem)
{
    (void)userData;
    free(mem);
}

// -----------------------------------------------------------------------------
// Display Swap Callback
// -----------------------------------------------------------------------------
typedef struct vitaDisplayData {
    void* address;
} vitaDisplayData;

static volatile int s_bVideoVblankMode = 0;

void std3D_VitaSetVideoVblankMode(int enabled)
{
    s_bVideoVblankMode = enabled ? 1 : 0;
}

static void vita_display_callback(const void* callbackData)
{
    const vitaDisplayData* data = (const vitaDisplayData*)callbackData;
    SceDisplayFrameBuf framebuf;
    memset(&framebuf, 0, sizeof(framebuf));
    framebuf.size        = sizeof(framebuf);
    framebuf.base        = data->address;
    framebuf.pitch       = VITA_DISPLAY_STRIDE;
    framebuf.pixelformat = VITA_DISPLAY_PIXEL_FORMAT;
    framebuf.width       = VITA_DISPLAY_WIDTH;
    framebuf.height      = VITA_DISPLAY_HEIGHT;
    sceDisplaySetFrameBuf(&framebuf, SCE_DISPLAY_SETBUF_NEXTFRAME);

    // During SceAvPlayer cutscenes, SceAvPlayer paces frames to the audio clock:
    // use 1-VBlank (16.6 ms) sync to eliminate 15 fps frame-pacing judder.
    // During menus/gameplay, keep hardware 30 FPS cap (2 VBlanks per frame).
    if (s_bVideoVblankMode) {
        sceDisplayWaitVblankStart();
    } else {
        sceDisplayWaitVblankStartMulti(2);
    }
}

// -----------------------------------------------------------------------------
// GXM Global State
// -----------------------------------------------------------------------------
int std3D_bReinitHudElements = 0;
static int s_bHasInitted = 0;
static int s_bGxmReady = 0;
static int s_bInScene = 0;
static int s_bMenuPending = 0;

static SceGxmContext*        s_gxmCtx = NULL;
static void*                 s_ctxHostMem = NULL;
static vitaGpuMem            s_vdmRing = { -1, NULL, 0 };
static vitaGpuMem            s_vtxRing = { -1, NULL, 0 };
static vitaGpuMem            s_fragRing = { -1, NULL, 0 };
static vitaGpuMem            s_fragUsseRing = { -1, NULL, 0 };

static SceGxmRenderTarget*   s_renderTarget = NULL;
static vitaGpuMem            s_colorMem[VITA_DISPLAY_BUFFER_COUNT];
static SceGxmColorSurface    s_colorSurface[VITA_DISPLAY_BUFFER_COUNT];
static SceGxmSyncObject*     s_syncObj[VITA_DISPLAY_BUFFER_COUNT];
static uint32_t              s_backBufferIdx = 0;
static uint32_t              s_frontBufferIdx = VITA_DISPLAY_BUFFER_COUNT - 1;

static vitaGpuMem            s_depthMem = { -1, NULL, 0 };
static SceGxmDepthStencilSurface s_depthSurface;

static SceGxmShaderPatcher*  s_patcher = NULL;
static vitaGpuMem            s_patcherBuf = { -1, NULL, 0 };
static vitaGpuMem            s_patcherVtxUsse = { -1, NULL, 0 };
static vitaGpuMem            s_patcherFragUsse = { -1, NULL, 0 };

// Shader programs
static SceGxmShaderPatcherId s_worldVpId = NULL;
static SceGxmShaderPatcherId s_worldOpaqueFpId = NULL;
static SceGxmShaderPatcherId s_worldAlphaTestFpId = NULL;
static SceGxmShaderPatcherId s_worldSolidFpId = NULL;
static SceGxmShaderPatcherId s_menuVpId = NULL;
static SceGxmShaderPatcherId s_menuFpId = NULL;

static SceGxmVertexProgram*   s_worldVp = NULL;
static SceGxmFragmentProgram* s_worldOpaqueFp = NULL;
static SceGxmFragmentProgram* s_worldAlphaTestFp = NULL;
static SceGxmFragmentProgram* s_worldBlendFp = NULL;
static SceGxmFragmentProgram* s_worldSolidOpaqueFp = NULL;
static SceGxmFragmentProgram* s_worldSolidBlendFp = NULL;

static SceGxmVertexProgram*   s_menuVp = NULL;
static SceGxmFragmentProgram* s_menuFp = NULL;
static SceGxmFragmentProgram* s_menuSolidFp = NULL;
static SceGxmFragmentProgram* s_videoFp = NULL;

static const SceGxmProgramParameter* s_uScreenScaleOffset = NULL;

// Per-frame dynamic vertex & index bump pools
typedef struct vitaFramePool {
    vitaGpuMem vtxMem;
    vitaGpuMem idxMem;
    size_t     vtxOffset;
    size_t     idxOffset;
} vitaFramePool;

static vitaFramePool s_framePools[VITA_DISPLAY_BUFFER_COUNT];

static void* vita_pool_alloc_vtx(size_t bytes)
{
    vitaFramePool* pool = &s_framePools[s_backBufferIdx];
    size_t off = ALIGN_UP(pool->vtxOffset, 16);
    if (off + bytes > pool->vtxMem.size)
        return NULL;
    pool->vtxOffset = off + bytes;
    return (uint8_t*)pool->vtxMem.ptr + off;
}

static uint16_t* vita_pool_alloc_idx(size_t count)
{
    vitaFramePool* pool = &s_framePools[s_backBufferIdx];
    size_t bytes = count * sizeof(uint16_t);
    size_t off = ALIGN_UP(pool->idxOffset, 4);
    if (off + bytes > pool->idxMem.size)
        return NULL;
    pool->idxOffset = off + bytes;
    return (uint16_t*)((uint8_t*)pool->idxMem.ptr + off);
}

// -----------------------------------------------------------------------------
// Hardware Palettes (fallback palette storage)
// -----------------------------------------------------------------------------
static rdColor24   s_currentPalette[256];

// Triple-buffered Menu/HUD A8B8G8R8 linear texture + dirty tracking
static vitaGpuMem     s_menuTexMem[VITA_DISPLAY_BUFFER_COUNT];
static SceGxmTexture  s_menuTex[VITA_DISPLAY_BUFFER_COUNT];
static uint32_t       s_menuUploadedGen[VITA_DISPLAY_BUFFER_COUNT] = { 0 };
static int            s_menuUploadedMode[VITA_DISPLAY_BUFFER_COUNT] = { -1, -1, -1 };
static uint32_t       s_menuPalHash[VITA_DISPLAY_BUFFER_COUNT] = { 0 };
static int            s_menuCurW = 640;
static int            s_menuCurH = 480;

// Single contiguous 32 MiB GPU texture arena (zero per-texture kernel syscalls!)
#define VITA_TEX_ARENA_BYTES (32 * 1024 * 1024)
static vitaGpuMem     s_texArena = { -1, NULL, 0 };
static size_t         s_texArenaOffset = 0;
static int            s_bArenaNeedsReset = 0;

// Static pre-filled sequential index buffer {0, 1, 2, ..., 3071} (eliminates per-batch index writes!)
#define VITA_SEQ_IDX_COUNT 3072
static vitaGpuMem     s_seqIdxMem = { -1, NULL, 0 };

// Per-scene cached canvas->display scale factors
static float          s_sceneScaleX = 1.0f;
static float          s_sceneScaleY = 1.0f;

// Cached staging row buffer for fast 16-bit A1R5G5B5 burst writes to uncached menu/HUD texture memory
static uint16_t       s_menuRowBuf[VITA_MENU_TEX_W];
static uint8_t        s_zeroRow960[VITA_MENU_TEX_W];
static uint8_t        s_menuRowZero[VITA_DISPLAY_BUFFER_COUNT][VITA_MENU_TEX_H];

// Pre-transformed indexed vertex stream for the current render list
static vitaWorldVertex* s_curPoolVerts = NULL;
static size_t           s_curPoolVertsAmt = 0;
static uint16_t         s_idxStageBuf[VITA_SEQ_IDX_COUNT];

static void vita_log(const char* fmt, ...)
{
#ifdef VITA_DEBUG_LOG
#ifdef VITA_MOTS_BUILD
    const char* logPath = "ux0:data/openjkmots/vita_debug.log";
#else
    const char* logPath = "ux0:data/openjkdf2/vita_debug.log";
#endif
    FILE* f = fopen(logPath, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
#else
    (void)fmt;
#endif
}

// -----------------------------------------------------------------------------
// Texture Cache
// -----------------------------------------------------------------------------
typedef struct vitaTexEntry {
    rdDDrawSurface* surf;
    SceUID          uid;
    void*           data;
    size_t          bytes;
    SceGxmTexture   tex;
    uint32_t        w, h;
    int             isAlphaTex;
    int             isPaletted;
} vitaTexEntry;

static vitaTexEntry s_aTex[STD3D_MAX_TEXTURES];
static size_t       s_numTex = 0;

// -----------------------------------------------------------------------------
// Render List Pointers (Zero-copy from rdCache)
// -----------------------------------------------------------------------------
static D3DVERTEX* s_tmpVertices = NULL;
static size_t     s_tmpVerticesAmt = 0;
static rdTri*     s_tmpTris = NULL;
static size_t     s_tmpTrisAmt = 0;

// Pipeline state enum for batching
enum {
    VITA_PIPE_NONE = 0,
    VITA_PIPE_WORLD_OPAQUE,
    VITA_PIPE_WORLD_ALPHATEST,
    VITA_PIPE_WORLD_BLEND,
    VITA_PIPE_SOLID_OPAQUE,
    VITA_PIPE_SOLID_BLEND,
};

static int s_curPipe = VITA_PIPE_NONE;
static rdDDrawSurface* s_curTex = (rdDDrawSurface*)(intptr_t)-1;
static int s_curDepthTest = -1;
static int s_curDepthWrite = -1;
static int s_curCull = -1;

static void vita_reset_state_cache(void)
{
    s_curPipe = VITA_PIPE_NONE;
    s_curTex = (rdDDrawSurface*)(intptr_t)-1;
    s_curDepthTest = -1;
    s_curDepthWrite = -1;
    s_curCull = -1;
}

// -----------------------------------------------------------------------------
// Palette Updates
// -----------------------------------------------------------------------------
static void vita_update_world_palettes(void)
{
}

// -----------------------------------------------------------------------------
// GXM One-Time Initialization
// -----------------------------------------------------------------------------
static int vita_gxm_init(void)
{
    if (s_bGxmReady)
        return 1;

    vita_log("vita_gxm_init: begin\n");
    SceGxmInitializeParams initParams;
    memset(&initParams, 0, sizeof(initParams));
    initParams.flags                        = 0;
    initParams.displayQueueMaxPendingCount  = VITA_DISPLAY_MAX_PENDING;
    initParams.displayQueueCallback         = vita_display_callback;
    initParams.displayQueueCallbackDataSize = sizeof(vitaDisplayData);
    initParams.parameterBufferSize          = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    int err = sceGxmInitialize(&initParams);
    if (err < 0) {
        vita_log("sceGxmInitialize failed: 0x%08x\n", err);
        return 0;
    }

    // Allocate GXM context ring buffers
    s_ctxHostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    s_vdmRing.size = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    s_vdmRing.ptr = vita_gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, s_vdmRing.size, 4, SCE_GXM_MEMORY_ATTRIB_READ, &s_vdmRing.uid);

    s_vtxRing.size = 2 * 1024 * 1024;
    s_vtxRing.ptr = vita_gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, s_vtxRing.size, 4, SCE_GXM_MEMORY_ATTRIB_READ, &s_vtxRing.uid);

    s_fragRing.size = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    s_fragRing.ptr = vita_gpu_alloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, s_fragRing.size, 4, SCE_GXM_MEMORY_ATTRIB_READ, &s_fragRing.uid);

    unsigned int fragUsseOffset = 0;
    s_fragUsseRing.size = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    s_fragUsseRing.ptr = vita_fragment_usse_alloc(s_fragUsseRing.size, &s_fragUsseRing.uid, &fragUsseOffset);

    SceGxmContextParams ctxParams;
    memset(&ctxParams, 0, sizeof(ctxParams));
    ctxParams.hostMem                       = s_ctxHostMem;
    ctxParams.hostMemSize                   = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    ctxParams.vdmRingBufferMem              = s_vdmRing.ptr;
    ctxParams.vdmRingBufferMemSize          = s_vdmRing.size;
    ctxParams.vertexRingBufferMem           = s_vtxRing.ptr;
    ctxParams.vertexRingBufferMemSize       = s_vtxRing.size;
    ctxParams.fragmentRingBufferMem         = s_fragRing.ptr;
    ctxParams.fragmentRingBufferMemSize     = s_fragRing.size;
    ctxParams.fragmentUsseRingBufferMem     = s_fragUsseRing.ptr;
    ctxParams.fragmentUsseRingBufferMemSize = s_fragUsseRing.size;
    ctxParams.fragmentUsseRingBufferOffset  = fragUsseOffset;
    err = sceGxmCreateContext(&ctxParams, &s_gxmCtx);
    if (err < 0) {
        vita_log("sceGxmCreateContext failed: 0x%08x\n", err);
        return 0;
    }

    // Render target: 960x544, 1x MSAA (zero resolve overhead at 111 MHz GPU)
    SceGxmRenderTargetParams rtParams;
    memset(&rtParams, 0, sizeof(rtParams));
    rtParams.flags                = 0;
    rtParams.width                = VITA_DISPLAY_WIDTH;
    rtParams.height               = VITA_DISPLAY_HEIGHT;
    rtParams.scenesPerFrame       = 1;
    rtParams.multisampleMode      = SCE_GXM_MULTISAMPLE_NONE;
    rtParams.multisampleLocations = 0;
    rtParams.driverMemBlock       = -1;
    err = sceGxmCreateRenderTarget(&rtParams, &s_renderTarget);
    if (err < 0) {
        vita_log("sceGxmCreateRenderTarget failed: 0x%08x\n", err);
        return 0;
    }

    // Triple-buffered CDRAM color surfaces
    size_t fbBytes = 4 * VITA_DISPLAY_STRIDE * VITA_DISPLAY_HEIGHT;
    for (int i = 0; i < VITA_DISPLAY_BUFFER_COUNT; i++) {
        s_colorMem[i].size = fbBytes;
        s_colorMem[i].ptr = vita_gpu_alloc(
            SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, fbBytes, 4096,
            SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
            &s_colorMem[i].uid);
        memset(s_colorMem[i].ptr, 0, fbBytes);

        sceGxmColorSurfaceInit(
            &s_colorSurface[i],
            VITA_DISPLAY_COLOR_FORMAT,
            SCE_GXM_COLOR_SURFACE_LINEAR,
            SCE_GXM_COLOR_SURFACE_SCALE_NONE,
            SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
            VITA_DISPLAY_WIDTH,
            VITA_DISPLAY_HEIGHT,
            VITA_DISPLAY_STRIDE,
            s_colorMem[i].ptr);

        sceGxmSyncObjectCreate(&s_syncObj[i]);
    }

    // Tiled depth-stencil surface in CDRAM
    uint32_t alignedW = ALIGN_UP(VITA_DISPLAY_WIDTH, SCE_GXM_TILE_SIZEX);
    uint32_t alignedH = ALIGN_UP(VITA_DISPLAY_HEIGHT, SCE_GXM_TILE_SIZEY);
    uint32_t sampleCount = alignedW * alignedH;
    s_depthMem.size = 4 * sampleCount;
    s_depthMem.ptr = vita_gpu_alloc(
        SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, s_depthMem.size, 4096,
        SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
        &s_depthMem.uid);

    sceGxmDepthStencilSurfaceInit(
        &s_depthSurface,
        SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
        SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
        alignedW,
        s_depthMem.ptr,
        NULL);

    // Shader patcher
    const size_t patcherBufSize = 64 * 1024;
    const size_t patcherVtxSize = 64 * 1024;
    const size_t patcherFragSize = 64 * 1024;
    unsigned int patcherVtxUsseOff = 0, patcherFragUsseOff = 0;

    s_patcherBuf.size = patcherBufSize;
    s_patcherBuf.ptr = vita_gpu_alloc(
        SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, patcherBufSize, 4,
        SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
        &s_patcherBuf.uid);
    s_patcherVtxUsse.size = patcherVtxSize;
    s_patcherVtxUsse.ptr = vita_vertex_usse_alloc(patcherVtxSize, &s_patcherVtxUsse.uid, &patcherVtxUsseOff);
    s_patcherFragUsse.size = patcherFragSize;
    s_patcherFragUsse.ptr = vita_fragment_usse_alloc(patcherFragSize, &s_patcherFragUsse.uid, &patcherFragUsseOff);

    SceGxmShaderPatcherParams patcherParams;
    memset(&patcherParams, 0, sizeof(patcherParams));
    patcherParams.userData                 = NULL;
    patcherParams.hostAllocCallback        = patcher_host_alloc;
    patcherParams.hostFreeCallback         = patcher_host_free;
    patcherParams.bufferAllocCallback      = NULL;
    patcherParams.bufferFreeCallback       = NULL;
    patcherParams.bufferMem                = s_patcherBuf.ptr;
    patcherParams.bufferMemSize            = s_patcherBuf.size;
    patcherParams.vertexUsseAllocCallback  = NULL;
    patcherParams.vertexUsseFreeCallback   = NULL;
    patcherParams.vertexUsseMem            = s_patcherVtxUsse.ptr;
    patcherParams.vertexUsseMemSize        = s_patcherVtxUsse.size;
    patcherParams.vertexUsseOffset         = patcherVtxUsseOff;
    patcherParams.fragmentUsseAllocCallback = NULL;
    patcherParams.fragmentUsseFreeCallback = NULL;
    patcherParams.fragmentUsseMem          = s_patcherFragUsse.ptr;
    patcherParams.fragmentUsseMemSize      = s_patcherFragUsse.size;
    patcherParams.fragmentUsseOffset       = patcherFragUsseOff;
    err = sceGxmShaderPatcherCreate(&patcherParams, &s_patcher);
    if (err < 0) {
        vita_log("sceGxmShaderPatcherCreate failed: 0x%08x\n", err);
        return 0;
    }

    // Register embedded pre-compiled .gxp shader programs
    const SceGxmProgram* pWorldV         = (const SceGxmProgram*)vita_shader_world_v_gxp;
    const SceGxmProgram* pWorldOpaqueF   = (const SceGxmProgram*)vita_shader_world_opaque_f_gxp;
    const SceGxmProgram* pWorldAlphaTestF = (const SceGxmProgram*)vita_shader_world_alphatest_f_gxp;
    const SceGxmProgram* pWorldSolidF    = (const SceGxmProgram*)vita_shader_world_solid_f_gxp;
    const SceGxmProgram* pMenuV          = (const SceGxmProgram*)vita_shader_menu_v_gxp;
    const SceGxmProgram* pMenuF          = (const SceGxmProgram*)vita_shader_menu_f_gxp;

    sceGxmShaderPatcherRegisterProgram(s_patcher, pWorldV, &s_worldVpId);
    sceGxmShaderPatcherRegisterProgram(s_patcher, pWorldOpaqueF, &s_worldOpaqueFpId);
    sceGxmShaderPatcherRegisterProgram(s_patcher, pWorldAlphaTestF, &s_worldAlphaTestFpId);
    sceGxmShaderPatcherRegisterProgram(s_patcher, pWorldSolidF, &s_worldSolidFpId);
    sceGxmShaderPatcherRegisterProgram(s_patcher, pMenuV, &s_menuVpId);
    sceGxmShaderPatcherRegisterProgram(s_patcher, pMenuF, &s_menuFpId);

    // Patch World vertex program
    const SceGxmProgramParameter* wPos = sceGxmProgramFindParameterByName(pWorldV, "aPosition");
    const SceGxmProgramParameter* wUv  = sceGxmProgramFindParameterByName(pWorldV, "aTexCoord");
    const SceGxmProgramParameter* wCol = sceGxmProgramFindParameterByName(pWorldV, "aColor");
    s_uScreenScaleOffset = sceGxmProgramFindParameterByName(pWorldV, "uScreenScaleOffset");

    SceGxmVertexAttribute worldAttrs[3];
    worldAttrs[0].streamIndex    = 0;
    worldAttrs[0].offset         = offsetof(vitaWorldVertex, x);
    worldAttrs[0].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    worldAttrs[0].componentCount = 4;
    worldAttrs[0].regIndex       = sceGxmProgramParameterGetResourceIndex(wPos);

    worldAttrs[1].streamIndex    = 0;
    worldAttrs[1].offset         = offsetof(vitaWorldVertex, u);
    worldAttrs[1].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    worldAttrs[1].componentCount = 2;
    worldAttrs[1].regIndex       = sceGxmProgramParameterGetResourceIndex(wUv);

    worldAttrs[2].streamIndex    = 0;
    worldAttrs[2].offset         = offsetof(vitaWorldVertex, abgr);
    worldAttrs[2].format         = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
    worldAttrs[2].componentCount = 4;
    worldAttrs[2].regIndex       = sceGxmProgramParameterGetResourceIndex(wCol);

    SceGxmVertexStream worldStream;
    worldStream.stride      = sizeof(vitaWorldVertex);
    worldStream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    sceGxmShaderPatcherCreateVertexProgram(s_patcher, s_worldVpId, worldAttrs, 3, &worldStream, 1, &s_worldVp);

    // Blend info for alpha-blended translucent geometry
    SceGxmBlendInfo alphaBlend;
    alphaBlend.colorMask = SCE_GXM_COLOR_MASK_ALL;
    alphaBlend.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    alphaBlend.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    alphaBlend.colorSrc  = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    alphaBlend.colorDst  = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    alphaBlend.alphaSrc  = SCE_GXM_BLEND_FACTOR_ONE;
    alphaBlend.alphaDst  = SCE_GXM_BLEND_FACTOR_ZERO;

    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldOpaqueFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pWorldV, &s_worldOpaqueFp);

    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldAlphaTestFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pWorldV, &s_worldAlphaTestFp);

    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldOpaqueFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, &alphaBlend, pWorldV, &s_worldBlendFp);

    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldSolidFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pWorldV, &s_worldSolidOpaqueFp);

    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldSolidFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, &alphaBlend, pWorldV, &s_worldSolidBlendFp);

    // Patch Menu 2D vertex & fragment programs
    const SceGxmProgramParameter* mPos = sceGxmProgramFindParameterByName(pMenuV, "aPosition");
    const SceGxmProgramParameter* mUv  = sceGxmProgramFindParameterByName(pMenuV, "aTexCoord");
    const SceGxmProgramParameter* mCol = sceGxmProgramFindParameterByName(pMenuV, "aColor");

    SceGxmVertexAttribute menuAttrs[3];
    menuAttrs[0].streamIndex    = 0;
    menuAttrs[0].offset         = offsetof(vitaMenuVertex, x);
    menuAttrs[0].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    menuAttrs[0].componentCount = 2;
    menuAttrs[0].regIndex       = sceGxmProgramParameterGetResourceIndex(mPos);

    menuAttrs[1].streamIndex    = 0;
    menuAttrs[1].offset         = offsetof(vitaMenuVertex, u);
    menuAttrs[1].format         = SCE_GXM_ATTRIBUTE_FORMAT_F32;
    menuAttrs[1].componentCount = 2;
    menuAttrs[1].regIndex       = sceGxmProgramParameterGetResourceIndex(mUv);

    menuAttrs[2].streamIndex    = 0;
    menuAttrs[2].offset         = offsetof(vitaMenuVertex, abgr);
    menuAttrs[2].format         = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
    menuAttrs[2].componentCount = 4;
    menuAttrs[2].regIndex       = sceGxmProgramParameterGetResourceIndex(mCol);

    SceGxmVertexStream menuStream;
    menuStream.stride      = sizeof(vitaMenuVertex);
    menuStream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

    sceGxmShaderPatcherCreateVertexProgram(s_patcher, s_menuVpId, menuAttrs, 3, &menuStream, 1, &s_menuVp);
    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_menuFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pMenuV, &s_menuFp);
    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldSolidFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pMenuV, &s_menuSolidFp);
    sceGxmShaderPatcherCreateFragmentProgram(
        s_patcher, s_worldOpaqueFpId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
        SCE_GXM_MULTISAMPLE_NONE, NULL, pMenuV, &s_videoFp);

    // Per-frame dynamic vertex & index pools (USER_RW_UNCACHE so GPU sees CPU writes immediately)
    for (int i = 0; i < VITA_DISPLAY_BUFFER_COUNT; i++) {
        s_framePools[i].vtxMem.size = VITA_FRAME_VTX_POOL_BYTES;
        s_framePools[i].vtxMem.ptr = vita_gpu_alloc(
            SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, VITA_FRAME_VTX_POOL_BYTES, 16,
            SCE_GXM_MEMORY_ATTRIB_READ, &s_framePools[i].vtxMem.uid);

        s_framePools[i].idxMem.size = VITA_FRAME_IDX_POOL_BYTES;
        s_framePools[i].idxMem.ptr = vita_gpu_alloc(
            SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, VITA_FRAME_IDX_POOL_BYTES, 16,
            SCE_GXM_MEMORY_ATTRIB_READ, &s_framePools[i].idxMem.uid);

        s_framePools[i].vtxOffset = 0;
        s_framePools[i].idxOffset = 0;
    }

    // Triple-buffered Menu/HUD 16-bit A1R5G5B5 linear texture (half the CPU upload & GPU fetch bandwidth of 32-bit!)
    memset(s_zeroRow960, 0, sizeof(s_zeroRow960));
    for (int i = 0; i < VITA_DISPLAY_BUFFER_COUNT; i++) {
        s_menuTexMem[i].size = (size_t)VITA_MENU_TEX_W * (size_t)VITA_MENU_TEX_H * 2;
        s_menuTexMem[i].ptr = vita_gpu_alloc(
            SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, s_menuTexMem[i].size, 16,
            SCE_GXM_MEMORY_ATTRIB_READ, &s_menuTexMem[i].uid);
        memset(s_menuTexMem[i].ptr, 0, s_menuTexMem[i].size);
        memset(s_menuRowZero[i], 1, sizeof(s_menuRowZero[i]));

        int texErr = sceGxmTextureInitLinear(
            &s_menuTex[i],
            s_menuTexMem[i].ptr,
            SCE_GXM_TEXTURE_FORMAT_A1R5G5B5,
            VITA_MENU_TEX_W,
            VITA_MENU_TEX_H,
            0);
        if (i == 0 && texErr < 0) {
            vita_log("sceGxmTextureInitLinear(menu) failed: 0x%08x\n", texErr);
        }
        sceGxmTextureSetMinFilter(&s_menuTex[i], SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&s_menuTex[i], SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&s_menuTex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&s_menuTex[i], SCE_GXM_TEXTURE_ADDR_CLAMP);
    }

    // Single 32 MiB GPU texture arena (eliminates ~1000 sceKernelAllocMemBlock syscalls per level)
    s_texArena.size = VITA_TEX_ARENA_BYTES;
    s_texArena.ptr = vita_gpu_alloc(
        SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, VITA_TEX_ARENA_BYTES, 4096,
        SCE_GXM_MEMORY_ATTRIB_READ, &s_texArena.uid);
    s_texArenaOffset = 0;
    s_bArenaNeedsReset = 0;

    // Static sequential index buffer {0, 1, 2, ..., VITA_SEQ_IDX_COUNT-1}
    s_seqIdxMem.size = VITA_SEQ_IDX_COUNT * sizeof(uint16_t);
    s_seqIdxMem.ptr = vita_gpu_alloc(
        SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, s_seqIdxMem.size, 64,
        SCE_GXM_MEMORY_ATTRIB_READ, &s_seqIdxMem.uid);
    if (s_seqIdxMem.ptr) {
        uint16_t* seq = (uint16_t*)s_seqIdxMem.ptr;
        for (uint32_t i = 0; i < VITA_SEQ_IDX_COUNT; i++) {
            seq[i] = (uint16_t)i;
        }
    }

    // Display initial black frame
    vitaDisplayData disp;
    disp.address = s_colorMem[s_frontBufferIdx].ptr;
    vita_display_callback(&disp);

    vita_log("vita_gxm_init OK (960x544, 3 buffers)\n");
    s_bGxmReady = 1;
    return 1;
}

// -----------------------------------------------------------------------------
// Fast Fullscreen Clear (Color + Depth)
// -----------------------------------------------------------------------------
static void vita_clear_screen(int clearColor, int clearDepth)
{
    vitaMenuVertex* v = (vitaMenuVertex*)vita_pool_alloc_vtx(4 * sizeof(vitaMenuVertex));
    uint16_t* idx = vita_pool_alloc_idx(6);
    if (!v || !idx)
        return;

    v[0].x = -1.0f; v[0].y = -1.0f; v[0].u = 0.0f; v[0].v = 0.0f; v[0].abgr = 0xFF000000u;
    v[1].x =  1.0f; v[1].y = -1.0f; v[1].u = 0.0f; v[1].v = 0.0f; v[1].abgr = 0xFF000000u;
    v[2].x =  1.0f; v[2].y =  1.0f; v[2].u = 0.0f; v[2].v = 0.0f; v[2].abgr = 0xFF000000u;
    v[3].x = -1.0f; v[3].y =  1.0f; v[3].u = 0.0f; v[3].v = 0.0f; v[3].abgr = 0xFF000000u;
    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    idx[3] = 0; idx[4] = 2; idx[5] = 3;

    sceGxmSetVertexProgram(s_gxmCtx, s_menuVp);
    sceGxmSetFragmentProgram(s_gxmCtx, s_menuSolidFp);
    sceGxmSetCullMode(s_gxmCtx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(s_gxmCtx, clearDepth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(s_gxmCtx, clearDepth ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetFrontFragmentProgramEnable(s_gxmCtx, clearColor ? SCE_GXM_FRAGMENT_PROGRAM_ENABLED : SCE_GXM_FRAGMENT_PROGRAM_DISABLED);
    sceGxmSetBackFragmentProgramEnable(s_gxmCtx, clearColor ? SCE_GXM_FRAGMENT_PROGRAM_ENABLED : SCE_GXM_FRAGMENT_PROGRAM_DISABLED);

    // Map menu_v z=0.0 -> depth 1.0 (far plane) via viewport zScale/zOffset
    sceGxmSetViewport(s_gxmCtx,
        VITA_DISPLAY_WIDTH * 0.5f,  VITA_DISPLAY_WIDTH * 0.5f,
        VITA_DISPLAY_HEIGHT * 0.5f, -VITA_DISPLAY_HEIGHT * 0.5f,
        1.0f, 0.0f);

    sceGxmSetVertexStream(s_gxmCtx, 0, v);
    sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, 6);

    // Restore normal depth viewport [0, 1] and fragment program enable
    sceGxmSetFrontFragmentProgramEnable(s_gxmCtx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetBackFragmentProgramEnable(s_gxmCtx, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    sceGxmSetViewport(s_gxmCtx,
        VITA_DISPLAY_WIDTH * 0.5f,  VITA_DISPLAY_WIDTH * 0.5f,
        VITA_DISPLAY_HEIGHT * 0.5f, -VITA_DISPLAY_HEIGHT * 0.5f,
        0.5f, 0.5f);

    vita_reset_state_cache();
}

// -----------------------------------------------------------------------------
// Menu / HUD Overlay + Win95 Cursor
// -----------------------------------------------------------------------------
static void vita_submit_menu_overlay(void)
{
    vitaMenuVertex* v = (vitaMenuVertex*)vita_pool_alloc_vtx(4 * sizeof(vitaMenuVertex));
    uint16_t* idx = vita_pool_alloc_idx(6);
    if (!v || !idx)
        return;

    float x0 = -1.0f, x1 = 1.0f;
    float y0 =  1.0f, y1 = -1.0f;
    float u1, v1;

    if (!jkGame_isDDraw) {
        // 2D menus & cutscenes render into the 640x480 region of Video_menuBuffer.
        // Scale full-height 4:3 centered on the 960x544 display (725.33 x 544 px).
        float menuW = (s_menuCurW >= 640) ? 640.0f : (float)s_menuCurW;
        float menuH = (s_menuCurH >= 480) ? 480.0f : (float)s_menuCurH;
        u1 = menuW / (float)VITA_MENU_TEX_W;
        v1 = menuH / (float)VITA_MENU_TEX_H;
        float halfNdcW = ((float)VITA_DISPLAY_HEIGHT * (4.0f / 3.0f)) / (float)VITA_DISPLAY_WIDTH;
        x0 = -halfNdcW;
        x1 =  halfNdcW;
        sceGxmTextureSetMinFilter(&s_menuTex[s_backBufferIdx], SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&s_menuTex[s_backBufferIdx], SCE_GXM_TEXTURE_FILTER_LINEAR);
    } else {
        // 3D gameplay HUD fills the full 960x544 widescreen canvas 1:1.
        u1 = (float)s_menuCurW / (float)VITA_MENU_TEX_W;
        v1 = (float)s_menuCurH / (float)VITA_MENU_TEX_H;
        sceGxmTextureSetMinFilter(&s_menuTex[s_backBufferIdx], SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&s_menuTex[s_backBufferIdx], SCE_GXM_TEXTURE_FILTER_POINT);
    }

    v[0].x = x0; v[0].y = y0; v[0].u = 0.0f; v[0].v = 0.0f; v[0].abgr = 0xFFFFFFFFu;
    v[1].x = x1; v[1].y = y0; v[1].u = u1;   v[1].v = 0.0f; v[1].abgr = 0xFFFFFFFFu;
    v[2].x = x1; v[2].y = y1; v[2].u = u1;   v[2].v = v1;   v[2].abgr = 0xFFFFFFFFu;
    v[3].x = x0; v[3].y = y1; v[3].u = 0.0f; v[3].v = v1;   v[3].abgr = 0xFFFFFFFFu;
    idx[0] = 0; idx[1] = 1; idx[2] = 2;
    idx[3] = 0; idx[4] = 2; idx[5] = 3;

    sceGxmSetVertexProgram(s_gxmCtx, s_menuVp);
    sceGxmSetFragmentProgram(s_gxmCtx, s_menuFp);
    sceGxmSetFragmentTexture(s_gxmCtx, 0, &s_menuTex[s_backBufferIdx]);
    sceGxmSetCullMode(s_gxmCtx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);

    sceGxmSetVertexStream(s_gxmCtx, 0, v);
    sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, 6);
}

static void vita_submit_cursor(void)
{
    extern int Window_mouseX, Window_mouseY;

    static const char* const rows[] = {
        "B",
        "BB",
        "BWB",
        "BWWB",
        "BWWWB",
        "BWWWWB",
        "BWWWWWB",
        "BWWWWWWB",
        "BWWWWWWWB",
        "BWWWWWWWWB",
        "BWWWWWBBBB",
        "BWWBWWB",
        "BWB BWWB",
        "BB  BWWB",
        "B    BWWB",
        "     BWWB",
        "     BB",
    };
    const int nRows = (int)(sizeof(rows) / sizeof(rows[0]));

    // Count runs
    int quadCount = 0;
    for (int r = 0; r < nRows; r++) {
        const char* row = rows[r];
        for (int c = 0; row[c]; ) {
            if (row[c] == ' ') { c++; continue; }
            char ch = row[c];
            while (row[c] == ch) c++;
            quadCount++;
        }
    }
    if (quadCount == 0)
        return;

    vitaMenuVertex* v = (vitaMenuVertex*)vita_pool_alloc_vtx((size_t)quadCount * 4 * sizeof(vitaMenuVertex));
    uint16_t* idx = vita_pool_alloc_idx((size_t)quadCount * 6);
    if (!v || !idx)
        return;

    // Map 640x480 menu mouse coordinates into the centered 4:3 display viewport
    const float dispMenuW = (float)VITA_DISPLAY_HEIGHT * (4.0f / 3.0f);
    const float dispMenuX = ((float)VITA_DISPLAY_WIDTH - dispMenuW) * 0.5f;
    const float scaleX = dispMenuW / 640.0f;
    const float scaleY = (float)VITA_DISPLAY_HEIGHT / 480.0f;

    float sx = 2.0f / (float)VITA_DISPLAY_WIDTH;
    float sy = -2.0f / (float)VITA_DISPLAY_HEIGHT;
    float ox = dispMenuX + (float)Window_mouseX * scaleX;
    float oy = (float)Window_mouseY * scaleY;

    int q = 0;
    for (int r = 0; r < nRows; r++) {
        const char* row = rows[r];
        for (int c = 0; row[c]; ) {
            char ch = row[c];
            if (ch == ' ') { c++; continue; }
            int run = 1;
            while (row[c + run] == ch) run++;

            uint32_t col = (ch == 'B') ? 0xFF000000u : 0xFFFFFFFFu;
            float x0 = (ox + (float)c) * sx - 1.0f;
            float y0 = (oy + (float)r) * sy + 1.0f;
            float x1 = (ox + (float)(c + run)) * sx - 1.0f;
            float y1 = (oy + (float)(r + 1)) * sy + 1.0f;

            vitaMenuVertex* qv = &v[q * 4];
            qv[0].x = x0; qv[0].y = y0; qv[0].u = 0; qv[0].v = 0; qv[0].abgr = col;
            qv[1].x = x1; qv[1].y = y0; qv[1].u = 0; qv[1].v = 0; qv[1].abgr = col;
            qv[2].x = x1; qv[2].y = y1; qv[2].u = 0; qv[2].v = 0; qv[2].abgr = col;
            qv[3].x = x0; qv[3].y = y1; qv[3].u = 0; qv[3].v = 0; qv[3].abgr = col;

            uint16_t base = (uint16_t)(q * 4);
            idx[q * 6 + 0] = base + 0;
            idx[q * 6 + 1] = base + 1;
            idx[q * 6 + 2] = base + 2;
            idx[q * 6 + 3] = base + 0;
            idx[q * 6 + 4] = base + 2;
            idx[q * 6 + 5] = base + 3;

            q++;
            c += run;
        }
    }

    sceGxmSetVertexProgram(s_gxmCtx, s_menuVp);
    sceGxmSetFragmentProgram(s_gxmCtx, s_menuSolidFp);
    sceGxmSetCullMode(s_gxmCtx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetBackDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetBackDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetVertexStream(s_gxmCtx, 0, v);
    sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, (uint32_t)(q * 6));
}

// -----------------------------------------------------------------------------
// Public std3D Lifecycle
// -----------------------------------------------------------------------------
int std3D_Startup()
{
    if (Main_bHeadless) {
        s_bHasInitted = 1;
        return 1;
    }

    if (!vita_gxm_init())
        return 0;

    s_bHasInitted = 1;
    return 1;
}

void std3D_Shutdown()
{
    // Soft shutdown only: keep GXM context alive across menu/gameplay transitions
    s_bHasInitted = 0;
}

int std3D_IsReady()         { return s_bHasInitted; }
void std3D_FreeResources()  {}
void std3D_UpdateSettings() {}

int std3D_StartScene()
{
    if (Main_bHeadless)
        return 0;

    ++std3D_frameCount;

    if (!s_bHasInitted)
        std3D_Startup();
    if (!s_bGxmReady)
        return 0;

    if (s_bInScene)
        std3D_EndScene();

    // Safely reclaim texture arena between scenes if it reached high watermark
    if (s_bArenaNeedsReset || s_texArenaOffset > (VITA_TEX_ARENA_BYTES - 2 * 1024 * 1024)) {
        std3D_UnloadAllTextures();
        s_bArenaNeedsReset = 0;
    }

    vita_update_world_palettes();

    // Cache canvas->display scale once per 3D scene (only when jkGame_isDDraw is active;
    // in menus, rdCamera_pCurCamera->pCanvas may be uninitialized/freed!)
    if (jkGame_isDDraw) {
        int surfW = VITA_DISPLAY_WIDTH, surfH = VITA_DISPLAY_HEIGHT;
        int presentW = VITA_DISPLAY_WIDTH, presentH = VITA_DISPLAY_HEIGHT;
        Video_GetActiveCanvasSurfaceSize(&surfW, &surfH);
        stdDisplay_GetPresentSize(&presentW, &presentH);
        s_sceneScaleX = (surfW > 0) ? ((float)presentW / (float)surfW) : 1.0f;
        s_sceneScaleY = (surfH > 0) ? ((float)presentH / (float)surfH) : 1.0f;
    } else {
        s_sceneScaleX = 1.0f;
        s_sceneScaleY = 1.0f;
    }

    // Reset per-frame dynamic pools for this backbuffer slot
    s_framePools[s_backBufferIdx].vtxOffset = 0;
    s_framePools[s_backBufferIdx].idxOffset = 0;

    sceGxmBeginScene(
        s_gxmCtx,
        0,
        s_renderTarget,
        NULL,
        NULL,
        s_syncObj[s_backBufferIdx],
        &s_colorSurface[s_backBufferIdx],
        &s_depthSurface);

    s_bInScene = 1;
    s_bMenuPending = 0;

    // Clear color + depth for the new frame
    vita_clear_screen(1, 1);

    // Set world vertex shader uniform once per scene
    sceGxmSetVertexProgram(s_gxmCtx, s_worldVp);
    if (s_uScreenScaleOffset) {
        void* uniformBuf = NULL;
        sceGxmReserveVertexDefaultUniformBuffer(s_gxmCtx, &uniformBuf);
        const float scaleOff[4] = {
            2.0f / (float)VITA_DISPLAY_WIDTH,
            -2.0f / (float)VITA_DISPLAY_HEIGHT,
            -1.0f,
            1.0f
        };
        sceGxmSetUniformDataF(uniformBuf, s_uScreenScaleOffset, 0, 4, scaleOff);
    }
    vita_reset_state_cache();
    return 0;
}

int std3D_EndScene()
{
    if (Main_bHeadless || !s_bInScene)
        return 0;

    if (s_bMenuPending) {
        vita_submit_menu_overlay();
        s_bMenuPending = 0;
    }

    sceGxmEndScene(s_gxmCtx, NULL, NULL);

    // Render native PS Vita IME on-screen keyboard overlay when active
    if (stdControl_VitaIsImeActive()) {
        SceCommonDialogUpdateParam updateParam;
        memset(&updateParam, 0, sizeof(updateParam));
        updateParam.renderTarget.colorFormat    = VITA_DISPLAY_COLOR_FORMAT;
        updateParam.renderTarget.surfaceType    = SCE_GXM_COLOR_SURFACE_LINEAR;
        updateParam.renderTarget.width          = VITA_DISPLAY_WIDTH;
        updateParam.renderTarget.height         = VITA_DISPLAY_HEIGHT;
        updateParam.renderTarget.strideInPixels = VITA_DISPLAY_STRIDE;
        updateParam.renderTarget.colorSurfaceData = s_colorMem[s_backBufferIdx].ptr;
        updateParam.renderTarget.depthSurfaceData = s_depthMem.ptr;
        updateParam.displaySyncObject           = s_syncObj[s_backBufferIdx];
        sceCommonDialogUpdate(&updateParam);
    }

    sceGxmPadHeartbeat(&s_colorSurface[s_backBufferIdx], s_syncObj[s_backBufferIdx]);

    vitaDisplayData dispData;
    dispData.address = s_colorMem[s_backBufferIdx].ptr;
    sceGxmDisplayQueueAddEntry(
        s_syncObj[s_frontBufferIdx],
        s_syncObj[s_backBufferIdx],
        &dispData);

    s_frontBufferIdx = s_backBufferIdx;
    s_backBufferIdx = (s_backBufferIdx + 1) % VITA_DISPLAY_BUFFER_COUNT;
    s_bInScene = 0;
    return 0;
}

// Flush GPU pipeline before unmapping external textures (e.g. SceAvPlayer YUV frames)
void std3D_VitaFinishGpu(void)
{
    if (s_bGxmReady && s_gxmCtx) {
        if (s_bInScene)
            std3D_EndScene();
        sceGxmFinish(s_gxmCtx);
    }
}

// Render a single hardware-decoded SceAvPlayer YVU420 frame directly via SGX543 YUV sampler
void std3D_VitaDrawYuvFrame(const void* yuvData, uint32_t width, uint32_t height)
{
    if (!s_bGxmReady || !yuvData || !width || !height)
        return;

    if (s_bInScene)
        std3D_EndScene();

    s_framePools[s_backBufferIdx].vtxOffset = 0;
    s_framePools[s_backBufferIdx].idxOffset = 0;

    sceGxmBeginScene(
        s_gxmCtx, 0, s_renderTarget, NULL, NULL,
        s_syncObj[s_backBufferIdx], &s_colorSurface[s_backBufferIdx], &s_depthSurface);
    s_bInScene = 1;

    vita_clear_screen(1, 0);

    SceGxmTexture yuvTex;
    sceGxmTextureInitLinear(&yuvTex, yuvData, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1, width, height, 0);
    sceGxmTextureSetMinFilter(&yuvTex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&yuvTex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&yuvTex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&yuvTex, SCE_GXM_TEXTURE_ADDR_CLAMP);

    // Fit video aspect ratio cleanly inside 960x544
    float vidAspect = (float)width / (float)height;
    float scrAspect = (float)VITA_DISPLAY_WIDTH / (float)VITA_DISPLAY_HEIGHT;
    float halfW = 1.0f, halfH = 1.0f;
    if (vidAspect > scrAspect) {
        halfH = scrAspect / vidAspect;
    } else {
        halfW = vidAspect / scrAspect;
    }

    vitaMenuVertex* v = (vitaMenuVertex*)vita_pool_alloc_vtx(4 * sizeof(vitaMenuVertex));
    uint16_t* idx = vita_pool_alloc_idx(6);
    if (v && idx) {
        v[0].x = -halfW; v[0].y =  halfH; v[0].u = 0.0f; v[0].v = 0.0f; v[0].abgr = 0xFFFFFFFFu;
        v[1].x =  halfW; v[1].y =  halfH; v[1].u = 1.0f; v[1].v = 0.0f; v[1].abgr = 0xFFFFFFFFu;
        v[2].x =  halfW; v[2].y = -halfH; v[2].u = 1.0f; v[2].v = 1.0f; v[2].abgr = 0xFFFFFFFFu;
        v[3].x = -halfW; v[3].y = -halfH; v[3].u = 0.0f; v[3].v = 1.0f; v[3].abgr = 0xFFFFFFFFu;
        idx[0] = 0; idx[1] = 1; idx[2] = 2;
        idx[3] = 0; idx[4] = 2; idx[5] = 3;

        sceGxmSetVertexProgram(s_gxmCtx, s_menuVp);
        sceGxmSetFragmentProgram(s_gxmCtx, s_videoFp);
        sceGxmSetFragmentTexture(s_gxmCtx, 0, &yuvTex);
        sceGxmSetCullMode(s_gxmCtx, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetBackDepthFunc(s_gxmCtx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetBackDepthWriteEnable(s_gxmCtx, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetVertexStream(s_gxmCtx, 0, v);
        sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, idx, 6);
    }

    s_bMenuPending = 0;
    std3D_EndScene();
}

int std3D_ClearZBuffer()
{
    if (Main_bHeadless || !s_bInScene)
        return 1;
    vita_clear_screen(0, 1);
    return 1;
}

// -----------------------------------------------------------------------------
// Render List Submission (Batched World Geometry)
// -----------------------------------------------------------------------------
void std3D_ResetRenderList()
{
    s_tmpVerticesAmt = 0;
    s_tmpTrisAmt = 0;
    s_curPoolVerts = NULL;
    s_curPoolVertsAmt = 0;
}

int std3D_RenderListVerticesFinish() { return 0; }

int std3D_AddRenderListVertices(D3DVERTEX* aVertices, int count)
{
    if (Main_bHeadless)
        return 1;
    s_tmpVertices = aVertices;
    s_tmpVerticesAmt = (size_t)count;
    s_curPoolVerts = NULL;
    s_curPoolVertsAmt = 0;

    if (s_bInScene && aVertices && count > 0) {
        // Transform each unique vertex ONCE per render list (3-4x fewer divisions & uncached writes,
        // plus SGX543 post-transform vertex cache hits when drawing indexed triangles!)
        vitaWorldVertex* outV = (vitaWorldVertex*)vita_pool_alloc_vtx((size_t)count * sizeof(vitaWorldVertex));
        if (outV) {
            const float scaleX = s_sceneScaleX;
            const float scaleY = s_sceneScaleY;
            for (int i = 0; i < count; i++) {
                const D3DVERTEX* src = &aVertices[i];
                float invW = src->nx * 32.0f;
                if (invW < 1e-5f)
                    invW = 1e-5f;
                outV[i].x = src->x * scaleX;
                outV[i].y = src->y * scaleY;
                outV[i].z = src->z;
                outV[i].w = 1.0f / invW;
                outV[i].u = src->tu;
                outV[i].v = src->tv;
                outV[i].abgr = argb_to_abgr(src->color);
            }
            s_curPoolVerts = outV;
            s_curPoolVertsAmt = (size_t)count;
        }
    }
    return 1;
}

static void vita_apply_world_state(int pipe, rdDDrawSurface* tex, int depthTest, int depthWrite, int cullBack)
{
    if (s_curPipe == VITA_PIPE_NONE) {
        sceGxmSetVertexProgram(s_gxmCtx, s_worldVp);
        if (s_uScreenScaleOffset) {
            void* uniformBuf = NULL;
            sceGxmReserveVertexDefaultUniformBuffer(s_gxmCtx, &uniformBuf);
            const float scaleOff[4] = {
                2.0f / (float)VITA_DISPLAY_WIDTH,
                -2.0f / (float)VITA_DISPLAY_HEIGHT,
                -1.0f,
                1.0f
            };
            sceGxmSetUniformDataF(uniformBuf, s_uScreenScaleOffset, 0, 4, scaleOff);
        }
    }

    if (pipe != s_curPipe) {
        switch (pipe) {
            case VITA_PIPE_WORLD_OPAQUE:
                sceGxmSetFragmentProgram(s_gxmCtx, s_worldOpaqueFp);
                break;
            case VITA_PIPE_WORLD_ALPHATEST:
                sceGxmSetFragmentProgram(s_gxmCtx, s_worldAlphaTestFp);
                break;
            case VITA_PIPE_WORLD_BLEND:
                sceGxmSetFragmentProgram(s_gxmCtx, s_worldBlendFp);
                break;
            case VITA_PIPE_SOLID_OPAQUE:
                sceGxmSetFragmentProgram(s_gxmCtx, s_worldSolidOpaqueFp);
                break;
            case VITA_PIPE_SOLID_BLEND:
                sceGxmSetFragmentProgram(s_gxmCtx, s_worldSolidBlendFp);
                break;
        }
        s_curPipe = pipe;
    }

    if (tex != s_curTex) {
        if (tex && tex->texture_loaded && (size_t)tex->texture_id < s_numTex) {
            sceGxmSetFragmentTexture(s_gxmCtx, 0, &s_aTex[tex->texture_id].tex);
        }
        s_curTex = tex;
    }

    if (depthTest != s_curDepthTest) {
        SceGxmDepthFunc fn = depthTest ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS;
        sceGxmSetFrontDepthFunc(s_gxmCtx, fn);
        sceGxmSetBackDepthFunc(s_gxmCtx, fn);
        s_curDepthTest = depthTest;
    }

    if (depthWrite != s_curDepthWrite) {
        SceGxmDepthWriteMode wm = depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
        sceGxmSetFrontDepthWriteEnable(s_gxmCtx, wm);
        sceGxmSetBackDepthWriteEnable(s_gxmCtx, wm);
        s_curDepthWrite = depthWrite;
    }

    if (cullBack != s_curCull) {
        sceGxmSetCullMode(s_gxmCtx, cullBack ? SCE_GXM_CULL_CW : SCE_GXM_CULL_NONE);
        s_curCull = cullBack;
    }
}

static inline void vita_fill_vertex(vitaWorldVertex* dst, const D3DVERTEX* src, float scaleX, float scaleY, uint32_t alphaMask)
{
    float invW = src->nx * 32.0f;
    if (invW < 1e-5f)
        invW = 1e-5f;
    float w = 1.0f / invW;

    dst->x = src->x * scaleX;
    dst->y = src->y * scaleY;
    dst->z = src->z;
    dst->w = w;
    dst->u = src->tu;
    dst->v = src->tv;
    dst->abgr = argb_to_abgr(src->color | alphaMask);
}

static void vita_draw_tri_batch(void)
{
    if (Main_bHeadless || !s_bInScene || !s_tmpTrisAmt || !s_curPoolVerts)
        return;

    rdTri* tris = s_tmpTris;

    // Group consecutive triangles with identical (pipeline, texture, depth/cull state)
    size_t i = 0;
    while (i < s_tmpTrisAmt) {
        rdDDrawSurface* tex = tris[i].texture;
        int isTex = tex && tex->texture_loaded && (size_t)tex->texture_id < s_numTex;
        int isBlend = (tris[i].flags & STD3D_TRI_BLEND) != 0;
        int depthTest = (tris[i].flags & STD3D_TRI_DEPTHTEST) ? 1 : 0;
        int depthWrite = (!isBlend && (tris[i].flags & STD3D_TRI_DEPTHWRITE)) ? 1 : 0;
        int cullBack = 0; // Keep double-sided like GL11/DC to avoid flipped-winding holes

        int pipe;
        if (isTex) {
            if (isBlend)
                pipe = VITA_PIPE_WORLD_BLEND;
            else if (s_aTex[tex->texture_id].isAlphaTex)
                pipe = VITA_PIPE_WORLD_ALPHATEST;
            else
                pipe = VITA_PIPE_WORLD_OPAQUE;
        } else {
            pipe = isBlend ? VITA_PIPE_SOLID_BLEND : VITA_PIPE_SOLID_OPAQUE;
            tex = NULL;
        }

        // Find run length of matching state (cap at 1024 tris -> 3072 indices)
        size_t start = i;
        size_t maxEnd = start + (VITA_SEQ_IDX_COUNT / 3);
        if (maxEnd > s_tmpTrisAmt)
            maxEnd = s_tmpTrisAmt;

        i++;
        while (i < maxEnd) {
            rdDDrawSurface* nt = tris[i].texture;
            int nIsTex = nt && nt->texture_loaded && (size_t)nt->texture_id < s_numTex;
            int nBlend = (tris[i].flags & STD3D_TRI_BLEND) != 0;
            int nDepthTest = (tris[i].flags & STD3D_TRI_DEPTHTEST) ? 1 : 0;
            int nDepthWrite = (!nBlend && (tris[i].flags & STD3D_TRI_DEPTHWRITE)) ? 1 : 0;
            int nPipe;
            if (nIsTex) {
                if (nBlend)
                    nPipe = VITA_PIPE_WORLD_BLEND;
                else if (s_aTex[nt->texture_id].isAlphaTex)
                    nPipe = VITA_PIPE_WORLD_ALPHATEST;
                else
                    nPipe = VITA_PIPE_WORLD_OPAQUE;
            } else {
                nPipe = nBlend ? VITA_PIPE_SOLID_BLEND : VITA_PIPE_SOLID_OPAQUE;
                nt = NULL;
            }

            if (nPipe != pipe || nt != tex || nDepthTest != depthTest || nDepthWrite != depthWrite)
                break;
            i++;
        }

        size_t triCount = i - start;
        size_t idxCount = triCount * 3;
        uint16_t* outI = vita_pool_alloc_idx(idxCount);
        if (!outI)
            return;

        // Build indices in cached RAM and burst-copy once to uncached GPU index pool
        for (size_t k = 0; k < triCount; k++) {
            const rdTri* t = &tris[start + k];
            s_idxStageBuf[k * 3 + 0] = (uint16_t)t->v1;
            s_idxStageBuf[k * 3 + 1] = (uint16_t)t->v2;
            s_idxStageBuf[k * 3 + 2] = (uint16_t)t->v3;
        }
        memcpy(outI, s_idxStageBuf, idxCount * sizeof(uint16_t));

        vita_apply_world_state(pipe, tex, depthTest, depthWrite, cullBack);
        sceGxmSetVertexStream(s_gxmCtx, 0, s_curPoolVerts);
        sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, outI, (uint32_t)idxCount);
    }
}

void std3D_AddRenderListTris(rdTri* tris, unsigned int num_tris)
{
    if (Main_bHeadless)
        return;
    s_tmpTris = tris;
    s_tmpTrisAmt = num_tris;
    vita_draw_tri_batch();
}

void std3D_AddRenderListLines(rdLine* lines, uint32_t num_lines)
{
    if (Main_bHeadless || !s_bInScene || !num_lines || !lines || !s_curPoolVerts)
        return;

    if (num_lines > (VITA_SEQ_IDX_COUNT / 2))
        num_lines = (VITA_SEQ_IDX_COUNT / 2);

    uint32_t idxCount = num_lines * 2;
    uint16_t* outI = vita_pool_alloc_idx(idxCount);
    if (!outI)
        return;

    for (uint32_t i = 0; i < num_lines; i++) {
        s_idxStageBuf[i * 2 + 0] = (uint16_t)lines[i].v1;
        s_idxStageBuf[i * 2 + 1] = (uint16_t)lines[i].v2;
    }
    memcpy(outI, s_idxStageBuf, idxCount * sizeof(uint16_t));

    vita_apply_world_state(VITA_PIPE_SOLID_OPAQUE, NULL, 1, 1, 0);
    sceGxmSetFrontPolygonMode(s_gxmCtx, SCE_GXM_POLYGON_MODE_LINE);
    sceGxmSetBackPolygonMode(s_gxmCtx, SCE_GXM_POLYGON_MODE_LINE);
    sceGxmSetVertexStream(s_gxmCtx, 0, s_curPoolVerts);
    sceGxmDraw(s_gxmCtx, SCE_GXM_PRIMITIVE_LINES, SCE_GXM_INDEX_FORMAT_U16, outI, idxCount);
    sceGxmSetFrontPolygonMode(s_gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
    sceGxmSetBackPolygonMode(s_gxmCtx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
}

void std3D_DrawRenderList()
{
    std3D_ResetRenderList();
}

// -----------------------------------------------------------------------------
// Palette & Dimensions
// -----------------------------------------------------------------------------
int std3D_SetCurrentPalette(rdColor24* a1, int a2)
{
    (void)a2;
    if (a1)
        memcpy(s_currentPalette, a1, sizeof(s_currentPalette));
    return 1;
}

void std3D_GetValidDimension(unsigned int inW, unsigned int inH, unsigned int* outW, unsigned int* outH)
{
    if (outW) *outW = inW;
    if (outH) *outH = inH;
}

int std3D_GetValidDimensions(int a1, int a2, int a3, int a4)
{
    (void)a1; (void)a2; (void)a3; (void)a4;
    return 1;
}

// -----------------------------------------------------------------------------
// Texture Cache (16-bit R5G6B5/A1R5G5B5 in 32 MiB GPU Arena — zero per-tex syscalls!)
// -----------------------------------------------------------------------------
static void* vita_tex_arena_alloc(size_t bytes)
{
    if (!s_texArena.ptr)
        return NULL;
    size_t off = ALIGN_UP(s_texArenaOffset, 64);
    if (off + bytes > s_texArena.size) {
        if (s_bInScene) {
            // Never call sceGxmFinish inside an active scene; defer reset to next std3D_StartScene
            s_bArenaNeedsReset = 1;
            return NULL;
        }
        std3D_UnloadAllTextures();
        off = 0;
        if (bytes > s_texArena.size)
            return NULL;
    }
    s_texArenaOffset = off + bytes;
    return (uint8_t*)s_texArena.ptr + off;
}

// PowerVR SGX543 Morton/Z-order swizzle index for power-of-two textures
static inline uint32_t vita_morton_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t minDim = (w < h) ? w : h;
    uint32_t idx = 0;
    uint32_t bit = 1;
    uint32_t shift = 0;
    while (bit < minDim) {
        idx |= ((y & bit) << shift) | ((x & bit) << (shift + 1));
        bit <<= 1;
        shift++;
    }
    if (w > h) {
        idx |= (x & ~(minDim - 1)) * minDim;
    } else if (h > w) {
        idx |= (y & ~(minDim - 1)) * minDim;
    }
    return idx;
}

static inline int vita_is_pot(uint32_t v)
{
    return (v >= 8) && ((v & (v - 1)) == 0);
}

int std3D_AddToTextureCache(tVBuffer* vbuf, rdDDrawSurface* texture, int is_alpha_tex, int no_alpha)
{
    if (Main_bHeadless)
        return 1;
    if (!vbuf || !texture)
        return 1;
    if (texture->texture_loaded)
        return 1;
    if (!s_bGxmReady && !std3D_Startup())
        return 1;

    uint32_t width = vbuf->format.width;
    uint32_t height = vbuf->format.height;
    if (!width || !height)
        return 1;

    uint8_t* src8 = (uint8_t*)vbuf->surface_lock_alloc;
    uint16_t* src16 = (uint16_t*)vbuf->surface_lock_alloc;
    if (!src8)
        return 1;

    // Swizzle power-of-two world textures (8..1024) for higher SGX543 texture cache hit rate
    int useSwizzle = vita_is_pot(width) && vita_is_pot(height) && width <= 1024 && height <= 1024;
    uint32_t stridePx = useSwizzle ? width : ALIGN_UP(width, 8);
    size_t texBytes = (size_t)stridePx * (size_t)height * 2;
    void* texMem = vita_tex_arena_alloc(texBytes);
    if (!texMem)
        return 1;

    // Stage into cached RAM when swizzling so Morton scatter writes stay in L1 cache,
    // then burst-copy once into uncached GPU arena memory.
    uint16_t* stageBuf = useSwizzle ? (uint16_t*)malloc(texBytes) : NULL;
    if (useSwizzle && !stageBuf) {
        useSwizzle = 0;
        stridePx = ALIGN_UP(width, 8);
    }

    SceGxmTexture gxmTex;
    SceGxmTextureFormat fmt;

    if (vbuf->format.format.is16bit) {
        uint32_t rowPx = vbuf->format.rowSize / 2;
        if (useSwizzle) {
            for (uint32_t y = 0; y < height; y++) {
                const uint16_t* srow = src16 + (size_t)y * rowPx;
                for (uint32_t x = 0; x < width; x++) {
                    stageBuf[vita_morton_index(x, y, width, height)] = srow[x];
                }
            }
            memcpy(texMem, stageBuf, texBytes);
        } else {
            uint16_t* dst = (uint16_t*)texMem;
            for (uint32_t y = 0; y < height; y++) {
                memcpy(dst + (size_t)y * stridePx, src16 + (size_t)y * rowPx, width * sizeof(uint16_t));
            }
        }
        fmt = (is_alpha_tex && !no_alpha)
            ? SCE_GXM_TEXTURE_FORMAT_A1R5G5B5
            : SCE_GXM_TEXTURE_FORMAT_R5G6B5;
    } else {
        // 8-bit texture -> expand to 16-bit R5G6B5 / A1R5G5B5 (half the VRAM & GPU bandwidth!)
        uint16_t lut[256];
        uint8_t* pal = (uint8_t*)vbuf->palette;
        const rdColor24* worldPal = (sithWorld_g_pCurrentWorld && sithWorld_g_pCurrentWorld->colormaps)
            ? sithWorld_g_pCurrentWorld->colormaps->colors
            : s_currentPalette;

        int useAlpha = (is_alpha_tex && !no_alpha);
        for (int i = 0; i < 256; i++) {
            uint8_t r, g, b;
            if (pal) {
                r = pal[i * 3 + 0];
                g = pal[i * 3 + 1];
                b = pal[i * 3 + 2];
            } else {
                r = worldPal[i].r;
                g = worldPal[i].g;
                b = worldPal[i].b;
            }
            if (useAlpha) {
                uint16_t a = (i == 0) ? 0x0000u : 0x8000u;
                lut[i] = a | ((uint16_t)(r >> 3) << 10) | ((uint16_t)(g >> 3) << 5) | (uint16_t)(b >> 3);
            } else {
                lut[i] = ((uint16_t)(r >> 3) << 11) | ((uint16_t)(g >> 2) << 5) | (uint16_t)(b >> 3);
            }
        }

        uint32_t rowBytes = vbuf->format.rowSize;
        if (useSwizzle) {
            for (uint32_t y = 0; y < height; y++) {
                const uint8_t* srow = src8 + (size_t)y * rowBytes;
                for (uint32_t x = 0; x < width; x++) {
                    stageBuf[vita_morton_index(x, y, width, height)] = lut[srow[x]];
                }
            }
            memcpy(texMem, stageBuf, texBytes);
        } else {
            uint16_t* dst = (uint16_t*)texMem;
            for (uint32_t y = 0; y < height; y++) {
                const uint8_t* srow = src8 + (size_t)y * rowBytes;
                uint16_t* drow = dst + (size_t)y * stridePx;
                for (uint32_t x = 0; x < width; x++) {
                    drow[x] = lut[srow[x]];
                }
            }
        }
        fmt = useAlpha ? SCE_GXM_TEXTURE_FORMAT_A1R5G5B5 : SCE_GXM_TEXTURE_FORMAT_R5G6B5;
    }

    if (stageBuf)
        free(stageBuf);

    if (useSwizzle) {
        sceGxmTextureInitSwizzled(&gxmTex, texMem, fmt, width, height, 0);
    } else {
        sceGxmTextureInitLinear(&gxmTex, texMem, fmt, width, height, 0);
    }
    sceGxmTextureSetMinFilter(&gxmTex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&gxmTex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&gxmTex, SCE_GXM_TEXTURE_ADDR_REPEAT);
    sceGxmTextureSetVAddrMode(&gxmTex, SCE_GXM_TEXTURE_ADDR_REPEAT);

    // Find reusable slot
    size_t idx = s_numTex;
    for (size_t i = 0; i < s_numTex; i++) {
        if (!s_aTex[i].surf && !s_aTex[i].data) {
            idx = i;
            break;
        }
    }
    if (idx == s_numTex) {
        if (s_numTex >= STD3D_MAX_TEXTURES) {
            return 1;
        }
        s_numTex++;
    }

    s_aTex[idx].surf       = texture;
    s_aTex[idx].uid        = -1;
    s_aTex[idx].data       = texMem;
    s_aTex[idx].bytes      = texBytes;
    s_aTex[idx].tex        = gxmTex;
    s_aTex[idx].w          = width;
    s_aTex[idx].h          = height;
    s_aTex[idx].isAlphaTex = (is_alpha_tex && !no_alpha) ? 1 : 0;
    s_aTex[idx].isPaletted = 0;

    texture->texture_id     = (int)idx;
    texture->texture_loaded = 1;
    texture->is_16bit       = vbuf->format.format.is16bit ? 1 : 0;
    texture->textureSize    = (uint32_t)texBytes;
    std3D_AddTextureToCacheList(texture);
    texture->frameNum       = std3D_frameCount;
    return 1;
}

void std3D_UnloadAllTextures()
{
    if (s_numTex == 0 && s_texArenaOffset == 0)
        return;

    if (s_bGxmReady && !s_bInScene) {
        sceGxmFinish(s_gxmCtx);
    }

    for (size_t i = 0; i < s_numTex; i++) {
        if (s_aTex[i].surf) {
            s_aTex[i].surf->texture_loaded = 0;
            s_aTex[i].surf->pNextCachedTexture = NULL;
            s_aTex[i].surf->pPrevCachedTexture = NULL;
        }
        memset(&s_aTex[i], 0, sizeof(s_aTex[i]));
        s_aTex[i].uid = -1;
    }
    s_numTex = 0;
    s_texArenaOffset = 0;
    std3D_pFirstTexCache = NULL;
    std3D_pLastTexCache = NULL;
    std3D_numCachedTextures = 0;
    vita_reset_state_cache();
}

void std3D_PurgeEntireTextureCache()
{
    std3D_UnloadAllTextures();
}

void std3D_RemoveTextureFromCacheList(rdDDrawSurface* pCacheTexture)
{
    if (!pCacheTexture)
        return;

    if (pCacheTexture == std3D_pFirstTexCache) {
        std3D_pFirstTexCache = pCacheTexture->pNextCachedTexture;
        if (std3D_pFirstTexCache) {
            std3D_pFirstTexCache->pPrevCachedTexture = NULL;
            if (!std3D_pFirstTexCache->pNextCachedTexture)
                std3D_pLastTexCache = std3D_pFirstTexCache;
        } else {
            std3D_pLastTexCache = NULL;
        }
    } else if (pCacheTexture == std3D_pLastTexCache) {
        std3D_pLastTexCache = pCacheTexture->pPrevCachedTexture;
        if (pCacheTexture->pPrevCachedTexture)
            pCacheTexture->pPrevCachedTexture->pNextCachedTexture = NULL;
        else
            std3D_pLastTexCache = std3D_pFirstTexCache;
    } else {
        if (pCacheTexture->pPrevCachedTexture)
            pCacheTexture->pPrevCachedTexture->pNextCachedTexture = pCacheTexture->pNextCachedTexture;
        if (pCacheTexture->pNextCachedTexture)
            pCacheTexture->pNextCachedTexture->pPrevCachedTexture = pCacheTexture->pPrevCachedTexture;
    }

    pCacheTexture->pNextCachedTexture = NULL;
    pCacheTexture->pPrevCachedTexture = NULL;
    pCacheTexture->frameNum = 0;
    --std3D_numCachedTextures;
}

void std3D_AddTextureToCacheList(rdDDrawSurface* pTexture)
{
    if (!pTexture)
        return;

    if (std3D_pFirstTexCache) {
        std3D_pLastTexCache->pNextCachedTexture = pTexture;
        pTexture->pPrevCachedTexture = std3D_pLastTexCache;
        pTexture->pNextCachedTexture = NULL;
        std3D_pLastTexCache = pTexture;
    } else {
        std3D_pLastTexCache = pTexture;
        std3D_pFirstTexCache = pTexture;
        pTexture->pPrevCachedTexture = NULL;
        pTexture->pNextCachedTexture = NULL;
    }
    ++std3D_numCachedTextures;
}

void std3D_UpdateFrameCount(rdDDrawSurface* pTexture)
{
    if (!pTexture)
        return;
    std3D_RemoveTextureFromCacheList(pTexture);
    std3D_AddTextureToCacheList(pTexture);
    pTexture->frameNum = std3D_frameCount;
}

void std3D_PurgeTextureEntry(int i)
{
    if (i < 0 || (size_t)i >= s_numTex)
        return;
    if (s_aTex[i].surf) {
        std3D_RemoveTextureFromCacheList(s_aTex[i].surf);
        s_aTex[i].surf->texture_loaded = 0;
    }
    memset(&s_aTex[i], 0, sizeof(s_aTex[i]));
    s_aTex[i].uid = -1;
}

void std3D_PurgeSurfaceRefs(rdDDrawSurface* texture)
{
    if (!texture || !texture->texture_loaded)
        return;
    int id = texture->texture_id;
    if (id >= 0 && (size_t)id < s_numTex && s_aTex[id].surf == texture) {
        std3D_PurgeTextureEntry(id);
    }
}

int std3D_PurgeTextureCache(size_t size)
{
    size_t freed = 0;
    rdDDrawSurface* cur = std3D_pFirstTexCache;
    while (cur && freed < size) {
        rdDDrawSurface* next = cur->pNextCachedTexture;
        if (cur->frameNum != std3D_frameCount) {
            freed += cur->textureSize;
            std3D_PurgeSurfaceRefs(cur);
        }
        cur = next;
    }
    return freed > 0;
}

// -----------------------------------------------------------------------------
// Menu / HUD / Cutscene Upload (Dirty-Tracked + Fast Zero-Skip for 3D HUD)
// -----------------------------------------------------------------------------
static uint32_t vita_hash_palette(const rdColor24* pal)
{
    uint32_t h = 2166136261u;
    const uint32_t* p = (const uint32_t*)pal;
    for (int i = 0; i < (256 * 3) / 4; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

void std3D_DrawMenu()
{
    if (Main_bHeadless || !s_bGxmReady)
        return;

    tVBuffer* vbuf = &Video_menuBuffer;
    if (!vbuf->surface_lock_alloc)
        return;

    uint32_t srcW = vbuf->format.width;
    uint32_t srcH = vbuf->format.height;
    uint32_t srcRow = vbuf->format.rowSize;
    if (!srcW || !srcH)
        return;

    if (!jkGame_isDDraw) {
        if (srcW > 640) srcW = 640;
        if (srcH > 480) srcH = 480;
    } else {
        if (srcW > VITA_MENU_TEX_W) srcW = VITA_MENU_TEX_W;
        if (srcH > VITA_MENU_TEX_H) srcH = VITA_MENU_TEX_H;
    }
    s_menuCurW = (int)srcW;
    s_menuCurH = (int)srcH;

    const rdColor24* palSrc = (const rdColor24*)stdDisplay_masterPalette;
    uint32_t palHash = vita_hash_palette(palSrc);
    int mode = jkGame_isDDraw ? 1 : 0;

    // Skip expensive 2 MiB CPU expansion if this backbuffer slot already matches
    if (s_menuUploadedMode[s_backBufferIdx] == mode
        && s_menuUploadedGen[s_backBufferIdx] == vbuf->dirtyGen
        && s_menuPalHash[s_backBufferIdx] == palHash
        && !vbuf->bDirty) {
        s_bMenuPending = 1;
        return;
    }

    uint16_t palLut[256];
    for (int i = 0; i < 256; i++) {
        uint16_t a = (mode && i == 0) ? 0x0000u : 0x8000u;
        palLut[i] = a
            | ((uint16_t)(palSrc[i].r >> 3) << 10)
            | ((uint16_t)(palSrc[i].g >> 3) << 5)
            | ((uint16_t)(palSrc[i].b >> 3));
    }

    uint16_t* dst = (uint16_t*)s_menuTexMem[s_backBufferIdx].ptr;
    uint8_t* rowZero = s_menuRowZero[s_backBufferIdx];
    const uint8_t* src = (const uint8_t*)vbuf->surface_lock_alloc;

    if (mode) {
        // 3D HUD fast path: ~75% of rows are 100% transparent (0). Skip already-clear rows
        // with ZERO uncached GPU writes, and burst-copy 16-bit A1R5G5B5 for non-empty rows!
        uint32_t w4 = srcW & ~3u;
        for (uint32_t y = 0; y < srcH; y++) {
            const uint8_t* srow = src + (size_t)y * srcRow;
            if (memcmp(srow, s_zeroRow960, srcW) == 0) {
                if (!rowZero[y]) {
                    memset(dst + (size_t)y * VITA_MENU_TEX_W, 0, (size_t)srcW * sizeof(uint16_t));
                    rowZero[y] = 1;
                }
                continue;
            }
            uint16_t* drow = dst + (size_t)y * VITA_MENU_TEX_W;
            uint32_t x = 0;
            for (; x < w4; x += 4) {
                uint32_t p4;
                memcpy(&p4, srow + x, 4);
                if (p4 == 0) {
                    s_menuRowBuf[x + 0] = 0;
                    s_menuRowBuf[x + 1] = 0;
                    s_menuRowBuf[x + 2] = 0;
                    s_menuRowBuf[x + 3] = 0;
                } else {
                    s_menuRowBuf[x + 0] = palLut[p4 & 0xFF];
                    s_menuRowBuf[x + 1] = palLut[(p4 >> 8) & 0xFF];
                    s_menuRowBuf[x + 2] = palLut[(p4 >> 16) & 0xFF];
                    s_menuRowBuf[x + 3] = palLut[(p4 >> 24) & 0xFF];
                }
            }
            for (; x < srcW; x++) {
                s_menuRowBuf[x] = palLut[srow[x]];
            }
            memcpy(drow, s_menuRowBuf, (size_t)srcW * sizeof(uint16_t));
            rowZero[y] = 0;
        }
    } else {
        for (uint32_t y = 0; y < srcH; y++) {
            const uint8_t* srow = src + (size_t)y * srcRow;
            uint16_t* drow = dst + (size_t)y * VITA_MENU_TEX_W;
            for (uint32_t x = 0; x < srcW; x++) {
                s_menuRowBuf[x] = palLut[srow[x]];
            }
            memcpy(drow, s_menuRowBuf, (size_t)srcW * sizeof(uint16_t));
            rowZero[y] = 0;
        }
    }

    s_menuUploadedMode[s_backBufferIdx] = mode;
    s_menuUploadedGen[s_backBufferIdx] = vbuf->dirtyGen;
    s_menuPalHash[s_backBufferIdx] = palHash;
    stdDisplay_VBufferClearDirty(vbuf);
    s_bMenuPending = 1;
}

// -----------------------------------------------------------------------------
// Remaining std3D Interface Stubs & Capabilities
// -----------------------------------------------------------------------------
void std3D_PurgeUIEntry(int i, int idx) { (void)i; (void)idx; }
void std3D_PurgeBitmapRefs(stdBitmap* pBitmap) { (void)pBitmap; }
void std3D_InitializeViewport(rdRect* viewRect) { (void)viewRect; }
int std3D_DrawOverlay() { return 1; }
int std3D_FindClosestDevice(uint32_t index, int a2) { (void)index; (void)a2; return 0; }
int std3D_SetRenderList(intptr_t a1) { (void)a1; return 0; }
intptr_t std3D_GetRenderList() { return 0; }
int std3D_CreateExecuteBuffer() { return 1; }
void std3D_DrawSceneFbo() {}
void std3D_Screenshot(const char* pFpath) { (void)pFpath; }

int std3D_HasAlpha()             { return 1; }
int std3D_HasModulateAlpha()     { return 1; }
int std3D_HasAlphaFlatStippled() { return 1; }

void std3D_ResetUIRenderList() {}
int std3D_AddBitmapToTextureCache(stdBitmap* texture, int mipIdx, int is_alpha_tex, int no_alpha)
{
    (void)texture; (void)mipIdx; (void)is_alpha_tex; (void)no_alpha;
    return 0;
}
void std3D_DrawUIBitmapRGBA(stdBitmap* pBmp, int mipIdx, flex_t dstX, flex_t dstY, rdRect* srcRect, flex_t scaleX, flex_t scaleY, int bAlphaOverwrite, uint8_t color_r, uint8_t color_g, uint8_t color_b, uint8_t color_a)
{
    (void)pBmp; (void)mipIdx; (void)dstX; (void)dstY; (void)srcRect; (void)scaleX; (void)scaleY;
    (void)bAlphaOverwrite; (void)color_r; (void)color_g; (void)color_b; (void)color_a;
}
void std3D_DrawUIBitmap(stdBitmap* pBmp, int mipIdx, flex_t dstX, flex_t dstY, rdRect* srcRect, flex_t scale, int bAlphaOverwrite)
{
    (void)pBmp; (void)mipIdx; (void)dstX; (void)dstY; (void)srcRect; (void)scale; (void)bAlphaOverwrite;
}
void std3D_DrawUIClearedRect(uint8_t palIdx, rdRect* dstRect) { (void)palIdx; (void)dstRect; }
void std3D_DrawUIClearedRectRGBA(uint8_t color_r, uint8_t color_g, uint8_t color_b, uint8_t color_a, rdRect* dstRect)
{
    (void)color_r; (void)color_g; (void)color_b; (void)color_a; (void)dstRect;
}

static const std3DCaps s_vitaCaps = {
    .bHasOffscreenFbo  = 0,
    .bHasShaderPalette = 1,
    .bHasRgbaTextures  = 1,
    .bHasReadback      = 0,
    .maxTexSize        = 2048,
};

const std3DCaps* std3D_GetCaps(void) { return &s_vitaCaps; }

uint32_t std3D_SyncVBuffer(tVBuffer* pVBuf) { (void)pVBuf; return 0; }
void std3D_ReleaseVBuffer(tVBuffer* pVBuf) { (void)pVBuf; }
int std3D_HasOffscreenCanvas(void) { return 0; }
void std3D_SetOffscreenCanvas(rdCanvas* pCanvas) { (void)pCanvas; }
int std3D_RecordVBufferComposite(tVBuffer* pDst, tVBuffer* pSrc, int dstX, int dstY, const rdRect* pSrcRect)
{
    (void)pDst; (void)pSrc; (void)dstX; (void)dstY; (void)pSrcRect;
    return 0;
}
void std3D_InvalidateVBufferComposite(tVBuffer* pDst, const rdRect* pOverwriteRect)
{
    (void)pDst; (void)pOverwriteRect;
}

#endif // TARGET_VITA
