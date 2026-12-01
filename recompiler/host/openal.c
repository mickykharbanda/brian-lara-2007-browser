/* OpenAL 1.1 (the subset Brian Lara 2007 uses): buffers hold PCM copied out of guest memory, sources
 * play one static buffer or a queue of streamed ones, and a mixer resamples them to stereo float.
 *
 * Output is NOT separate from DirectSound's: this adds into the same mix, so one mixer thread and one
 * ring feed the page's AudioWorklet (host/dsound.c). The game calls OpenAL with cdecl, so every entry
 * point returns with RET(0, ...) and leaves the arguments for the caller to remove.
 *
 * Not implemented, because the game never imports it: the listener (alListener*), so the listener stays
 * at the origin, and with no listener there is nothing to attenuate against -- source positions are
 * recorded but every source is mixed at its own gain. */
#ifdef RC_BRIAN_LARA
#include "win32.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define AL_RATE 44100

#define AL_NO_ERROR        0x0000
#define AL_INVALID_NAME    0xA001
#define AL_INVALID_ENUM    0xA002
#define AL_INVALID_VALUE   0xA003
#define AL_INVALID_OP      0xA004

#define AL_SOURCE_RELATIVE 0x0202
#define AL_PITCH           0x1003
#define AL_POSITION        0x1004
#define AL_DIRECTION       0x1005
#define AL_VELOCITY        0x1006
#define AL_LOOPING         0x1007
#define AL_BUFFER          0x1009
#define AL_GAIN            0x100A
#define AL_SOURCE_STATE    0x1010
#define AL_INITIAL         0x1011
#define AL_PLAYING         0x1012
#define AL_PAUSED          0x1013
#define AL_STOPPED         0x1014
#define AL_BUFFERS_QUEUED  0x1015
#define AL_BUFFERS_PROCESSED 0x1016
#define AL_VENDOR          0x1F00
#define AL_VERSION         0x1F01
#define AL_RENDERER        0x1F02
#define AL_EXTENSIONS      0x1F03

#define AL_FORMAT_MONO8    0x1100
#define AL_FORMAT_MONO16   0x1101
#define AL_FORMAT_STEREO8  0x1102
#define AL_FORMAT_STEREO16 0x1103
/* Brian Lara ships every sample as IMA ADPCM: 4 bits per sample, in blocks of 36 bytes per channel
   that decode to 65 samples. Both its music streams and its one-shot effects arrive this way, so
   without the decoder below there is no sound in this game at all, only noise. */
#define AL_FORMAT_MONO_IMA4   0x1300
#define AL_FORMAT_STEREO_IMA4 0x1301
#define IMA4_BLOCK   36
#define IMA4_SAMPLES 65

#define MAX_BUFFERS 2048
#define MAX_SOURCES 128
#define QUEUE_MAX   128

typedef struct {
    int used;
    void *pcm;              /* host copy: the game reuses its own staging memory after alBufferData */
    uint32_t frames;        /* frames, not bytes */
    int channels, bits;
    uint32_t rate;
} ABuf;

typedef struct {
    int used, state, looping, relative;
    float gain, pitch, pos[3];
    uint32_t statik;        /* AL_BUFFER, or 0 when this source streams */
    uint32_t queue[QUEUE_MAX];
    int qhead, qlen;        /* qhead indexes the buffer being played */
    int processed;          /* finished and waiting for alSourceUnqueueBuffers */
    double cursor;          /* frames into the current buffer, fractional for resampling */
} ASrc;

static ABuf g_bufs[MAX_BUFFERS];
static ASrc g_srcs[MAX_SOURCES];
static pthread_mutex_t g_al_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_al_error = AL_NO_ERROR;
static uint32_t g_device, g_context;   /* opaque handles, in guest memory so pointers compare equal */

/* Call counters. The page reads these to see what the game actually does per second -- whether it
   restarts sources, how deep its queues run -- rather than inferring it from how the output sounds. */
