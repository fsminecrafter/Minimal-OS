// libasound.so.2 for Linux programs on Minimal-OS: ALSA's sound output, on SYS_AUDIO_STREAM.
//
// One card with one output, "default" (every name opens it). What a program writes is turned
// into 16-bit stereo (surround sound is mixed down) and goes to a stream of the kernel's mixer, which also changes the rate.
// There is no recording and no mmap access (programs then use snd_pcm_writei). A stream that
// runs dry plays silence and goes on with the next sound, so a program never sees an xrun.
//
// gcc -DREAL_ALSA_HEADER -fsyntax-only ... compares the functions with ALSA's own header.
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "syscall.h"

#define API __attribute__((visibility("default")))

#ifdef REAL_ALSA_HEADER
#include <alsa/asoundlib.h>
#else
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;
typedef enum { SND_PCM_STREAM_PLAYBACK, SND_PCM_STREAM_CAPTURE } snd_pcm_stream_t;
typedef enum { SND_PCM_ACCESS_RW_INTERLEAVED = 3, SND_PCM_ACCESS_LAST } snd_pcm_access_t;
typedef enum { SND_PCM_FORMAT_UNKNOWN = -1, SND_PCM_FORMAT_S8, SND_PCM_FORMAT_U8, SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S24_LE = 6,
               SND_PCM_FORMAT_S32_LE = 10, SND_PCM_FORMAT_FLOAT_LE = 14, SND_PCM_FORMAT_S24_3LE = 32 } snd_pcm_format_t;
typedef enum { SND_PCM_SUBFORMAT_STD } snd_pcm_subformat_t;
typedef enum { SND_PCM_STATE_OPEN, SND_PCM_STATE_SETUP, SND_PCM_STATE_PREPARED, SND_PCM_STATE_RUNNING } snd_pcm_state_t;
typedef enum { SND_PCM_TYPE_HW } snd_pcm_type_t;
typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
typedef struct _snd_pcm_sw_params snd_pcm_sw_params_t;
typedef struct _snd_pcm_info snd_pcm_info_t;
typedef struct _snd_pcm_status snd_pcm_status_t;
typedef struct _snd_pcm_format_mask snd_pcm_format_mask_t;
typedef struct _snd_ctl snd_ctl_t;
typedef struct _snd_ctl_card_info snd_ctl_card_info_t;
typedef struct _snd_pcm_channel_area snd_pcm_channel_area_t;
typedef struct _snd_output snd_output_t;
typedef struct _snd_config snd_config_t;
typedef void (*snd_lib_error_handler_t)(const char* file, int line, const char* function, int err, const char* fmt, ...);
#endif

enum { RATE, CHANNELS, PERIOD, BUFFER, VALUES };
static const unsigned long least[VALUES] = { 8000, 1, 64, 1024 }, most[VALUES] = { 96000, 8, SYSCALL_AUDIO_STREAM_FRAMES / 2, SYSCALL_AUDIO_STREAM_FRAMES };

struct _snd_pcm_hw_params { unsigned long min[VALUES], max[VALUES]; int format, access; };      // format, access: -1 = any
struct _snd_pcm_sw_params { unsigned long avail_min, start, stop, silence, silence_size, boundary; int tstamp; };
struct _snd_pcm_info { unsigned device, subdevice; int stream, card; };
struct _snd_pcm_status { int state; unsigned long avail; long delay; struct timespec at; };
struct _snd_pcm_format_mask { uint64_t bits; };
struct _snd_ctl { int unused; };
struct _snd_ctl_card_info { int unused; };
struct _snd_pcm {
    pthread_mutex_t lock;
    uint32_t handle;            // the kernel's stream, 0 = none
    snd_pcm_state_t state;
    int nonblock;
    struct _snd_pcm_hw_params hw;
    struct _snd_pcm_sw_params sw;
    char name[64];
};

// ---- the kernel ----

// SYS_* errors are close to the top of the 64-bit range.
static int64_t stream(syscall_audio_stream_t* r, uint32_t op) {
    r->size = sizeof(*r);
    r->version = SYS_AUDIO_STREAM_ABI_VERSION;
    r->op = op;
    int64_t result;
    __asm__ volatile("int $0x80" : "=a"(result) : "a"((uint64_t)SYS_AUDIO_STREAM), "D"(r), "S"(0ull), "d"(0ull) : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
    return result;
}

static int64_t k_open(uint32_t rate, uint32_t channels) {
    syscall_audio_stream_t r = { .rate = rate, .channels = channels > 2 ? 2 : channels };
    int64_t h = stream(&r, SYS_AUDIO_STREAM_OPEN);
    if (h >= 1 && h <= (int64_t)SYSCALL_AUDIO_STREAMS) return h;
    return (uint64_t)h == (uint64_t)SYS_ERR_BUSY ? -EBUSY : -ENOENT;
}
static void k_close(uint32_t handle) {
    syscall_audio_stream_t r = { .handle = handle };
    if (handle) stream(&r, SYS_AUDIO_STREAM_CLOSE);
}
static unsigned long k_queued(uint32_t handle) {
    syscall_audio_stream_t r = { .handle = handle };
    if (stream(&r, SYS_AUDIO_STREAM_QUERY) != 0) return 0;
    return r.queued < 2 ? 0 : r.queued;         // the last frame stays: the mixer needs two
}
static void nap(unsigned long us) {
    struct timespec t = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 };
    nanosleep(&t, NULL);
}

// ---- formats ----

