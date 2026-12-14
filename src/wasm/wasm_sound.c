/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend: the sound output the core calls (in place of
 *          sound/openal.c). It mixes the core's streams into one stereo
 *          int16 stream at OUT_RATE and hands it to host_audio_frames().
 *
 *          Streams (src index, rate, block, thread that delivers it):
 *            I_NORMAL  sound_sample_rate  20 ms    CPU (sound_poll timer)
 *            I_MUSIC   49716 (OPL)        27.8 ms  CPU (music_poll timer)
 *            I_WT      44100              22.2 ms  CPU (wavetable_poll timer)
 *            I_YM2151  55930              14.3 ms  CPU (ym2151_poll timer)
 *            I_CD      44100              100 ms   CD thread, woken by a CPU timer
 *            I_FDD     sound_sample_rate  20 ms    FDD audio thread, wall-clock paced
 *            I_HDD     sound_sample_rate  20 ms    HDD audio thread, wall-clock paced
 *            I_MIDI    midi_freq          varies   synth thread (FluidSynth, MT-32, ...)
 *          Blocks are float (value / 32768) or int16 (sound_is_float),
 *          interleaved stereo; `size` counts values.
 *
 *          Every stream goes into its own lock-free ring (one producer, one
 *          consumer). The mix runs when a main (I_NORMAL) block arrives, on
 *          the CPU thread, which is the program's main thread, so the host
 *          call happens there too. Each mix covers the main block's span of
 *          emulated time: every stream is read with a windowed-sinc
 *          resampler at its own rate from a read position that trails its
 *          newest data by a fixed delay. The CPU-timer streams start
 *          together, so with the same delay they stay sample-aligned. A
 *          stream that runs dry (a disabled timer, a late thread) goes
 *          silent and resumes where it stopped once it has `target` frames
 *          again; one that runs too far ahead skips forward.
 *
 *          Host queue (host_audio_queued(), in frames at OUT_RATE): when the
 *          host reports it, a small rate correction (at most 0.5%) holds it
 *          near a target; above target + QUEUE_SLACK whole chunks are
 *          dropped, with a crossfade, until it is back at the target; when it
 *          is empty (at the start, or after an underrun) the next chunk fades
 *          in behind a silence pad that fills it to the target; when it looks
 *          set to run dry before the next chunk (the machine is slower than
 *          real time), the chunk ends with a short fade-out. A host that
 *          reports -1 (the native headless host) gets every frame, in
 *          emulated time.
 *
 *          The target adapts: QUEUE_TARGET (80 ms) when the machine keeps up,
 *          more when it has not. It starts at QUEUE_START (the boot is where
 *          the machine falls behind: disk fetches, the JIT compiling the
 *          drivers Windows loads just before its startup sound), each
 *          underrun adds QUEUE_GROW up to QUEUE_TOP, and after QUEUE_HOLD
 *          without one it shrinks slowly back to QUEUE_TARGET. A silent
 *          chunk moves the queue to the target at once, inaudibly: below it
 *          the chunk is padded with more silence, above it the chunk is
 *          dropped, so the cushion is full when sound starts after a slow
 *          stretch, and the latency comes down in the next pause.
 */
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/plat_unused.h>
#include <86box/midi.h>
#include <86box/sound.h>
#include "host.h"

#define OUT_RATE     48000
#define RING_BITS    15 /* 32768 frames per stream: 680 ms at 48 kHz */
#define RING_SIZE    (1 << RING_BITS)
#define RING_MASK    (RING_SIZE - 1)
#define RING_STRIDE  (RING_SIZE + TAPS)
#define TAPS         32 /* resampler taps, at -(HALF-1) .. HALF around the position */
#define HALF         (TAPS / 2)
#define PHASES       256 /* coefficient sets, interpolated linearly */
#define LAG_MS       30  /* delay of the CPU-timer streams: longer than their longest block (27.8 ms) */
#define MAX_CHUNK    4096
#define HOLD         64  /* frames held back from each chunk: crossfade over a dropped chunk, fade-out before an underrun */
#define FADE_IN      96  /* frames of fade-in after an underrun */
#define QUEUE_TARGET (OUT_RATE * 80 / 1000)  /* steady-state host queue */
#define QUEUE_START  (OUT_RATE * 240 / 1000) /* the target at power-on */
#define QUEUE_GROW   (OUT_RATE * 80 / 1000)  /* added to the target by each underrun ... */
#define QUEUE_TOP    (OUT_RATE * 320 / 1000) /* ... up to this */
#define QUEUE_HOLD   (OUT_RATE * 20)         /* frames without an underrun before the target shrinks */
#define QUEUE_SHRINK 250                     /* then by 1/250 of the time played (4 ms a second) */
#define QUEUE_SLACK  (OUT_RATE * 120 / 1000) /* chunks are dropped above target + slack */
#define QUEUE_MAX    (QUEUE_TARGET + QUEUE_SLACK)
#define RATE_ADJ_MAX 0.005

