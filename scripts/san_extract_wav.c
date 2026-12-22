// Extracts LucasArts Smush (.san) IACT audio to a standard 16-bit PCM .wav file
// using OpenJKDF2's bundled libsmusher (since FFmpeg's sanm demuxer skips IACT audio).
//
// Usage: san_extract_wav.exe input.san output.wav

#include "smush.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE* g_wav = NULL;
static uint32_t g_dataBytes = 0;

static void write_u16_le(FILE* f, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
    fwrite(b, 1, 2, f);
}

static void write_u32_le(FILE* f, uint32_t v)
{
    uint8_t b[4] = {
        (uint8_t)(v & 0xFF),
        (uint8_t)((v >> 8) & 0xFF),
        (uint8_t)((v >> 16) & 0xFF),
        (uint8_t)((v >> 24) & 0xFF)
    };
    fwrite(b, 1, 4, f);
}

static void on_audio(const uint8_t* data, size_t len)
{
    if (!g_wav || !data || len < 2)
        return;

    // libsmusher outputs 16-bit little-endian PCM (S16LE), matching WAV directly
    size_t n = len & ~(size_t)1;
    fwrite(data, 1, n, g_wav);
    g_dataBytes += (uint32_t)n;
    free((void*)data);
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <input.san> <output.wav>\n", argv[0]);
        return 1;
    }

    smush_ctx* ctx = smush_from_fpath(argv[1]);
    if (!ctx) {
        fprintf(stderr, "Failed to open %s\n", argv[1]);
        return 1;
    }

    g_wav = fopen(argv[2], "wb");
    if (!g_wav) {
        smush_destroy(ctx);
        fprintf(stderr, "Failed to create %s\n", argv[2]);
        return 1;
    }

    // Reserve 44-byte WAV header
    uint8_t hdr[44];
    memset(hdr, 0, sizeof(hdr));
    fwrite(hdr, 1, sizeof(hdr), g_wav);

    smush_set_audio_buffer_size(ctx, 4096);
    smush_set_audio_callback(ctx, on_audio);

    while (!smush_done(ctx)) {
        ctx->audio_buffer_collected_flushed = 0;
        smush_frame(ctx);
    }
    ctx->audio_buffer_collected_flushed = 0;
    smush_audio_flush(ctx);

    // libsmusher's IACT decoder always outputs 16-bit stereo PCM at 22050 Hz for MotS
    // (matching jkCutscene.c: stdSound_BufferCreate(1, 22050, 16, ...)).
    int rate = smush_audio_rate(ctx);
    if (rate != 11025 && rate != 22050 && rate != 44100)
        rate = 22050;
    int ch = 2;

    // Patch WAV header
    fseek(g_wav, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, g_wav);
    write_u32_le(g_wav, 36u + g_dataBytes);
    fwrite("WAVE", 1, 4, g_wav);
    fwrite("fmt ", 1, 4, g_wav);
    write_u32_le(g_wav, 16u);
    write_u16_le(g_wav, 1u); // PCM
    write_u16_le(g_wav, (uint16_t)ch);
    write_u32_le(g_wav, (uint32_t)rate);
    write_u32_le(g_wav, (uint32_t)(rate * ch * 2));
    write_u16_le(g_wav, (uint16_t)(ch * 2));
    write_u16_le(g_wav, 16u);
    fwrite("data", 1, 4, g_wav);
    write_u32_le(g_wav, g_dataBytes);

    fclose(g_wav);
    smush_destroy(ctx);
    return (g_dataBytes > 0) ? 0 : 2;
}