static const uint64_t formats = 1ull << SND_PCM_FORMAT_S8 | 1ull << SND_PCM_FORMAT_U8 | 1ull << SND_PCM_FORMAT_S16_LE | 1ull << SND_PCM_FORMAT_S24_LE |
                                1ull << SND_PCM_FORMAT_S32_LE | 1ull << SND_PCM_FORMAT_FLOAT_LE | 1ull << SND_PCM_FORMAT_S24_3LE;
static int has_format(int f) { return f >= 0 && f < 64 && (formats >> f & 1); }
static int bytes_of(int f) {
    switch (f) {
        case SND_PCM_FORMAT_S8: case SND_PCM_FORMAT_U8: return 1;
        case SND_PCM_FORMAT_S16_LE: return 2;
        case SND_PCM_FORMAT_S24_3LE: return 3;
        case SND_PCM_FORMAT_S24_LE: case SND_PCM_FORMAT_S32_LE: case SND_PCM_FORMAT_FLOAT_LE: return 4;
        default: return -EINVAL;
    }
}
static void to_s16(int format, const void* in, int16_t* out, size_t n) {
    const uint8_t* b = in;
    switch (format) {
        case SND_PCM_FORMAT_S8: for (size_t i = 0; i < n; i++) out[i] = (int16_t)((uint16_t)b[i] << 8); break;
        case SND_PCM_FORMAT_U8: for (size_t i = 0; i < n; i++) out[i] = (int16_t)((b[i] - 128) * 256); break;
        case SND_PCM_FORMAT_S16_LE: memcpy(out, in, n * 2); break;
        case SND_PCM_FORMAT_S24_3LE: for (size_t i = 0; i < n; i++) memcpy(&out[i], b + i * 3 + 1, 2); break;
        case SND_PCM_FORMAT_S24_LE: for (size_t i = 0; i < n; i++) memcpy(&out[i], b + i * 4 + 1, 2); break;
        case SND_PCM_FORMAT_S32_LE: for (size_t i = 0; i < n; i++) memcpy(&out[i], b + i * 4 + 2, 2); break;
        case SND_PCM_FORMAT_FLOAT_LE:
            for (size_t i = 0; i < n; i++) {
                float v;
                memcpy(&v, b + i * 4, 4);
                v *= 32768.0f;
                out[i] = v >= 32767.0f ? 32767 : v > -32768.0f ? (int16_t)v : v <= -32768.0f ? -32768 : 0;    // the last one: not a number
            }
            break;
        default: memset(out, 0, n * 2);
    }
}
// Surround sound to stereo, in place. ALSA's order: front left and right, rear left and right, centre,
// bass (left out, as it is meant for a speaker of its own), side left and right.
static void to_stereo(int16_t* s, size_t frames, size_t channels) {
    const int16_t* in = s;
    for (size_t i = 0; i < frames; i++, in += channels) {
        int both = channels == 3 ? in[2] : channels > 4 ? in[4] : 0, l = in[0], r = in[1];
        if (channels > 3) { l += in[2] * 181 / 256; r += in[3] * 181 / 256; }      // 181/256: 3 dB less
        if (channels > 7) { l += in[6] * 181 / 256; r += in[7] * 181 / 256; }
        l += both * 181 / 256;
        r += both * 181 / 256;
        *s++ = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        *s++ = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}
API int snd_pcm_format_physical_width(snd_pcm_format_t f) { int b = bytes_of(f); return b < 0 ? b : b * 8; }
API int snd_pcm_format_width(snd_pcm_format_t f) { return f == SND_PCM_FORMAT_S24_LE ? 24 : snd_pcm_format_physical_width(f); }
API ssize_t snd_pcm_format_size(snd_pcm_format_t f, size_t samples) { int b = bytes_of(f); return b < 0 ? b : (ssize_t)(samples * (size_t)b); }
API const char* snd_pcm_format_name(const snd_pcm_format_t f) {
    switch ((int)f) {
        case SND_PCM_FORMAT_S8: return "S8";
        case SND_PCM_FORMAT_U8: return "U8";
        case SND_PCM_FORMAT_S16_LE: return "S16_LE";
        case SND_PCM_FORMAT_S24_LE: return "S24_LE";
        case SND_PCM_FORMAT_S32_LE: return "S32_LE";
        case SND_PCM_FORMAT_FLOAT_LE: return "FLOAT_LE";
        case SND_PCM_FORMAT_S24_3LE: return "S24_3LE";
        default: return NULL;
    }
}
API const char* snd_pcm_format_description(const snd_pcm_format_t f) { return snd_pcm_format_name(f); }
API int snd_pcm_format_set_silence(snd_pcm_format_t f, void* data, unsigned samples) {
    int b = bytes_of(f);
    if (b < 0) return b;
    memset(data, f == SND_PCM_FORMAT_U8 ? 0x80 : 0, (size_t)b * samples);
    return 0;
}
API const char* snd_pcm_state_name(const snd_pcm_state_t s) {
    static const char* const names[] = { "OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED", "SUSPENDED", "DISCONNECTED" };
    return (unsigned)s < 9 ? names[s] : NULL;
}

// ---- hw_params: what is still possible, made smaller by every set ----

static int sure(const snd_pcm_hw_params_t* p, int k) { return p->min[k] == p->max[k]; }
static int narrow(snd_pcm_hw_params_t* p, int k, unsigned long lo, unsigned long hi) {
    if (lo < p->min[k]) lo = p->min[k];
    if (hi > p->max[k]) hi = p->max[k];
    if (lo > hi) return -EINVAL;
    p->min[k] = lo;
    p->max[k] = hi;
    return 0;
}
static int near(snd_pcm_hw_params_t* p, int k, unsigned long* v, int* dir) {
    if (*v < p->min[k]) *v = p->min[k];
    if (*v > p->max[k]) *v = p->max[k];
    if (dir) *dir = 0;
    return narrow(p, k, *v, *v);
}
static unsigned long rate_of(const snd_pcm_hw_params_t* p) { return sure(p, RATE) ? p->min[RATE] : 48000 < p->max[RATE] ? 48000 : p->max[RATE]; }
static unsigned long in_us(const snd_pcm_hw_params_t* p, unsigned long frames) { return frames * 1000000 / rate_of(p); }
static unsigned long in_frames(const snd_pcm_hw_params_t* p, unsigned long us) {
    if (us > 10000000) us = 10000000;
    return (us * rate_of(p) + 500000) / 1000000;
}

API size_t snd_pcm_hw_params_sizeof(void) { return sizeof(snd_pcm_hw_params_t); }
API int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t** p) { *p = calloc(1, sizeof(**p)); return *p ? 0 : -ENOMEM; }
API void snd_pcm_hw_params_free(snd_pcm_hw_params_t* p) { free(p); }
API void snd_pcm_hw_params_copy(snd_pcm_hw_params_t* to, const snd_pcm_hw_params_t* from) { *to = *from; }
API int snd_pcm_hw_params_any(snd_pcm_t* pcm, snd_pcm_hw_params_t* p) {
    (void)pcm;
    memcpy(p->min, least, sizeof(least));
    memcpy(p->max, most, sizeof(most));
    p->format = p->access = -1;
    return 1;
}
API int snd_pcm_hw_params_current(snd_pcm_t* pcm, snd_pcm_hw_params_t* p) {
    if (pcm->state < SND_PCM_STATE_SETUP) return -EBADFD;
    *p = pcm->hw;
    return 0;
}