typedef struct {
    int    rate;
    float *coef; /* (PHASES + 1) x TAPS */
} filter_t;

typedef struct {
    /* Producer side (any thread). The ring holds RING_SIZE stereo frames,
       one array per channel (ring, ring + RING_STRIDE), each with a copy
       of its first TAPS frames past the end, so a window of TAPS frames is
       always contiguous. */
    float           *ring;
    _Atomic uint64_t w;      /* frames written, ever */
    _Atomic uint64_t nz_end; /* `w` just after the last non-silent frame */

    /* Consumer side (main thread). */
    int             rate;
    int64_t         ipos; /* read position: frame index ... */
    double          frac; /* ... plus a fraction in [0, 1) */
    int             starving;
    int             target_ms;
    int64_t         target; /* frames: resume level, and where a skip lands */
    int64_t         over;   /* frames: skip forward above this */
    const filter_t *flt;
} stream_t;

static stream_t   streams[I_MAX];
static filter_t   filters[8];
static int        n_filters;
static int        initialized;
static int        host_opened;

static float      acc[MAX_CHUNK * 2];
static int16_t    chunk[MAX_CHUNK * 2];
static int16_t    out[(MAX_CHUNK + QUEUE_TOP + 2 * HOLD) * 2];
static int16_t    tail[HOLD * 2];
static int        have_tail;
static int        xfade_next;
static double     out_acc;
static int        dropping;
static int        faded_out;    /* the last chunk ended in a fade-out */
static int        q_after = -1; /* the host's queue right after the last delivery */
static double     queue_avg;
static int        q_target = QUEUE_START; /* the host queue the mixer aims at, in frames */
static int64_t    q_stable;               /* frames delivered since the last underrun */
static int64_t    w_made, w_played;       /* this window: frames mixed, frames the host played */

/* Statistics, for the log at exit. */
static uint64_t   stat_chunks, stat_frames, stat_dropped, stat_underruns, stat_starved[I_MAX];

/* Per-second statistics for --audio-debug (wasm_sound_debug_second()). */
int               wasm_audio_debug;
static int        sec_q_min = 1 << 30, sec_q_max = -1, sec_underruns, sec_dropped, sec_fadeouts, sec_pad;
static int64_t    sec_q_sum, sec_q_n, sec_frames;

/* The delay each stream's read position keeps behind its newest data, when
   it is fed steadily: the CPU-timer streams share LAG_MS plus one main block
   (they are read when a main block arrives); the others get their block
   length plus slack for the thread's scheduling. */
static int
stream_target_ms(const int src)
{
    switch (src) {
        case I_CD:
            return 100 + 70;
        case I_FDD:
        case I_HDD:
            return 60;
        case I_MIDI:
            return (int) ((int64_t) midi_buf_size * 500 / (midi_freq > 0 ? midi_freq : 44100)) + 70;
        default:
            return LAG_MS + 20;
    }
}

static double
bessel_i0(const double x)
{
    double sum = 1.0;
    double term = 1.0;

    for (int k = 1; k < 40; k++) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
        if (term < sum * 1e-12)
            break;
    }
    return sum;
}

/* Kaiser-windowed sinc (beta 8, ~80 dB stopband) with its cutoff at 95% of
   the lower of the two Nyquist frequencies: flat to ~18 kHz for 44.1/48 kHz
   sources, images of 44.1 kHz content beyond 24.4 kHz. Each phase is
   normalised to unity DC gain. */
