/*
 * apu_ps4.c - Native PlayStation 4 libSceAudioOut backend for xboxrecomp APU.
 *
 * Implements the xa2_* contract (apu_xaudio2.h) directly on Orbis OS's
 * libSceAudioOut (48 kHz, 16-bit stereo, 256 samples per hardware period =
 * 5.333 ms, matching the Xbox MCPX APU EP period 1:1).
 *
 * Replaces OpenOrbis libSDL2.a audio on PS4 to eliminate SDL2 queue/resampler
 * distortion and thread-starvation robot glitches.
 */
#if defined(__ORBIS__) || defined(PS4)

#include "apu_xaudio2.h"
#include "../platform/ps4_host.h"
#include "../platform/xr_log.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* libSceAudioOut declared directly to avoid OpenOrbis header typedef clashes. */
extern int32_t sceAudioOutInit(void);
extern int32_t sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index,
                               uint32_t length, uint32_t sample_rate,
                               uint32_t param);
extern int32_t sceAudioOutClose(int32_t handle);
extern int32_t sceAudioOutOutput(int32_t handle, const void *buffer);
extern int32_t sceAudioOutSetVolume(int32_t handle, int32_t flag, int32_t *volume);
extern void *scePthreadSelf(void);
extern int32_t scePthreadSetprio(void *thread, int32_t prio);
extern int pthread_set_name_np(pthread_t thread, const char *name);

#define PS4_AUDIO_SYSTEM_USER      255
#define PS4_AUDIO_PORT_MAIN        0
#define PS4_AUDIO_FMT_S16_STEREO   1u
#define PS4_AUDIO_ALREADY_INIT     0x8026000Eu
#define PS4_AUDIO_SAMPLE_RATE      48000u
#define PS4_AUDIO_PERIOD_SAMPLES   256
#define PS4_AUDIO_NUM_BUFS         16
#define PS4_AUDIO_PREBUFFER_FRAMES 512
#define PS4_AUDIO_RING_FRAMES      16384  /* power of 2, ~341 ms */
#define PS4_AUDIO_RING_MASK        (PS4_AUDIO_RING_FRAMES - 1)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int16_t   g_ring[PS4_AUDIO_RING_FRAMES * 2];
static uint32_t  g_read_pos;
static uint32_t  g_write_pos;
static uint32_t  g_queued_frames;

static int32_t   g_port = -1;
static int       g_initialized;
static volatile int g_running;
static pthread_t g_thread;

static volatile float g_gain = 1.0f;
static float     g_gain_applied = 1.0f;
static uint64_t  g_samples_played;
static uint64_t  g_frames_written;
static unsigned  g_underruns;
static int       g_dry;