API int snd_pcm_hw_params_test_access(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, snd_pcm_access_t a) { (void)pcm; (void)p; return a == SND_PCM_ACCESS_RW_INTERLEAVED ? 0 : -EINVAL; }
API int snd_pcm_hw_params_set_access(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, snd_pcm_access_t a) { int r = snd_pcm_hw_params_test_access(pcm, p, a); if (!r) p->access = a; return r; }
API int snd_pcm_hw_params_get_access(const snd_pcm_hw_params_t* p, snd_pcm_access_t* a) { (void)p; *a = SND_PCM_ACCESS_RW_INTERLEAVED; return 0; }
API int snd_pcm_hw_params_test_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, snd_pcm_format_t f) { (void)pcm; return has_format(f) && (p->format < 0 || p->format == (int)f) ? 0 : -EINVAL; }
API int snd_pcm_hw_params_set_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, snd_pcm_format_t f) { int r = snd_pcm_hw_params_test_format(pcm, p, f); if (!r) p->format = f; return r; }
API int snd_pcm_hw_params_get_format(const snd_pcm_hw_params_t* p, snd_pcm_format_t* f) { if (p->format < 0) return -EINVAL; *f = (snd_pcm_format_t)p->format; return 0; }
API void snd_pcm_hw_params_get_format_mask(snd_pcm_hw_params_t* p, snd_pcm_format_mask_t* m) { m->bits = p->format < 0 ? formats : 1ull << p->format; }
API size_t snd_pcm_format_mask_sizeof(void) { return sizeof(snd_pcm_format_mask_t); }
API int snd_pcm_format_mask_malloc(snd_pcm_format_mask_t** m) { *m = calloc(1, sizeof(**m)); return *m ? 0 : -ENOMEM; }
API void snd_pcm_format_mask_free(snd_pcm_format_mask_t* m) { free(m); }
API int snd_pcm_format_mask_test(const snd_pcm_format_mask_t* m, snd_pcm_format_t f) { return (int)f >= 0 && (int)f < 64 && (m->bits >> f & 1); }
API int snd_pcm_hw_params_set_subformat(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, snd_pcm_subformat_t s) { (void)pcm; (void)p; return s == SND_PCM_SUBFORMAT_STD ? 0 : -EINVAL; }

// The same functions for the rate, the channels, and a period's and the buffer's frames.
#define VALUE(NAME, K, T)                                                                                                                      \
    API int snd_pcm_hw_params_test_##NAME NAME##_ARGS(T v) { (void)pcm; NAME##_DIR return v >= p->min[K] && v <= p->max[K] ? 0 : -EINVAL; }      \
    API int snd_pcm_hw_params_set_##NAME NAME##_ARGS(T v) { (void)pcm; NAME##_DIR return narrow(p, K, v, v); }
#define WITH_DIR(X) (snd_pcm_t* pcm, snd_pcm_hw_params_t* p, X, int dir)
#define NO_DIR(X) (snd_pcm_t* pcm, snd_pcm_hw_params_t* p, X)
#define rate_ARGS WITH_DIR
#define rate_DIR (void)dir;
#define period_size_ARGS WITH_DIR
#define period_size_DIR (void)dir;
#define channels_ARGS NO_DIR
#define channels_DIR
#define buffer_size_ARGS NO_DIR
#define buffer_size_DIR
VALUE(rate, RATE, unsigned)
VALUE(channels, CHANNELS, unsigned)
VALUE(period_size, PERIOD, snd_pcm_uframes_t)
VALUE(buffer_size, BUFFER, snd_pcm_uframes_t)