static const filter_t *
get_filter(const int rate)
{
    for (int i = 0; i < n_filters; i++)
        if (filters[i].rate == rate)
            return &filters[i];
    if (n_filters == (int) (sizeof(filters) / sizeof(filters[0])))
        return &filters[n_filters - 1];

    filter_t    *f    = &filters[n_filters];
    const double fc   = 0.5 * ((rate > OUT_RATE) ? ((double) OUT_RATE / rate) : 1.0) * 0.95;
    const double beta = 8.0;
    const double i0b  = bessel_i0(beta);

    f->coef = malloc(sizeof(float) * (PHASES + 1) * TAPS);
    if (!f->coef)
        return NULL;
    for (int p = 0; p <= PHASES; p++) {
        double h[TAPS];
        double sum = 0.0;
        for (int j = 0; j < TAPS; j++) {
            const double t = (double) (j - (HALF - 1)) - (double) p / PHASES;
            const double x = 2.0 * fc * t;
            const double s = (fabs(x) < 1e-12) ? 1.0 : sin(M_PI * x) / (M_PI * x);
            const double u = t / HALF;
            const double wnd = (fabs(u) >= 1.0) ? 0.0 : bessel_i0(beta * sqrt(1.0 - u * u)) / i0b;
            h[j] = 2.0 * fc * s * wnd;
            sum += h[j];
        }
        for (int j = 0; j < TAPS; j++)
            f->coef[p * TAPS + j] = (float) (h[j] / sum);
    }
    f->rate = rate;
    n_filters++;
    return f;
}

/* Any thread. */
static void
stream_push(stream_t *s, const void *buf, const int frames)
{
    float   *r  = s->ring;
    uint64_t w  = atomic_load_explicit(&s->w, memory_order_relaxed);
    int      nz = -1;

    if (!r || (frames <= 0) || (frames > RING_SIZE / 2))
        return;

    for (int i = 0; i < frames; i++) {
        float l;
        float rr;
        if (sound_is_float) {
            l  = ((const float *) buf)[i * 2];
            rr = ((const float *) buf)[i * 2 + 1];
        } else {
            l  = ((const int16_t *) buf)[i * 2] * (1.0f / 32768.0f);
            rr = ((const int16_t *) buf)[i * 2 + 1] * (1.0f / 32768.0f);
        }
        const uint32_t idx   = (uint32_t) (w + i) & RING_MASK;
        r[idx]               = l;
        r[RING_STRIDE + idx] = rr;
        if (idx < TAPS) {
            r[idx + RING_SIZE]               = l;
            r[RING_STRIDE + idx + RING_SIZE] = rr;
        }
        if ((l != 0.0f) || (rr != 0.0f))
            nz = i;
    }
    if (nz >= 0)
        atomic_store_explicit(&s->nz_end, w + nz + 1, memory_order_release);
    atomic_store_explicit(&s->w, w + frames, memory_order_release);
}

static void
stream_advance(stream_t *s, const int n, const double step)
{
    const double d  = s->frac + n * step;
    const double fl = floor(d);

    s->ipos += (int64_t) fl;
    s->frac = d - fl;
}

/* Main thread: adds `n` output frames of stream `src` to acc (or, when
   `silent`, only moves its read position along). */
