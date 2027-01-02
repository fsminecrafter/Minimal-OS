// A Linux program with sound: ALSA, as games and OpenAL use it (docs/linux-programs.md).
// Two threads play a second each at the same time: 440 Hz (float, 44100 Hz, the centre of 5.1 surround) and
// 1000 Hz (16-bit, 22050 Hz, mono). tools/debug/ci_linux.py listens to what comes out.
// gcc -O2 sndtest.c -o sndtest libasound.so.2 -lm -lpthread
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
int snd_pcm_open(snd_pcm_t**, const char*, int, int);
int snd_pcm_close(snd_pcm_t*);
int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t**);
void snd_pcm_hw_params_free(snd_pcm_hw_params_t*);
int snd_pcm_hw_params_any(snd_pcm_t*, snd_pcm_hw_params_t*);
int snd_pcm_hw_params_set_access(snd_pcm_t*, snd_pcm_hw_params_t*, int);
int snd_pcm_hw_params_set_format(snd_pcm_t*, snd_pcm_hw_params_t*, int);
int snd_pcm_hw_params_set_channels_near(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned*);
int snd_pcm_hw_params_set_rate_near(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned*, int*);
int snd_pcm_hw_params_set_period_size_near(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned long*, int*);
int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t*, snd_pcm_hw_params_t*, unsigned long*);
int snd_pcm_hw_params(snd_pcm_t*, snd_pcm_hw_params_t*);
int snd_pcm_state(snd_pcm_t*);
int snd_pcm_wait(snd_pcm_t*, int);
int snd_pcm_drain(snd_pcm_t*);
int snd_pcm_nonblock(snd_pcm_t*, int);
long snd_pcm_avail_update(snd_pcm_t*);
long snd_pcm_writei(snd_pcm_t*, const void*, unsigned long);
const char* snd_strerror(int);

#define CHECK(x) do { if (!(x)) { printf("FAIL sndtest line %d: %s\n", __LINE__, #x); return (void*)1; } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static snd_pcm_t* output[2];

static void* prepare(int second) {
    unsigned rate = second ? 22050 : 44100, channels = second ? 1 : 6;
    snd_pcm_t* pcm = output[second];
    snd_pcm_hw_params_t* hw;
    CHECK(snd_pcm_hw_params_malloc(&hw) == 0);
    CHECK(snd_pcm_hw_params_any(pcm, hw) >= 0);
    CHECK(snd_pcm_hw_params_set_access(pcm, hw, 0) < 0);            // mmap: not here
    CHECK(snd_pcm_hw_params_set_access(pcm, hw, 3) == 0);
    CHECK(snd_pcm_hw_params_set_format(pcm, hw, second ? 2 : 14) == 0);
    unsigned long period = 512, buffer = 2048;
    CHECK(snd_pcm_hw_params_set_channels_near(pcm, hw, &channels) == 0);
    CHECK(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL) == 0);
    CHECK(snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL) == 0);
    CHECK(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer) == 0);
    CHECK(channels == (second ? 1 : 6) && rate == (second ? 22050 : 44100) && period == 512 && buffer == 2048);
    CHECK(snd_pcm_hw_params(pcm, hw) == 0);
    snd_pcm_hw_params_free(hw);
    CHECK(snd_pcm_state(pcm) == 2 && snd_pcm_avail_update(pcm) == 2048);
    return NULL;
}

// Opened by one thread and played by another, as OpenAL does it.
static void* play(void* arg) {
    int second = arg != NULL;
    unsigned rate = second ? 22050 : 44100;
    snd_pcm_t* pcm = output[second];
    double began = now();
    union { float f[512 * 6]; int16_t s[512]; } part;
    for (unsigned at = 0; at < rate; at += 512) {
        for (unsigned i = 0; i < 512; i++) {
            double v = 0.3 * sin(2 * M_PI * (second ? 1000 : 440) * (at + i) / rate);
            if (second) part.s[i] = (int16_t)(v * 32767);
            else for (int c = 0; c < 6; c++) part.f[i * 6 + (unsigned)c] = c == 4 ? (float)(v * 1.4142) : 0;
        }
        if (second) {                                               // as OpenAL: waits, then writes
            int w;
            while ((w = snd_pcm_wait(pcm, 1000)) == 0) {}
            CHECK(w == 1 && snd_pcm_avail_update(pcm) >= 512);
        }
        CHECK(snd_pcm_writei(pcm, &part, 512) == 512);              // the other one waits in here
    }
    CHECK(snd_pcm_state(pcm) == 3);
    CHECK(snd_pcm_drain(pcm) == 0);
    double took = now() - began;
    printf("sndtest: %u Hz played in %.2f s\n", rate, took);
    CHECK(took > 0.8 && took < 3);
    CHECK(snd_pcm_close(pcm) == 0);
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    pthread_t t;
    void *a, *b;
    for (int i = 0; i < 2; i++) {
        int r = snd_pcm_open(&output[i], "default", 0, 0);
        if (r < 0) { printf("FAIL sndtest: open: %s\n", snd_strerror(r)); return 1; }
        if (prepare(i)) return 1;
    }
    if (pthread_create(&t, NULL, play, (void*)1)) return 1;
    a = play(NULL);
    pthread_join(t, &b);
    printf(a || b ? "SNDTEST FAIL\n" : "SNDTEST PASS\n");
    return a || b;
}