// ALSA's own *_min and *_max also tell the value that they came to.
#define WITH_DIR_LIMITS(NAME, K, T)                                                                                                                  \
    API int snd_pcm_hw_params_set_##NAME##_min(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v, int* dir) { (void)pcm; (void)dir; int r = narrow(p, K, *v, ~0ul); if (!r) *v = (T)p->min[K]; return r; } \
    API int snd_pcm_hw_params_set_##NAME##_max(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v, int* dir) { (void)pcm; (void)dir; int r = narrow(p, K, 0, *v); if (!r) *v = (T)p->max[K]; return r; }    \
    API int snd_pcm_hw_params_get_##NAME(const snd_pcm_hw_params_t* p, T* v, int* dir) { if (dir) *dir = 0; if (!sure(p, K)) return -EINVAL; *v = (T)p->min[K]; return 0; }                           \
    API int snd_pcm_hw_params_get_##NAME##_min(const snd_pcm_hw_params_t* p, T* v, int* dir) { if (dir) *dir = 0; *v = (T)p->min[K]; return 0; }      \
    API int snd_pcm_hw_params_get_##NAME##_max(const snd_pcm_hw_params_t* p, T* v, int* dir) { if (dir) *dir = 0; *v = (T)p->max[K]; return 0; }      \
    API int snd_pcm_hw_params_set_##NAME##_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v, int* dir) { (void)pcm; unsigned long x = *v; int r = near(p, K, &x, dir); *v = (T)x; return r; }
#define NO_DIR_LIMITS(NAME, K, T)                                                                                                                    \
    API int snd_pcm_hw_params_set_##NAME##_min(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v) { (void)pcm; int r = narrow(p, K, *v, ~0ul); if (!r) *v = (T)p->min[K]; return r; } \
    API int snd_pcm_hw_params_set_##NAME##_max(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v) { (void)pcm; int r = narrow(p, K, 0, *v); if (!r) *v = (T)p->max[K]; return r; }    \
    API int snd_pcm_hw_params_get_##NAME(const snd_pcm_hw_params_t* p, T* v) { if (!sure(p, K)) return -EINVAL; *v = (T)p->min[K]; return 0; }        \
    API int snd_pcm_hw_params_get_##NAME##_min(const snd_pcm_hw_params_t* p, T* v) { *v = (T)p->min[K]; return 0; }                                  \
    API int snd_pcm_hw_params_get_##NAME##_max(const snd_pcm_hw_params_t* p, T* v) { *v = (T)p->max[K]; return 0; }                                  \
    API int snd_pcm_hw_params_set_##NAME##_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, T* v) { (void)pcm; unsigned long x = *v; int r = near(p, K, &x, NULL); *v = (T)x; return r; }
WITH_DIR_LIMITS(rate, RATE, unsigned)
WITH_DIR_LIMITS(period_size, PERIOD, snd_pcm_uframes_t)
NO_DIR_LIMITS(channels, CHANNELS, unsigned)
NO_DIR_LIMITS(buffer_size, BUFFER, snd_pcm_uframes_t)

// Times are the frames at the chosen rate.
#define TIMES(NAME, K)                                                                                                                              \
    API int snd_pcm_hw_params_get_##NAME(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; if (!sure(p, K)) return -EINVAL; *v = (unsigned)in_us(p, p->min[K]); return 0; } \
    API int snd_pcm_hw_params_get_##NAME##_min(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; *v = (unsigned)in_us(p, p->min[K]); return 0; } \
    API int snd_pcm_hw_params_get_##NAME##_max(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; *v = (unsigned)in_us(p, p->max[K]); return 0; } \
    API int snd_pcm_hw_params_set_##NAME(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, unsigned v, int dir) { (void)pcm; (void)dir; unsigned long f = in_frames(p, v); return narrow(p, K, f, f); } \
    API int snd_pcm_hw_params_set_##NAME##_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, unsigned* v, int* dir) {                                       \
        (void)pcm; unsigned long f = in_frames(p, *v); int r = near(p, K, &f, dir); *v = (unsigned)in_us(p, f); return r; }
TIMES(period_time, PERIOD)
TIMES(buffer_time, BUFFER)