static void
stream_mix(const int src, const int n, const double out_rate, const int silent)
{
    stream_t *s    = &streams[src];
    const int rate = sound_stream_rate(src);

    if (!s->ring || (rate <= 0))
        return;
    if ((rate != s->rate) || (stream_target_ms(src) != s->target_ms)) {
        s->rate      = rate;
        s->target_ms = stream_target_ms(src);
        s->target    = (int64_t) rate * s->target_ms / 1000;
        s->over      = s->target + (int64_t) rate * 150 / 1000;
        s->flt       = get_filter(rate);
        if (!s->flt)
            return;
    }

    const int64_t avail = (int64_t) atomic_load_explicit(&s->w, memory_order_acquire);

    if (s->starving) {
        if ((avail - s->ipos) < s->target)
            return;
        s->starving = 0;
    }
    if ((avail - s->ipos) > s->over) {
        s->ipos = avail - s->target;
        s->frac = 0.0;
    }

    const double  step = rate / out_rate;
    const int64_t iend = s->ipos + (int64_t) floor(s->frac + n * step);
    const int     full = (iend + HALF) < avail;

    if (full) {
        const int64_t nz = (int64_t) atomic_load_explicit(&s->nz_end, memory_order_acquire);
        if (silent || (nz <= s->ipos - (HALF - 1)) || ((iend + HALF) < 0)) {
            stream_advance(s, n, step);
            return;
        }
    }

    const float *r      = s->ring;
    float       *a      = acc;
    const int    bypass = (step == 1.0) && (s->frac == 0.0);

    for (int i = 0; i < n; i++) {
        if (!full && ((s->ipos + HALF) >= avail)) {
            /* Ran dry: silent from here; resume at this frame later. */
            s->starving = 1;
            stat_starved[src]++;
            return;
        }
        if (silent) {
            stream_advance(s, 1, step);
            continue;
        }
        if (bypass) {
            const uint32_t idx = (uint32_t) s->ipos & RING_MASK;
            a[i * 2] += r[idx];
            a[i * 2 + 1] += r[RING_STRIDE + idx];
            s->ipos++;
            continue;
        }

        const double fp = s->frac * PHASES; /* frac < 1, so ph < PHASES */
        const int    ph = (int) fp;
        const float  t  = (float) (fp - ph);
        const float *c0 = s->flt->coef + ph * TAPS;
        const float *c1 = c0 + TAPS;
        const float *pl = r + ((uint32_t) (s->ipos - (HALF - 1)) & RING_MASK);
        const float *pr = pl + RING_STRIDE;
        float        l  = 0.0f;
        float        rr = 0.0f;

        {
#ifdef __clang__
            /* Lets the compiler vectorise the sums (SSE, NEON, wasm SIMD). */
#    pragma clang fp reassociate(on)
#endif
            for (int j = 0; j < TAPS; j++) {
                const float c = c0[j] + t * (c1[j] - c0[j]);
                l += c * pl[j];
                rr += c * pr[j];
            }
        }
        a[i * 2] += l;
        a[i * 2 + 1] += rr;

        s->frac += step;
        const int adv = (int) s->frac;
        s->ipos += adv;
        s->frac -= adv;
    }
}

static void
fade(int16_t *buf, const int n, const int up)
{
    for (int i = 0; i < n; i++) {
        const float g = up ? (i + 0.5f) / n : (n - i - 0.5f) / n;
        buf[i * 2]     = (int16_t) lrintf(buf[i * 2] * g);
        buf[i * 2 + 1] = (int16_t) lrintf(buf[i * 2 + 1] * g);
    }
}