enum { C_PLAY, C_STOP, C_PAUSE, C_REWIND, C_QUEUE, C_UNQUEUE, C_BUFDATA, C_GETSTATE, C_MIXED, C_N };
static volatile uint32_t g_counts[C_N];
static inline void bump(int k) { __atomic_add_fetch(&g_counts[k], 1, __ATOMIC_RELAXED); }
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EMSCRIPTEN_KEEPALIVE uint32_t rc_openal_counts(void) { return (uint32_t)(uintptr_t)g_counts; }
EMSCRIPTEN_KEEPALIVE uint32_t rc_openal_playing(void) {
    uint32_t n = 0;
    for (int i = 1; i < MAX_SOURCES; i++) if (g_srcs[i].used && g_srcs[i].state == AL_PLAYING) n++;
    return n;
}
#endif

void audio_start_mixer(void);   /* host/dsound.c */

static void fail(int e) { if (g_al_error == AL_NO_ERROR) g_al_error = e; }

static ABuf *buffer_of(uint32_t id) {
    return id && id < MAX_BUFFERS && g_bufs[id].used ? &g_bufs[id] : NULL;
}
static ASrc *source_of(uint32_t id) {
    return id && id < MAX_SOURCES && g_srcs[id].used ? &g_srcs[id] : NULL;
}

/* The float arguments arrive as raw 32-bit words on the stack. */
static float as_float(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }

/* ------------------------------------------------------------------ IMA ADPCM */