static unsigned long most_periods(const snd_pcm_hw_params_t* p) { return p->max[BUFFER] / p->min[PERIOD]; }
static unsigned long least_periods(const snd_pcm_hw_params_t* p) { unsigned long n = p->min[BUFFER] / p->max[PERIOD]; return n < 2 ? 2 : n; }
API int snd_pcm_hw_params_get_periods(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; if (!sure(p, PERIOD) || !sure(p, BUFFER)) return -EINVAL; *v = (unsigned)(p->min[BUFFER] / p->min[PERIOD]); return 0; }
API int snd_pcm_hw_params_get_periods_min(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; *v = (unsigned)least_periods(p); return 0; }
API int snd_pcm_hw_params_get_periods_max(const snd_pcm_hw_params_t* p, unsigned* v, int* dir) { if (dir) *dir = 0; *v = (unsigned)most_periods(p); return 0; }
// Makes the buffer fit the period, or the period the buffer when that one is chosen already.
API int snd_pcm_hw_params_set_periods_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, unsigned* v, int* dir) {
    (void)pcm;
    unsigned long n = *v < 2 ? 2 : *v;
    if (sure(p, BUFFER) && sure(p, PERIOD)) return snd_pcm_hw_params_get_periods(p, v, dir);
    unsigned long f = sure(p, BUFFER) ? p->min[BUFFER] / n : sure(p, PERIOD) ? p->min[PERIOD] * n : 1024;
    int r = near(p, sure(p, BUFFER) ? PERIOD : sure(p, PERIOD) ? BUFFER : PERIOD, &f, dir);
    if (!r && !sure(p, BUFFER)) { f = p->min[PERIOD] * n; r = near(p, BUFFER, &f, dir); }
    return r ? r : snd_pcm_hw_params_get_periods(p, v, dir);
}
API int snd_pcm_hw_params_set_periods(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, unsigned v, int dir) { (void)dir; return snd_pcm_hw_params_set_periods_near(pcm, p, &v, NULL); }
API int snd_pcm_hw_params_set_periods_integer(snd_pcm_t* pcm, snd_pcm_hw_params_t* p) { (void)pcm; (void)p; return 0; }
API int snd_pcm_hw_params_set_rate_resample(snd_pcm_t* pcm, snd_pcm_hw_params_t* p, unsigned v) { (void)pcm; (void)p; (void)v; return 0; }
API int snd_pcm_hw_params_can_pause(const snd_pcm_hw_params_t* p) { (void)p; return 0; }
API int snd_pcm_hw_params_can_resume(const snd_pcm_hw_params_t* p) { (void)p; return 0; }
API int snd_pcm_hw_params_can_mmap_sample_resolution(const snd_pcm_hw_params_t* p) { (void)p; return 0; }
API int snd_pcm_hw_params_is_double(const snd_pcm_hw_params_t* p) { (void)p; return 0; }
API int snd_pcm_hw_params_is_batch(const snd_pcm_hw_params_t* p) { (void)p; return 0; }
API int snd_pcm_hw_params_get_sbits(const snd_pcm_hw_params_t* p) { (void)p; return 16; }

static void sw_defaults(snd_pcm_t* pcm) {
    unsigned long boundary = pcm->hw.min[BUFFER];
    while (boundary < 1ul << 60) boundary *= 2;
    pcm->sw = (struct _snd_pcm_sw_params){ .avail_min = pcm->hw.min[PERIOD], .start = 1, .stop = pcm->hw.min[BUFFER], .boundary = boundary };
}
// What is still open is chosen, and the stream opened.
API int snd_pcm_hw_params(snd_pcm_t* pcm, snd_pcm_hw_params_t* p) {
    if (p->format < 0) p->format = SND_PCM_FORMAT_S16_LE;
    p->access = SND_PCM_ACCESS_RW_INTERLEAVED;
    unsigned long v = 48000;
    near(p, RATE, &v, NULL);
    v = 2;
    near(p, CHANNELS, &v, NULL);
    v = sure(p, PERIOD) ? p->min[PERIOD] * 4 : 4096;
    near(p, BUFFER, &v, NULL);
    unsigned long half = p->min[BUFFER] / 2;
    if (p->min[PERIOD] > half) p->min[PERIOD] = p->max[PERIOD] = half;
    v = p->min[BUFFER] / 4;
    near(p, PERIOD, &v, NULL);

    pthread_mutex_lock(&pcm->lock);
    k_close(pcm->handle);
    pcm->handle = 0;
    pcm->state = SND_PCM_STATE_OPEN;
    int64_t h = k_open((uint32_t)p->min[RATE], (uint32_t)p->min[CHANNELS]);
    if (h > 0) {
        pcm->handle = (uint32_t)h;
        pcm->hw = *p;
        sw_defaults(pcm);
        pcm->state = SND_PCM_STATE_PREPARED;
    }
    pthread_mutex_unlock(&pcm->lock);
    return h > 0 ? 0 : (int)h;
}
API int snd_pcm_hw_free(snd_pcm_t* pcm) {
    pthread_mutex_lock(&pcm->lock);
    k_close(pcm->handle);
    pcm->handle = 0;
    pcm->state = SND_PCM_STATE_OPEN;
    pthread_mutex_unlock(&pcm->lock);
    return 0;
}
API int snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format, snd_pcm_access_t access, unsigned channels, unsigned rate, int resample, unsigned latency) {
    (void)resample;
    snd_pcm_hw_params_t p;
    snd_pcm_hw_params_any(pcm, &p);
    int r = snd_pcm_hw_params_set_access(pcm, &p, access);
    if (!r) r = snd_pcm_hw_params_set_format(pcm, &p, format);
    if (!r) r = snd_pcm_hw_params_set_channels(pcm, &p, channels);
    if (!r) r = snd_pcm_hw_params_set_rate(pcm, &p, rate, 0);
    if (!r) r = snd_pcm_hw_params_set_buffer_time_near(pcm, &p, &latency, NULL);
    return r ? r : snd_pcm_hw_params(pcm, &p);
}
API int snd_pcm_get_params(snd_pcm_t* pcm, snd_pcm_uframes_t* buffer, snd_pcm_uframes_t* period) {
    if (!pcm->handle) return -EBADFD;
    *buffer = pcm->hw.min[BUFFER];
    *period = pcm->hw.min[PERIOD];
    return 0;
}

// ---- sw_params ----