/* Hands a mixed chunk to the host. `q` is the host's queue (-1: unknown). */
static void
deliver(int16_t *buf, const int n, const int q)
{
    int count = 0;
    int quiet = 1; /* the chunk is digital silence */

    for (int i = 0; quiet && (i < n * 2); i++)
        quiet = (buf[i] == 0);

    if (q >= 0) {
        if (q > q_target + QUEUE_SLACK)
            dropping = 1;
        else if (q <= q_target)
            dropping = 0;
        if (quiet && !dropping && (q > q_target + n / 2)) {
            /* Silence while ahead: leave it out (the next chunk crossfades
               from the held tail as after a drop). */
            xfade_next = have_tail;
            q_after    = q;
            return;
        }
        if (dropping) {
            /* Far ahead of the host: drop chunks until the queue is back
               at the target. The tail held back from the last delivered
               chunk crossfades into the next one. */
            stat_dropped++;
            sec_dropped++;
            xfade_next = have_tail;
            q_after    = q;
            return;
        }
        if (q == 0) {
            /* Empty (start, or underrun): fill to the target with silence,
               and fade in, so the restart doesn't click. */
            if (q_after >= 0) {
                stat_underruns++;
                sec_underruns++;
                q_target = (q_target + QUEUE_GROW < QUEUE_TOP) ? q_target + QUEUE_GROW : QUEUE_TOP;
                q_stable = 0;
            }
            have_tail  = 0;
            xfade_next = 0;
            const int pad = q_target - n;
            if (pad > 0) {
                memset(out, 0, (size_t) pad * 2 * sizeof(int16_t));
                count = pad;
                sec_pad += pad;
            }
            fade(buf, (n < FADE_IN) ? n : FADE_IN, 1);
        } else if (faded_out)
            fade(buf, (n < HOLD) ? n : HOLD, 1); /* the predicted underrun didn't come */
    }

    if (n <= HOLD) {
        memcpy(&out[count * 2], buf, (size_t) n * 2 * sizeof(int16_t));
        count += n;
    } else {
        int from = 0;
        if (have_tail && xfade_next) {
            for (int i = 0; i < HOLD; i++) {
                const float g = (i + 0.5f) / HOLD;
                for (int c = 0; c < 2; c++)
                    out[(count + i) * 2 + c] = (int16_t) lrintf(tail[i * 2 + c] * (1.0f - g) + buf[i * 2 + c] * g);
            }
            count += HOLD;
            from = HOLD;
        } else if (have_tail) {
            memcpy(&out[count * 2], tail, sizeof(tail));
            count += HOLD;
        }
        memcpy(&out[count * 2], &buf[from * 2], (size_t) (n - HOLD - from) * 2 * sizeof(int16_t));
        count += n - HOLD - from;
        memcpy(tail, &buf[(n - HOLD) * 2], sizeof(tail));
        have_tail  = 1;
        xfade_next = 0;
    }

    /* Silence while behind: pad it to the target (count + HOLD: the held
       tail goes out with the next chunk). */
    if (quiet && (q > 0) && ((q + count + HOLD) < q_target)) {
        const int pad = q_target - (q + count + HOLD);
        memset(&out[count * 2], 0, (size_t) pad * 2 * sizeof(int16_t));
        count += pad;
        sec_pad += pad;
    }

    /* The machine is slower than real time (the host played 8% more than
       was mixed over half a second): treated like an underrun, which it
       would be without the silence pads or the cushion. */
    if ((q >= 0) && (q_after >= 0)) {
        const int played = q_after - q;
        w_made += n;
        if (played > 0)
            w_played += played;
        if (w_made >= OUT_RATE / 2) {
            if (w_played > w_made + w_made * 8 / 100) {
                q_target = (q_target + QUEUE_GROW < QUEUE_TOP) ? q_target + QUEUE_GROW : QUEUE_TOP;
                q_stable = 0;
            }
            w_made = w_played = 0;
        }
    }

    /* The target shrinks back once the machine has kept up for a while. */
    if (q >= 0) {
        q_stable += n;
        if ((q_stable > QUEUE_HOLD) && (q_target > QUEUE_TARGET)) {
            q_target -= (n + QUEUE_SHRINK - 1) / QUEUE_SHRINK;
            if (q_target < QUEUE_TARGET)
                q_target = QUEUE_TARGET;
        }
    }

    /* If the host will likely play all it has before the next chunk comes
       (it played more since the last chunk than it will hold now), send
       the held tail now, faded out, so the underrun starts from silence. */
    faded_out = 0;
    if ((q >= 0) && (q_after >= 0) && have_tail) {
        const int played = q_after - q;
        if ((played > 0) && ((q + count + HOLD) < (played + played / 4))) {
            memcpy(&out[count * 2], tail, sizeof(tail));
            fade(&out[count * 2], HOLD, 0);
            count += HOLD;
            have_tail = 0;
            faded_out = 1;
            sec_fadeouts++;
        }
    }
    if (q >= 0)
        q_after = q + count;

    if (count > 0) {
        host_audio_frames(out, count);
        sec_frames += count;
        stat_chunks++;
        stat_frames += count;
    }
}

/* Main thread, after each main block: mix the span it covers. */
static void
mix(const int main_frames, const int main_rate)
{
    double    adj = 0.0;
    const int q   = host_audio_queued();

    if (q >= 0) {
        if (q < sec_q_min)
            sec_q_min = q;
        if (q > sec_q_max)
            sec_q_max = q;
        sec_q_sum += q;
        sec_q_n++;
    }

    if (q >= 0) {
        /* Full correction when the queue is half the target off. */
        if (q == 0)
            queue_avg = q_target; /* deliver() refills it to that */
        else
            queue_avg += (q - queue_avg) * 0.1;
        adj = -RATE_ADJ_MAX * (queue_avg - q_target) / (QUEUE_TARGET / 2);
        if (adj > RATE_ADJ_MAX)
            adj = RATE_ADJ_MAX;
        else if (adj < -RATE_ADJ_MAX)
            adj = -RATE_ADJ_MAX;
    }

    const double out_rate = OUT_RATE * (1.0 + adj);
    out_acc += (double) main_frames * out_rate / main_rate;
    int n = (int) out_acc;
    out_acc -= n;
    if (n > MAX_CHUNK)
        n = MAX_CHUNK;
    if (n <= 0)
        return;

    const float gain = sound_muted ? 0.0f : (float) pow(10.0, (double) sound_gain / 20.0);
    const int   silent = (gain == 0.0f);

    memset(acc, 0, (size_t) n * 2 * sizeof(float));
    for (int src = 0; src < I_MAX; src++)
        stream_mix(src, n, out_rate, silent);

    if (silent)
        memset(chunk, 0, (size_t) n * 2 * sizeof(int16_t));
    else {
        const float k = gain * 32768.0f;
        for (int i = 0; i < n * 2; i++) {
            const float v = acc[i] * k;
            chunk[i]      = (v >= 32767.0f) ? 32767 : (v <= -32768.0f) ? -32768 : (int16_t) lrintf(v);
        }
    }

    deliver(chunk, n, q);
}