static const int ima_index[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int ima_step[89] = {
        7,     8,     9,    10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
       25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
       88,    97,   107,   118,   130,   143,   157,   172,   189,   208,   229,   252,   277,
      305,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
     1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
     3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };

static int16_t ima_next(int nibble, int *pred, int *index) {
    int step = ima_step[*index];
    int diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    if (nibble & 8) diff = -diff;
    int p = *pred + diff;
    if (p > 32767) p = 32767;
    if (p < -32768) p = -32768;
    *pred = p;
    int i = *index + ima_index[nibble];
    if (i < 0) i = 0;
    if (i > 88) i = 88;
    *index = i;
    return (int16_t)p;
}

/* One 36-byte block -> 65 samples, written every `stride` samples so a stereo pair interleaves.
   The block opens with the first sample itself (little-endian) and the step index. */
static void ima_block(const uint8_t *in, int16_t *out, int stride) {
    int pred = (int16_t)(in[0] | in[1] << 8);
    int index = in[2];
    if (index > 88) index = 88;
    *out = (int16_t)pred;
    out += stride;
    for (int i = 0; i < 32; i++) {
        uint8_t byte = in[4 + i];
        *out = ima_next(byte & 0x0f, &pred, &index); out += stride;
        *out = ima_next(byte >> 4, &pred, &index);   out += stride;
    }
}

/* A stereo block is the two channels woven together, not one channel's block after the other.
   Seventy-two bytes: four of header for the left channel, four for the right, then the nibbles in
   alternating four-byte groups -- left, right, left, right -- eight groups each. Reading it as two
   separate 36-byte blocks, which is what this did, feeds the left channel the right channel's
   header as if it were audio and then alternates between the two channels' nibbles. The result
   still sounds like the music, because the predictor is reset by every header, but it runs away
   inside each block and is yanked back at the next one: measured off the phone, one audible click
   per block, about thirty a second, and 8.7% of samples driven into the clamp.

   The layout is not a guess. Over twenty thousand blocks of the menu music, bytes 3 and 7 of every
   72 are zero -- the reserved byte of each channel's header -- and bytes 2 and 6 never exceed 85,
   the step index never being above 88. Read this way the blocks also join up: the predictor stored
   in a block's header lands a median of 264 from where the previous block left off, against a
   typical step of 182 within a block, so the stream is continuous across the seam. Reading the
   nibbles high-first instead widens that gap to 430, so low nibble first is right too. */
static void ima_block_stereo(const uint8_t *in, int16_t *out) {
    for (int ch = 0; ch < 2; ch++) {
        int pred = (int16_t)(in[ch * 4] | in[ch * 4 + 1] << 8);
        int index = in[ch * 4 + 2];
        if (index > 88) index = 88;
        out[ch] = (int16_t)pred;                     /* the header's own sample is the first one */
        int n = 1;
        for (int g = 0; g < 8; g++) {
            const uint8_t *src = in + 8 + g * 8 + ch * 4;
            for (int i = 0; i < 4; i++) {
                out[n++ * 2 + ch] = ima_next(src[i] & 0x0f, &pred, &index);
                out[n++ * 2 + ch] = ima_next(src[i] >> 4, &pred, &index);
            }
        }
    }
}

/* Decodes a whole IMA4 buffer to interleaved 16-bit.
   Returns the samples per channel, or 0 if the data is not a whole number of blocks. */
static uint32_t ima_decode(const uint8_t *in, uint32_t size, int channels, int16_t **out) {
    uint32_t block = (uint32_t)IMA4_BLOCK * channels;
    if (!size || size % block) return 0;
    uint32_t blocks = size / block;              /* per channel */
    uint32_t frames = blocks * IMA4_SAMPLES;
    int16_t *pcm = malloc((size_t)frames * channels * sizeof *pcm);
    if (!pcm) return 0;
    for (uint32_t b = 0; b < blocks; b++) {
        int16_t *at = pcm + (size_t)b * IMA4_SAMPLES * channels;
        if (channels == 2) ima_block_stereo(in + (size_t)b * 2 * IMA4_BLOCK, at);
        else ima_block(in + (size_t)b * IMA4_BLOCK, at, 1);
    }
    *out = pcm;
    return frames;
}

/* ------------------------------------------------------------------ mixing */

static void sample_at(const ABuf *b, uint32_t frame, float *l, float *r) {
    if (b->bits == 16) {
        const int16_t *p = (const int16_t *)b->pcm + (size_t)frame * b->channels;
        *l = p[0] / 32768.f;
        *r = b->channels == 2 ? p[1] / 32768.f : *l;
    } else {
        const uint8_t *p = (const uint8_t *)b->pcm + (size_t)frame * b->channels;
        *l = (p[0] - 128) / 128.f;
        *r = b->channels == 2 ? (p[1] - 128) / 128.f : *l;
    }
}

/* The buffer this source is playing: its static one, or the head of its queue. */
static ABuf *current(ASrc *s) {
    if (s->statik) return buffer_of(s->statik);
    return s->qlen ? buffer_of(s->queue[s->qhead]) : NULL;
}

/* Finishes the head of the queue: it becomes "processed" and the next one starts. */
static int next_in_queue(ASrc *s) {
    if (s->statik) return 0;
    if (s->qlen + s->processed < QUEUE_MAX) s->processed++;   /* bounded by the array, nothing else */
    s->qhead = (s->qhead + 1) % QUEUE_MAX;
    s->qlen--;
    s->cursor = 0;
    return s->qlen > 0;
}

static void mix_source(ASrc *s, float *out, int frames) {
    for (int i = 0; i < frames && s->state == AL_PLAYING; ) {
        ABuf *b = current(s);
        if (!b || !b->frames) {
            if (!s->statik && s->qlen) { next_in_queue(s); continue; }
            s->state = AL_STOPPED;
            break;
        }
        double step = (double)b->rate * (s->pitch > 0 ? s->pitch : 1.f) / AL_RATE;
        for (; i < frames; i++) {
            uint32_t f = (uint32_t)s->cursor;
            if (f >= b->frames) break;
            /* Interpolate between the two neighbouring samples. Picking the nearest one instead
               (which is what this did at first) rings badly at these rates -- the game's audio is
               32 kHz and 24 kHz against a 44.1 kHz mix, so the error lands differently on nearly
               every output sample and is heard as a crackle over everything. */
            float l0, r0, l1, r1;
            sample_at(b, f, &l0, &r0);
            uint32_t next = f + 1 < b->frames ? f + 1 : f;
            sample_at(b, next, &l1, &r1);
            float t = (float)(s->cursor - f);
            out[2 * i] += (l0 + (l1 - l0) * t) * s->gain;
            out[2 * i + 1] += (r0 + (r1 - r0) * t) * s->gain;
            s->cursor += step;
        }
        if (s->cursor < b->frames) continue;        /* ran out of output, not out of buffer */
        if (s->statik) {
            if (s->looping) s->cursor -= b->frames;
            else { s->state = AL_STOPPED; s->cursor = 0; }
        } else if (!next_in_queue(s)) {
            s->state = AL_STOPPED;                  /* starved: the game queues more and plays again */
            static unsigned starved;
            if (!(starved++ % 64)) LOG("[openal] stream ran dry (%u so far, %d waiting to unqueue)\n",
                                       starved, s->processed);
        }
    }
}

/* Called from the DirectSound mixer thread, which owns the ring and the pacing. Adds, never clears. */
void openal_mix(float *out, int frames) {
    bump(C_MIXED);
    pthread_mutex_lock(&g_al_lock);
    for (int i = 1; i < MAX_SOURCES; i++)
        if (g_srcs[i].used && g_srcs[i].state == AL_PLAYING) mix_source(&g_srcs[i], out, frames);
    pthread_mutex_unlock(&g_al_lock);
}

/* ------------------------------------------------------------------ ALC */

#define W(name) static void name(CPU *c)

void w_alcOpenDevice(CPU *c) {
    if (!g_device) g_device = heap_alloc(16, 1);
    audio_start_mixer();
    LOG("[openal] device opened\n");
    RET(0, g_device);
}
void w_alcCloseDevice(CPU *c) { RET(0, 1); }
void w_alcCreateContext(CPU *c) {
    if (!g_context) g_context = heap_alloc(16, 1);
    RET(0, g_context);
}
void w_alcDestroyContext(CPU *c) { RET(0, 0); }
void w_alcMakeContextCurrent(CPU *c) { RET(0, 1); }
void w_alcProcessContext(CPU *c) { RET(0, 0); }
void w_alcSuspendContext(CPU *c) { RET(0, 0); }
void w_alcGetError(CPU *c) { RET(0, 0); }
void w_alcIsExtensionPresent(CPU *c) { RET(0, 0); }   /* no EFX */
void w_alcGetIntegerv(CPU *c) {
    uint32_t size = ARG(2), data = ARG(3);
    for (uint32_t i = 0; i < size; i++) W32(data + 4 * i, 0);
    RET(0, 0);
}

/* A guest-memory copy of `s`, allocated once per distinct string. */
static uint32_t guest_string(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1;
    uint32_t p = heap_alloc(n, 0);
    memcpy(HP(p), s, n);
    return p;
}

void w_alcGetString(CPU *c) {
    static uint32_t name;
    if (!name) name = guest_string("Recompiled OpenAL");
    RET(0, name);
}

/* ------------------------------------------------------------------ AL: buffers */

W(al_gen_buffers) {
    uint32_t n = ARG(0), out = ARG(1);
    pthread_mutex_lock(&g_al_lock);
    for (uint32_t k = 0; k < n; k++) {
        int id = 0;
        for (int i = 1; i < MAX_BUFFERS; i++) if (!g_bufs[i].used) { id = i; break; }
        if (!id) { fail(AL_INVALID_VALUE); break; }
        memset(&g_bufs[id], 0, sizeof g_bufs[id]);
        g_bufs[id].used = 1;
        W32(out + 4 * k, (uint32_t)id);
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_delete_buffers) {
    uint32_t n = ARG(0), in = ARG(1);
    pthread_mutex_lock(&g_al_lock);
    for (uint32_t k = 0; k < n; k++) {
        ABuf *b = buffer_of(R32(in + 4 * k));
        if (!b) continue;
        free(b->pcm);
        memset(b, 0, sizeof *b);
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_buffer_data) {
    bump(C_BUFDATA);
    uint32_t id = ARG(0), format = ARG(1), data = ARG(2), size = ARG(3), rate = ARG(4);
    pthread_mutex_lock(&g_al_lock);
    ABuf *b = buffer_of(id);
    if (!b) { fail(AL_INVALID_NAME); pthread_mutex_unlock(&g_al_lock); RET(0, 0); }
    int ima = (format == AL_FORMAT_MONO_IMA4 || format == AL_FORMAT_STEREO_IMA4);
    int channels = (format == AL_FORMAT_STEREO8 || format == AL_FORMAT_STEREO16 ||
                    format == AL_FORMAT_STEREO_IMA4) ? 2 : 1;
    int bits = (format == AL_FORMAT_MONO8 || format == AL_FORMAT_STEREO8) ? 8 : 16;
    if (!ima && format != AL_FORMAT_MONO8 && format != AL_FORMAT_MONO16 &&
        format != AL_FORMAT_STEREO8 && format != AL_FORMAT_STEREO16) {
        LOG("[openal] unsupported format %04x (%u bytes at %u Hz): left silent\n", format, size, rate);
        fail(AL_INVALID_ENUM);
        pthread_mutex_unlock(&g_al_lock);
        RET(0, 0);
    }
    void *pcm = NULL;
    uint32_t frames = 0;
    if (ima) {
        int16_t *decoded = NULL;
        frames = ima_decode(HP(data), size, channels, &decoded);
        if (!frames) {
            LOG("[openal] IMA4 buffer of %u bytes is not whole blocks: left silent\n", size);
            fail(AL_INVALID_VALUE);
            pthread_mutex_unlock(&g_al_lock);
            RET(0, 0);
        }
        pcm = decoded;
        /* With the `audio-debug` marker in the game folder (the same switch the mix recorder uses),
           keep the first big music buffer both ways round: the bytes the game handed us and the
           samples we made of them. Everything after this can then be worked out on a desktop
           instead of by rebuilding the engine. Written once, for the first buffer over a megabyte. */
        {
            extern char g_game_root[1024], g_user_root[1024];
            extern int access(const char *, int);   /* <unistd.h> is not pulled in here */
            static int done;
            char marker[1100];
            snprintf(marker, sizeof marker, "%s/audio-debug", g_game_root);
            if (!done && size > (1u << 20) && access(marker, 0 /* F_OK */) == 0) {
                char path[1100];
                done = 1;
                snprintf(path, sizeof path, "%s/ima-raw.bin", g_user_root);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(HP(data), 1, size, f); fclose(f); }
                snprintf(path, sizeof path, "%s/ima-pcm.s16", g_user_root);
                f = fopen(path, "wb");
                if (f) { fwrite(decoded, sizeof(int16_t) * channels, frames, f); fclose(f); }
                fprintf(stderr, "[openal] kept %u bytes of IMA4 and %u decoded frames for inspection\n",
                        size, frames);
            }
        }
    } else {
        uint32_t fb = (uint32_t)channels * bits / 8;
        if (size) {
            pcm = malloc(size);
            if (!pcm) { fail(AL_INVALID_VALUE); pthread_mutex_unlock(&g_al_lock); RET(0, 0); }
            memcpy(pcm, HP(data), size);
        }
        frames = fb ? size / fb : 0;
    }
    free(b->pcm);
    b->pcm = pcm;
    b->frames = frames;
    b->channels = channels;
    b->bits = bits;
    b->rate = rate ? rate : AL_RATE;
    static uint32_t seen_format, seen_rate;
    if (format != seen_format || rate != seen_rate) {
        seen_format = format; seen_rate = rate;
        LOG("[openal] format %04x%s -> %d ch %d bit %u Hz (%u bytes in, %u frames out)\n",
            format, ima ? " (IMA4)" : "", channels, bits, b->rate, size, b->frames);
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

/* ------------------------------------------------------------------ AL: sources */

W(al_gen_sources) {
    uint32_t n = ARG(0), out = ARG(1);
    pthread_mutex_lock(&g_al_lock);
    for (uint32_t k = 0; k < n; k++) {
        int id = 0;
        for (int i = 1; i < MAX_SOURCES; i++) if (!g_srcs[i].used) { id = i; break; }
        if (!id) { fail(AL_INVALID_VALUE); break; }
        ASrc *s = &g_srcs[id];
        memset(s, 0, sizeof *s);
        s->used = 1; s->state = AL_INITIAL; s->gain = 1.f; s->pitch = 1.f;
        W32(out + 4 * k, (uint32_t)id);
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_delete_sources) {
    uint32_t n = ARG(0), in = ARG(1);
    pthread_mutex_lock(&g_al_lock);
    for (uint32_t k = 0; k < n; k++) {
        ASrc *s = source_of(R32(in + 4 * k));
        if (s) memset(s, 0, sizeof *s);
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_sourcei) {
    uint32_t id = ARG(0), param = ARG(1), value = ARG(2);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    if (!s) fail(AL_INVALID_NAME);
    else if (param == AL_BUFFER) { s->statik = value; s->cursor = 0; s->qlen = s->qhead = s->processed = 0; }
    else if (param == AL_LOOPING) s->looping = (int)value;
    else if (param == AL_SOURCE_RELATIVE) s->relative = (int)value;
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_sourcef) {
    uint32_t id = ARG(0), param = ARG(1);
    float v = as_float(ARG(2));
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    if (!s) fail(AL_INVALID_NAME);
    else if (param == AL_GAIN) s->gain = v < 0 ? 0 : v;
    else if (param == AL_PITCH) s->pitch = v > 0 ? v : 1.f;
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_source3f) {
    uint32_t id = ARG(0), param = ARG(1);
    float x = as_float(ARG(2)), y = as_float(ARG(3)), z = as_float(ARG(4));
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    if (s && param == AL_POSITION) { s->pos[0] = x; s->pos[1] = y; s->pos[2] = z; }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_source3i) { RET(0, 0); }

W(al_get_sourcei) {
    bump(C_GETSTATE);
    uint32_t id = ARG(0), param = ARG(1), out = ARG(2);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    uint32_t v = 0;
    if (!s) fail(AL_INVALID_NAME);
    else if (param == AL_SOURCE_STATE) v = (uint32_t)s->state;
    else if (param == AL_BUFFERS_QUEUED) v = (uint32_t)(s->qlen + s->processed);
    else if (param == AL_BUFFERS_PROCESSED) v = (uint32_t)s->processed;
    else if (param == AL_BUFFER) v = s->statik;
    else if (param == AL_LOOPING) v = (uint32_t)s->looping;
    pthread_mutex_unlock(&g_al_lock);
    if (out) W32(out, v);
    RET(0, 0);
}

W(al_source_play) {
    bump(C_PLAY);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(ARG(0));
    if (s) {
        if (s->state != AL_PAUSED) s->cursor = 0;
        s->state = AL_PLAYING;
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}
W(al_source_stop) {
    bump(C_STOP);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(ARG(0));
    if (s) { s->state = AL_STOPPED; s->cursor = 0; }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}
W(al_source_pause) {
    bump(C_PAUSE);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(ARG(0));
    if (s && s->state == AL_PLAYING) s->state = AL_PAUSED;
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}
W(al_source_rewind) {
    bump(C_REWIND);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(ARG(0));
    if (s) { s->state = AL_INITIAL; s->cursor = 0; }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

W(al_source_queue) {
    bump(C_QUEUE);
    uint32_t id = ARG(0), n = ARG(1), in = ARG(2);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    if (!s) fail(AL_INVALID_NAME);
    else for (uint32_t k = 0; k < n; k++) {
        if (s->qlen + s->processed >= QUEUE_MAX) { fail(AL_INVALID_VALUE); break; }
        s->queue[(s->qhead + s->qlen) % QUEUE_MAX] = R32(in + 4 * k);
        s->qlen++;
        s->statik = 0;   /* a queued source is a streaming one */
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

/* Hands back the oldest finished buffers. They sit between qhead - processed and qhead. */
W(al_source_unqueue) {
    bump(C_UNQUEUE);
    uint32_t id = ARG(0), n = ARG(1), out = ARG(2);
    pthread_mutex_lock(&g_al_lock);
    ASrc *s = source_of(id);
    if (!s || (int)n > s->processed) fail(AL_INVALID_VALUE);
    else for (uint32_t k = 0; k < n; k++) {
        int slot = (s->qhead - s->processed + QUEUE_MAX) % QUEUE_MAX;
        if (out) W32(out + 4 * k, s->queue[slot]);
        s->processed--;
    }
    pthread_mutex_unlock(&g_al_lock);
    RET(0, 0);
}

/* ------------------------------------------------------------------ AL: misc */

W(al_get_error) {
    int e = g_al_error;
    g_al_error = AL_NO_ERROR;
    RET(0, (uint32_t)e);
}
W(al_get_string) {
    static uint32_t vendor, version, renderer, empty;
    uint32_t param = ARG(0);
    if (!vendor) {
        vendor = guest_string("Recompiled");
        version = guest_string("1.1");
        renderer = guest_string("Software");
        empty = guest_string("");
    }
    RET(0, param == AL_VENDOR ? vendor : param == AL_VERSION ? version
           : param == AL_RENDERER ? renderer : empty);
}
W(al_get_proc_address) { RET(0, 0); }    /* no extensions: the game falls back to plain OpenAL */
W(al_distance_model) { RET(0, 0); }      /* no listener, so nothing to attenuate against */
W(al_doppler_factor) { RET(0, 0); }

/* ------------------------------------------------------------------ table */

static const ImportHandler openal_list[] = {
    { "OPENAL32.DLL!alcOpenDevice", w_alcOpenDevice },
    { "OPENAL32.DLL!alcCloseDevice", w_alcCloseDevice },
    { "OPENAL32.DLL!alcCreateContext", w_alcCreateContext },
    { "OPENAL32.DLL!alcDestroyContext", w_alcDestroyContext },
    { "OPENAL32.DLL!alcMakeContextCurrent", w_alcMakeContextCurrent },
    { "OPENAL32.DLL!alcProcessContext", w_alcProcessContext },
    { "OPENAL32.DLL!alcSuspendContext", w_alcSuspendContext },
    { "OPENAL32.DLL!alcGetError", w_alcGetError },
    { "OPENAL32.DLL!alcGetString", w_alcGetString },
    { "OPENAL32.DLL!alcGetIntegerv", w_alcGetIntegerv },
    { "OPENAL32.DLL!alcIsExtensionPresent", w_alcIsExtensionPresent },
    { "OPENAL32.DLL!alGenBuffers", al_gen_buffers },
    { "OPENAL32.DLL!alDeleteBuffers", al_delete_buffers },
    { "OPENAL32.DLL!alBufferData", al_buffer_data },
    { "OPENAL32.DLL!alGenSources", al_gen_sources },
    { "OPENAL32.DLL!alDeleteSources", al_delete_sources },
    { "OPENAL32.DLL!alSourcei", al_sourcei },
    { "OPENAL32.DLL!alSourcef", al_sourcef },
    { "OPENAL32.DLL!alSource3f", al_source3f },
    { "OPENAL32.DLL!alSource3i", al_source3i },
    { "OPENAL32.DLL!alGetSourcei", al_get_sourcei },
    { "OPENAL32.DLL!alSourcePlay", al_source_play },
    { "OPENAL32.DLL!alSourceStop", al_source_stop },
    { "OPENAL32.DLL!alSourcePause", al_source_pause },
    { "OPENAL32.DLL!alSourceRewind", al_source_rewind },
    { "OPENAL32.DLL!alSourceQueueBuffers", al_source_queue },
    { "OPENAL32.DLL!alSourceUnqueueBuffers", al_source_unqueue },
    { "OPENAL32.DLL!alGetError", al_get_error },
    { "OPENAL32.DLL!alGetString", al_get_string },
    { "OPENAL32.DLL!alGetProcAddress", al_get_proc_address },
    { "OPENAL32.DLL!alDistanceModel", al_distance_model },
    { "OPENAL32.DLL!alDopplerFactor", al_doppler_factor },
};
const ImportTable openal_imports = { openal_list, sizeof openal_list / sizeof openal_list[0] };

#endif