API size_t snd_pcm_sw_params_sizeof(void) { return sizeof(snd_pcm_sw_params_t); }
API int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t** p) { *p = calloc(1, sizeof(**p)); return *p ? 0 : -ENOMEM; }
API void snd_pcm_sw_params_free(snd_pcm_sw_params_t* p) { free(p); }
API void snd_pcm_sw_params_copy(snd_pcm_sw_params_t* to, const snd_pcm_sw_params_t* from) { *to = *from; }
API int snd_pcm_sw_params_current(snd_pcm_t* pcm, snd_pcm_sw_params_t* p) { *p = pcm->sw; return 0; }
API int snd_pcm_sw_params(snd_pcm_t* pcm, snd_pcm_sw_params_t* p) {
    if (!pcm->handle) return -EBADFD;
    pcm->sw = *p;
    return 0;
}
#define SW(NAME, FIELD)                                                                                                                          \
    API int snd_pcm_sw_params_set_##NAME(snd_pcm_t* pcm, snd_pcm_sw_params_t* p, snd_pcm_uframes_t v) { (void)pcm; p->FIELD = v; return 0; }        \
    API int snd_pcm_sw_params_get_##NAME(const snd_pcm_sw_params_t* p, snd_pcm_uframes_t* v) { *v = p->FIELD; return 0; }
SW(avail_min, avail_min)
SW(start_threshold, start)
SW(stop_threshold, stop)
SW(silence_threshold, silence)
SW(silence_size, silence_size)
API int snd_pcm_sw_params_get_boundary(const snd_pcm_sw_params_t* p, snd_pcm_uframes_t* v) { *v = p->boundary; return 0; }

// ---- playing ----

API int snd_pcm_open(snd_pcm_t** out, const char* name, snd_pcm_stream_t way, int mode) {
    *out = NULL;
    if (way != SND_PCM_STREAM_PLAYBACK) return -ENOENT;
    int64_t h = k_open(48000, 2);               // is there anything that plays?
    if (h < 0) return (int)h;
    k_close((uint32_t)h);
    snd_pcm_t* pcm = calloc(1, sizeof(*pcm));
    if (!pcm) return -ENOMEM;
    pthread_mutex_init(&pcm->lock, NULL);
    pcm->nonblock = mode & 1;
    snprintf(pcm->name, sizeof(pcm->name), "%s", name ? name : "default");
    *out = pcm;
    return 0;
}
API int snd_pcm_close(snd_pcm_t* pcm) {
    k_close(pcm->handle);
    pthread_mutex_destroy(&pcm->lock);
    free(pcm);
    return 0;
}
API const char* snd_pcm_name(snd_pcm_t* pcm) { return pcm->name; }
API snd_pcm_type_t snd_pcm_type(snd_pcm_t* pcm) { (void)pcm; return SND_PCM_TYPE_HW; }
API snd_pcm_stream_t snd_pcm_stream(snd_pcm_t* pcm) { (void)pcm; return SND_PCM_STREAM_PLAYBACK; }
API snd_pcm_state_t snd_pcm_state(snd_pcm_t* pcm) { return pcm->state; }
API int snd_pcm_nonblock(snd_pcm_t* pcm, int on) { pcm->nonblock = on == 1; return 0; }

static long avail(snd_pcm_t* pcm) {
    if (!pcm->handle) return -EBADFD;
    unsigned long waiting = k_queued(pcm->handle), size = pcm->hw.min[BUFFER];
    return waiting >= size ? 0 : (long)(size - waiting);
}
API snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t* pcm) { return avail(pcm); }
API snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t* pcm) { return avail(pcm); }
API int snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* frames) { if (!pcm->handle) return -EBADFD; *frames = (long)k_queued(pcm->handle); return 0; }
API int snd_pcm_avail_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* a, snd_pcm_sframes_t* d) { *a = avail(pcm); if (*a < 0) return (int)*a; return snd_pcm_delay(pcm, d); }
API int snd_pcm_hwsync(snd_pcm_t* pcm) { return pcm->handle ? 0 : -EBADFD; }

static int restart(snd_pcm_t* pcm) {            // throws away what waits
    k_close(pcm->handle);
    pcm->handle = 0;
    int64_t h = k_open((uint32_t)pcm->hw.min[RATE], (uint32_t)pcm->hw.min[CHANNELS]);
    if (h < 0) { pcm->state = SND_PCM_STATE_OPEN; return (int)h; }
    pcm->handle = (uint32_t)h;
    return 0;
}
API int snd_pcm_drop(snd_pcm_t* pcm) {
    pthread_mutex_lock(&pcm->lock);
    int r = pcm->handle ? restart(pcm) : -EBADFD;
    if (!r) pcm->state = SND_PCM_STATE_SETUP;
    pthread_mutex_unlock(&pcm->lock);
    return r;
}
API int snd_pcm_prepare(snd_pcm_t* pcm) { if (!pcm->handle) return -EBADFD; pcm->state = SND_PCM_STATE_PREPARED; return 0; }
API int snd_pcm_reset(snd_pcm_t* pcm) {
    pthread_mutex_lock(&pcm->lock);
    int r = pcm->handle ? restart(pcm) : -EBADFD;
    pthread_mutex_unlock(&pcm->lock);
    return r;
}
API int snd_pcm_start(snd_pcm_t* pcm) { if (pcm->state != SND_PCM_STATE_PREPARED) return -EBADFD; pcm->state = SND_PCM_STATE_RUNNING; return 0; }
API int snd_pcm_resume(snd_pcm_t* pcm) { (void)pcm; return -ENOSYS; }
API int snd_pcm_pause(snd_pcm_t* pcm, int on) { (void)pcm; (void)on; return -ENOSYS; }
API int snd_pcm_recover(snd_pcm_t* pcm, int err, int silent) { (void)silent; return err == -EPIPE || err == -ESTRPIPE ? snd_pcm_prepare(pcm) : err == -EINTR ? 0 : err; }