static void *ps4_audio_thread(void *arg)
{
    (void)arg;
    pthread_set_name_np(pthread_self(), "ps4-audio-out");
    /* Above default game threads (700) and pinned to L2 module B (core 4)
     * so Orbis OS keeps audio fed without contending with guest/nv2a-ack. */
    scePthreadSetprio(scePthreadSelf(), 600);
    {
        extern int scePthreadSetaffinity(void *thread, uint64_t mask);
        scePthreadSetaffinity(scePthreadSelf(), 1ULL << 4);
    }

    int16_t __attribute__((aligned(64))) raw[PS4_AUDIO_PERIOD_SAMPLES * 2];
    uint32_t out_cnt = 0;
    uint32_t loud_logs = 0;
    int primed = 0;

    while (__atomic_load_n(&g_running, __ATOMIC_RELAXED)) {
        uint32_t take = 0;

        pthread_mutex_lock(&g_mu);
        if (!primed && g_queued_frames >= PS4_AUDIO_PREBUFFER_FRAMES)
            primed = 1;
        if (primed && g_queued_frames >= PS4_AUDIO_PERIOD_SAMPLES) {
            take = PS4_AUDIO_PERIOD_SAMPLES;
            uint32_t first = PS4_AUDIO_RING_FRAMES - g_read_pos;
            if (first > take) first = take;
            memcpy(raw, &g_ring[g_read_pos * 2], first * 2 * sizeof(int16_t));
            if (take > first) {
                memcpy(&raw[first * 2], &g_ring[0],
                       (take - first) * 2 * sizeof(int16_t));
            }
            g_read_pos = (g_read_pos + take) & PS4_AUDIO_RING_MASK;
            g_queued_frames -= take;
        } else if (primed && g_queued_frames < PS4_AUDIO_PERIOD_SAMPLES) {
            /* Re-prime cleanly instead of playing half-period clicks */
            primed = 0;
        }
        pthread_mutex_unlock(&g_mu);

        if (take < PS4_AUDIO_PERIOD_SAMPLES) {
            memset(&raw[take * 2], 0,
                   (PS4_AUDIO_PERIOD_SAMPLES - take) * 2 * sizeof(int16_t));
            if (take == 0 && g_frames_written > 0 && !g_dry) {
                g_dry = 1;
                g_underruns++;
            }
        } else {
            g_dry = 0;
        }

        int32_t rc = sceAudioOutOutput(g_port, raw);
        if (rc < 0) {
            ps4_log("[PS4-AUDIO] sceAudioOutOutput failed: 0x%08X\n",
                    (unsigned)rc);
            __atomic_store_n(&g_running, 0, __ATOMIC_RELAXED);
            break;
        }
        out_cnt++;
        if (take == PS4_AUDIO_PERIOD_SAMPLES && loud_logs < 6 && (out_cnt % 100) == 0) {
            int max_abs = 0;
            int64_t sum_d = 0, sum_lr = 0;
            for (uint32_t i = 0; i < take; i++) {
                int l = raw[i * 2 + 0], r = raw[i * 2 + 1];
                int al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
                if (al > max_abs) max_abs = al;
                if (ar > max_abs) max_abs = ar;
                if (i > 0) {
                    int dl = l - raw[(i - 1) * 2 + 0];
                    sum_d += dl < 0 ? -dl : dl;
                }
                int dlr = l - r;
                sum_lr += dlr < 0 ? -dlr : dlr;
            }
            if (max_abs > 500) {
                loud_logs++;
                ps4_log("[PS4-AUDIO] w#%u pk=%d dL=%lld dLR=%lld s=[%d,%d %d,%d %d,%d %d,%d]\n",
                        out_cnt, max_abs,
                        (long long)(sum_d / (take - 1)),
                        (long long)(sum_lr / take),
                        raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
            }
        }
        __atomic_add_fetch(&g_samples_played, (uint64_t)take, __ATOMIC_RELAXED);
    }
    return NULL;
}

int xa2_probe_channels(void)
{
    return 2;
}

void xa2_request_channels(int title_channels)
{
    (void)title_channels;
}

int xa2_init(void)
{
    if (g_initialized) return 1;

    int32_t rc = sceAudioOutInit();
    if (rc < 0 && (uint32_t)rc != PS4_AUDIO_ALREADY_INIT) {
        fprintf(stderr, "[PS4-AUDIO] sceAudioOutInit failed: 0x%08X\n", (unsigned)rc);
        return 0;
    }

    g_port = sceAudioOutOpen(PS4_AUDIO_SYSTEM_USER, PS4_AUDIO_PORT_MAIN, 0,
                             PS4_AUDIO_PERIOD_SAMPLES, PS4_AUDIO_SAMPLE_RATE,
                             PS4_AUDIO_FMT_S16_STEREO);
    if (g_port < 0) {
        fprintf(stderr, "[PS4-AUDIO] sceAudioOutOpen failed: 0x%08X\n", (unsigned)g_port);
        g_port = -1;
        return 0;
    }

    int32_t vol[2] = { 32768, 32768 };
    sceAudioOutSetVolume(g_port, 0x3, vol);

    pthread_mutex_lock(&g_mu);
    g_read_pos = 0;
    g_write_pos = 0;
    g_queued_frames = 0;
    g_samples_played = 0;
    g_frames_written = 0;
    g_underruns = 0;
    g_dry = 1;
    g_gain_applied = g_gain;
    pthread_mutex_unlock(&g_mu);

    __atomic_store_n(&g_running, 1, __ATOMIC_RELEASE);
    if (pthread_create(&g_thread, NULL, ps4_audio_thread, NULL) != 0) {
        fprintf(stderr, "[PS4-AUDIO] pthread_create failed\n");
        __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
        sceAudioOutClose(g_port);
        g_port = -1;
        return 0;
    }

    g_initialized = 1;
    ps4_log("[PS4-AUDIO] Native libSceAudioOut ready (port=%d, 48000 Hz S16 stereo, %d samples/period)\n",
            g_port, PS4_AUDIO_PERIOD_SAMPLES);
    return 1;
}

int xa2_channels(void)
{
    return 2;
}

void xa2_shutdown(void)
{
    if (!g_initialized) return;
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
    pthread_join(g_thread, NULL);
    if (g_port >= 0) {
        sceAudioOutOutput(g_port, NULL);
        sceAudioOutClose(g_port);
        g_port = -1;
    }
    g_initialized = 0;
    fprintf(stderr, "[PS4-AUDIO] shut down (%llu periods, %u underruns)\n",
            (unsigned long long)g_frames_written, g_underruns);
}

int xa2_is_active(void)
{
    return g_initialized;
}

void xa2_set_gain(float gain)
{
    g_gain = gain < 0.0f ? 0.0f : gain > 1.0f ? 1.0f : gain;
}

int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    if (!g_initialized || !samples || num_samples <= 0) return 0;

    float target = g_gain;
    float from = g_gain_applied;
    int apply_gain = (target != 1.0f || from != 1.0f);

    pthread_mutex_lock(&g_mu);
    uint32_t free_space = PS4_AUDIO_RING_FRAMES - g_queued_frames;
    uint32_t n = (uint32_t)num_samples;
    if (n > free_space) {
        /* Drop oldest samples on overflow so latency stays bounded */
        uint32_t drop = n - free_space;
        if (drop > g_queued_frames) drop = g_queued_frames;
        g_read_pos = (g_read_pos + drop) & PS4_AUDIO_RING_MASK;
        g_queued_frames -= drop;
        if (n > PS4_AUDIO_RING_FRAMES) {
            samples += (n - PS4_AUDIO_RING_FRAMES) * 2;
            n = PS4_AUDIO_RING_FRAMES;
        }
    }

    if (!apply_gain) {
        uint32_t first = PS4_AUDIO_RING_FRAMES - g_write_pos;
        if (first > n) first = n;
        memcpy(&g_ring[g_write_pos * 2], samples, first * 2 * sizeof(int16_t));
        if (n > first) {
            memcpy(&g_ring[0], &samples[first * 2], (n - first) * 2 * sizeof(int16_t));
        }
        g_write_pos = (g_write_pos + n) & PS4_AUDIO_RING_MASK;
    } else {
        for (uint32_t i = 0; i < n; i++) {
            float g = from + (target - from) * (float)(i + 1) / (float)n;
            g_ring[g_write_pos * 2 + 0] = (int16_t)((float)samples[i * 2 + 0] * g);
            g_ring[g_write_pos * 2 + 1] = (int16_t)((float)samples[i * 2 + 1] * g);
            g_write_pos = (g_write_pos + 1) & PS4_AUDIO_RING_MASK;
        }
    }

    g_queued_frames += n;
    g_frames_written++;
    g_gain_applied = target;
    pthread_mutex_unlock(&g_mu);
    return 1;
}

int xa2_get_buffer_size(void)
{
    return PS4_AUDIO_PERIOD_SAMPLES;
}

int xa2_get_buffer_count(void)
{
    return PS4_AUDIO_NUM_BUFS;
}

int xa2_queued_samples(void)
{
    if (!g_initialized) return 0;
    pthread_mutex_lock(&g_mu);
    int q = (int)g_queued_frames;
    pthread_mutex_unlock(&g_mu);
    return q;
}

void xa2_expect_drain(void)
{
    g_dry = 1;
}

unsigned xa2_underruns(void)
{
    return g_underruns;
}

uint64_t xa2_samples_played(void)
{
    if (!g_initialized) return 0;
    return __atomic_load_n(&g_samples_played, __ATOMIC_RELAXED);
}

#endif /* __ORBIS__ || PS4 */