/* Once a wall-clock second with --audio-debug: the host queue (ms at
   OUT_RATE) when each chunk was mixed, and what deliver() did. */
void
wasm_sound_debug_second(const double t)
{
    if (!wasm_audio_debug)
        return;
    if (sec_q_n)
        printf("snd %6.1f: target %3d ms, q min %3d avg %3d max %3d ms | out %5d ms | underruns %d pad %d ms | dropped %d | fadeouts %d\n", t,
              q_target * 1000 / OUT_RATE, sec_q_min * 1000 / OUT_RATE, (int) (sec_q_sum / sec_q_n * 1000 / OUT_RATE), sec_q_max * 1000 / OUT_RATE,
              (int) (sec_frames * 1000 / OUT_RATE), sec_underruns, sec_pad * 1000 / OUT_RATE, sec_dropped, sec_fadeouts);
    fflush(stdout);
    sec_q_min = 1 << 30;
    sec_q_max = -1;
    sec_q_sum = sec_q_n = sec_frames = 0;
    sec_underruns = sec_dropped = sec_fadeouts = sec_pad = 0;
}

void
al_set_midi(const int freq, const int buf_size)
{
    midi_freq     = freq;
    midi_buf_size = buf_size;
}

static void
log_stats(void)
{
    static const char *names[I_MAX] = { "main", "music", "wt", "cd", "fdd", "hdd", "ym2151", "midi" };
    char               stalls[256];
    int                len = 0;

    if (!stat_chunks)
        return;
    stalls[0] = 0;
    for (int i = 0; i < I_MAX; i++)
        if (stat_starved[i] && (len < (int) sizeof(stalls) - 32))
            len += snprintf(&stalls[len], sizeof(stalls) - len, " %s %llu", names[i], (unsigned long long) stat_starved[i]);
    pclog("sound: %llu chunks, %llu frames at %d Hz (%.1f s), %llu dropped, %llu underruns; stream stalls:%s\n",
          (unsigned long long) stat_chunks, (unsigned long long) stat_frames, OUT_RATE,
          (double) stat_frames / OUT_RATE, (unsigned long long) stat_dropped,
          (unsigned long long) stat_underruns, len ? stalls : " none");
}

/* Called by sound_reset() (main thread) before the stream timers start. */
void
inital(void)
{
    if (!initialized) {
        for (int i = 0; i < I_MAX; i++) {
            streams[i].ring = calloc((size_t) RING_STRIDE * 2, sizeof(float));
            atomic_init(&streams[i].w, 0);
            atomic_init(&streams[i].nz_end, 0);
        }
        atexit(log_stats);
        initialized = 1;
    }
    if (!host_opened) {
        host_audio_open(OUT_RATE);
        host_opened = 1;
    }

    /* The CPU-timer streams restart now: put each read position its delay
       behind the stream's current end, so they stay aligned. */
    for (int i = 0; i < I_MAX; i++) {
        stream_t *s = &streams[i];
        s->rate      = 0;
        s->target_ms = 0;
        s->starving  = 0;
        s->frac      = 0.0;
        const int rate = sound_stream_rate(i);
        s->ipos = (int64_t) atomic_load(&s->w) - (int64_t) (rate > 0 ? rate : OUT_RATE) * stream_target_ms(i) / 1000;
    }
    out_acc = 0.0;
}

void
closeal(void)
{
}

void
givealbuffer_common(const void *buf, const uint8_t src, const int size)
{
    if (!initialized || (src >= I_MAX))
        return;

    stream_push(&streams[src], buf, size / 2);

    if (src == I_NORMAL)
        mix(size / 2, sound_sample_rate);
}

/* No sound input. */
int
al_capture_available(void)
{
    return 0;
}

void
al_capture_open(void)
{
}

void
al_capture_close(void)
{
}

int
al_capture_get_rate(void)
{
    return 0;
}

void
al_capture_start(void)
{
}

void
al_capture_stop(void)
{
}

void
al_capture_get_data(UNUSED(int16_t *buf), size_t *len)
{
    if (len)
        *len = 0;
}