static void wait_frames(snd_pcm_t* pcm, unsigned long frames) {
    unsigned long us = frames * 1000000 / pcm->hw.min[RATE];
    nap(us < 1000 ? 1000 : us > 10000 ? 10000 : us);
}
API int snd_pcm_drain(snd_pcm_t* pcm) {
    if (!pcm->handle) return -EBADFD;
    if (pcm->nonblock && k_queued(pcm->handle)) return -EAGAIN;
    unsigned long left, before = ~0ul;
    for (int still = 0; (left = k_queued(pcm->handle)) != 0 && still < 100; still = left < before ? 0 : still + 1, before = left) wait_frames(pcm, left);
    pcm->state = SND_PCM_STATE_SETUP;
    return 0;
}
API int snd_pcm_wait(snd_pcm_t* pcm, int timeout) {
    unsigned long need = pcm->sw.avail_min ? pcm->sw.avail_min : 1;
    if (need > pcm->hw.min[BUFFER]) need = pcm->hw.min[BUFFER];
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int64_t end = t.tv_sec * 1000 + t.tv_nsec / 1000000 + timeout;
    for (;;) {
        long a = avail(pcm);
        if (a < 0) return (int)a;
        if ((unsigned long)a >= need) return 1;
        if (timeout >= 0) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            if (t.tv_sec * 1000 + t.tv_nsec / 1000000 >= end) return 0;
        }
        wait_frames(pcm, need - (unsigned long)a);
    }
}
API snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* pcm, const void* data, snd_pcm_uframes_t frames) {
    if (!pcm->handle || pcm->state < SND_PCM_STATE_PREPARED) return -EBADFD;
    size_t channels = pcm->hw.min[CHANNELS], frame = channels * (size_t)bytes_of(pcm->hw.format);
    int16_t part[2048];
    snd_pcm_uframes_t done = 0;
    while (done < frames) {
        long room = avail(pcm);
        if (room < 0) return done ? (long)done : room;
        size_t n = frames - done;
        if (n > (size_t)room) n = (size_t)room;
        if (n > sizeof(part) / 2 / channels) n = sizeof(part) / 2 / channels;
        int64_t took = 0;
        if (n) {
            to_s16(pcm->hw.format, (const char*)data + done * frame, part, n * channels);
            if (channels > 2) to_stereo(part, n, channels);
            pthread_mutex_lock(&pcm->lock);
            syscall_audio_stream_t r = { .handle = pcm->handle, .frames = (uint32_t)n, .samples = part };
            took = stream(&r, SYS_AUDIO_STREAM_WRITE);
            pthread_mutex_unlock(&pcm->lock);
            if (took < 0 || took > (int64_t)n) return done ? (long)done : -EIO;
        }
        done += (snd_pcm_uframes_t)took;
        if (pcm->state == SND_PCM_STATE_PREPARED && k_queued(pcm->handle) >= pcm->sw.start) pcm->state = SND_PCM_STATE_RUNNING;
        if (took) continue;
        if (pcm->nonblock) return done ? (long)done : -EAGAIN;
        unsigned long want = frames - done, step = pcm->hw.min[PERIOD];
        wait_frames(pcm, want < step ? want : step);
    }
    return (long)done;
}
API snd_pcm_sframes_t snd_pcm_writen(snd_pcm_t* pcm, void** data, snd_pcm_uframes_t n) { (void)pcm; (void)data; (void)n; return -EINVAL; }
API snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t* pcm, void* data, snd_pcm_uframes_t n) { (void)pcm; (void)data; (void)n; return -EINVAL; }
API snd_pcm_sframes_t snd_pcm_readn(snd_pcm_t* pcm, void** data, snd_pcm_uframes_t n) { (void)pcm; (void)data; (void)n; return -EINVAL; }
API int snd_pcm_mmap_begin(snd_pcm_t* pcm, const snd_pcm_channel_area_t** a, snd_pcm_uframes_t* o, snd_pcm_uframes_t* n) { (void)pcm; (void)a; (void)o; (void)n; return -EINVAL; }
API snd_pcm_sframes_t snd_pcm_mmap_commit(snd_pcm_t* pcm, snd_pcm_uframes_t o, snd_pcm_uframes_t n) { (void)pcm; (void)o; (void)n; return -EINVAL; }
API snd_pcm_sframes_t snd_pcm_bytes_to_frames(snd_pcm_t* pcm, ssize_t n) { int b = bytes_of(pcm->hw.format); return pcm->handle ? n / (b * (long)pcm->hw.min[CHANNELS]) : -EBADFD; }
API ssize_t snd_pcm_frames_to_bytes(snd_pcm_t* pcm, snd_pcm_sframes_t n) { int b = bytes_of(pcm->hw.format); return pcm->handle ? n * b * (long)pcm->hw.min[CHANNELS] : -EBADFD; }

API size_t snd_pcm_status_sizeof(void) { return sizeof(snd_pcm_status_t); }
API int snd_pcm_status_malloc(snd_pcm_status_t** s) { *s = calloc(1, sizeof(**s)); return *s ? 0 : -ENOMEM; }
API void snd_pcm_status_free(snd_pcm_status_t* s) { free(s); }
API int snd_pcm_status(snd_pcm_t* pcm, snd_pcm_status_t* s) {
    long a = avail(pcm);
    s->state = pcm->state;
    s->avail = a < 0 ? 0 : (unsigned long)a;
    s->delay = pcm->handle ? (long)k_queued(pcm->handle) : 0;
    clock_gettime(CLOCK_MONOTONIC, &s->at);
    return 0;
}
API snd_pcm_state_t snd_pcm_status_get_state(const snd_pcm_status_t* s) { return (snd_pcm_state_t)s->state; }
API snd_pcm_uframes_t snd_pcm_status_get_avail(const snd_pcm_status_t* s) { return s->avail; }
API snd_pcm_sframes_t snd_pcm_status_get_delay(const snd_pcm_status_t* s) { return s->delay; }

// ---- the list of sound cards: one ----

static int there(void) {
    int64_t h = k_open(48000, 2);
    if (h > 0) k_close((uint32_t)h);
    return h != -ENOENT;
}
API int snd_card_next(int* card) { *card = *card < 0 && there() ? 0 : -1; return 0; }
API int snd_card_get_index(const char* name) { return name && (!strcmp(name, "0") || !strcmp(name, "MinimalOS")) ? 0 : -ENODEV; }
API int snd_card_get_name(int card, char** name) { if (card) return -ENODEV; *name = strdup("Minimal-OS"); return *name ? 0 : -ENOMEM; }
API int snd_card_get_longname(int card, char** name) { return snd_card_get_name(card, name); }
API int snd_card_load(int card) { return card == 0; }
API int snd_ctl_open(snd_ctl_t** c, const char* name, int mode) { (void)name; (void)mode; *c = there() ? calloc(1, sizeof(**c)) : NULL; return *c ? 0 : -ENOENT; }
API int snd_ctl_close(snd_ctl_t* c) { free(c); return 0; }
API size_t snd_ctl_card_info_sizeof(void) { return sizeof(snd_ctl_card_info_t); }
API int snd_ctl_card_info_malloc(snd_ctl_card_info_t** i) { *i = calloc(1, sizeof(**i)); return *i ? 0 : -ENOMEM; }
API void snd_ctl_card_info_free(snd_ctl_card_info_t* i) { free(i); }
API int snd_ctl_card_info(snd_ctl_t* c, snd_ctl_card_info_t* i) { (void)c; i->unused = 0; return 0; }
API int snd_ctl_card_info_get_card(const snd_ctl_card_info_t* i) { (void)i; return 0; }
API const char* snd_ctl_card_info_get_id(const snd_ctl_card_info_t* i) { (void)i; return "MinimalOS"; }
API const char* snd_ctl_card_info_get_name(const snd_ctl_card_info_t* i) { (void)i; return "Minimal-OS"; }
API int snd_ctl_pcm_next_device(snd_ctl_t* c, int* device) { (void)c; *device = *device < 0 ? 0 : -1; return 0; }
API int snd_ctl_pcm_info(snd_ctl_t* c, snd_pcm_info_t* i) { (void)c; return i->device || i->stream != SND_PCM_STREAM_PLAYBACK ? -ENOENT : 0; }
API size_t snd_pcm_info_sizeof(void) { return sizeof(snd_pcm_info_t); }
API int snd_pcm_info_malloc(snd_pcm_info_t** i) { *i = calloc(1, sizeof(**i)); return *i ? 0 : -ENOMEM; }
API void snd_pcm_info_free(snd_pcm_info_t* i) { free(i); }
API int snd_pcm_info(snd_pcm_t* pcm, snd_pcm_info_t* i) { (void)pcm; memset(i, 0, sizeof(*i)); return 0; }
API void snd_pcm_info_set_device(snd_pcm_info_t* i, unsigned v) { i->device = v; }
API void snd_pcm_info_set_subdevice(snd_pcm_info_t* i, unsigned v) { i->subdevice = v; }
API void snd_pcm_info_set_stream(snd_pcm_info_t* i, snd_pcm_stream_t v) { i->stream = v; }
API unsigned snd_pcm_info_get_device(const snd_pcm_info_t* i) { return i->device; }
API unsigned snd_pcm_info_get_subdevice(const snd_pcm_info_t* i) { return i->subdevice; }
API int snd_pcm_info_get_card(const snd_pcm_info_t* i) { return i->card; }
API const char* snd_pcm_info_get_id(const snd_pcm_info_t* i) { (void)i; return "default"; }
API const char* snd_pcm_info_get_name(const snd_pcm_info_t* i) { (void)i; return "Sound output"; }

// Names for a program's list of outputs: hints is a list that ends with NULL.
static char hint_default[] = "default";
API int snd_device_name_hint(int card, const char* kind, void*** hints) {
    (void)card;
    void** list = calloc(2, sizeof(*list));
    if (!list) return -ENOMEM;
    if (!strcmp(kind, "pcm") && there()) list[0] = hint_default;
    *hints = list;
    return 0;
}
API int snd_device_name_free_hint(void** hints) { free(hints); return 0; }
API char* snd_device_name_get_hint(const void* hint, const char* id) {
    (void)hint;
    const char* v = !strcmp(id, "NAME") ? "default" : !strcmp(id, "DESC") ? "Minimal-OS sound output" : !strcmp(id, "IOID") ? "Output" : NULL;
    return v ? strdup(v) : NULL;
}

// ---- the rest ----

API const char* snd_strerror(int err) { return strerror(err < 0 ? -err : err); }
API const char* snd_asoundlib_version(void) { return "1.2.11"; }
API int snd_config_update_free_global(void) { return 0; }
API int snd_lib_error_set_handler(snd_lib_error_handler_t handler) { (void)handler; return 0; }
API int snd_pcm_dump(snd_pcm_t* pcm, snd_output_t* out) { (void)pcm; (void)out; return 0; }
