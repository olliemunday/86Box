/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend, headless host: no screen, input or sound.
 *          Used natively, and in the browser build until a page drives it.
 *
 *          HOST_AUDIO_WAV=<file> (environment; in node, process.env) writes
 *          the sound output to a 16-bit stereo WAV file. It gets every
 *          frame, in emulated time: this host never reports a queue, so the
 *          mixer never drops or stretches (in bench mode too).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#    include <emscripten.h>
#endif

#include "host.h"

void
host_init(void)
{
}

void
host_video_frame(const uint8_t *rgba, int w, int h)
{
    (void) rgba;
    (void) w;
    (void) h;
}

void
host_poll_input(void)
{
}

void
host_idle(uint32_t ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long) (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static FILE    *wav;
static int      wav_rate;
static uint32_t wav_frames;
static uint32_t wav_frames_at_header;

#ifdef __EMSCRIPTEN__
EM_JS_DEPS(host_native_wav, "$stringToNewUTF8");
EM_JS(char *, host_native_wav_env, (void), {
    var v = (typeof process !== 'undefined' && process.env) ? process.env.HOST_AUDIO_WAV : undefined;
    return v ? stringToNewUTF8(v) : 0;
});
#endif

static void
wav_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

/* Writes the 44-byte header for the frames so far and returns to the end. */
static void
wav_header(void)
{
    uint8_t        h[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0\0\0\0\0\0\0\0\0\x04\0\x10\0data";
    const uint32_t bytes = wav_frames * 4;

    wav_put32(&h[4], 36 + bytes);
    wav_put32(&h[24], (uint32_t) wav_rate);
    wav_put32(&h[28], (uint32_t) wav_rate * 4);
    wav_put32(&h[40], bytes);
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, sizeof(h), wav);
    fseek(wav, 0, SEEK_END);
    fflush(wav);
    wav_frames_at_header = wav_frames;
}

static void
wav_close(void)
{
    if (wav) {
        wav_header();
        fclose(wav);
        wav = NULL;
    }
}

void
host_audio_open(int rate)
{
#ifdef __EMSCRIPTEN__
    char *path = host_native_wav_env();
#else
    const char *path = getenv("HOST_AUDIO_WAV");
#endif

    if (path && path[0] && !wav) {
        wav = fopen(path, "wb");
        if (wav) {
            wav_rate = rate;
            wav_header();
            atexit(wav_close);
        } else
            fprintf(stderr, "HOST_AUDIO_WAV: cannot write %s\n", path);
    }
#ifdef __EMSCRIPTEN__
    free(path);
#endif
}

void
host_audio_frames(const int16_t *frames, int count)
{
    if (!wav || (count <= 0))
        return;
    /* WAV samples are little-endian, as are this host's (arm64, x86, wasm). */
    fwrite(frames, 4, (size_t) count, wav);
    wav_frames += (uint32_t) count;
    /* Keep the header current about once a second, in case the run dies. */
    if ((wav_frames - wav_frames_at_header) >= (uint32_t) wav_rate)
        wav_header();
}

int
host_audio_queued(void)
{
    return -1;
}

void
host_speed(int percent)
{
    (void) percent;
}

double
host_disk_ms(void)
{
    return 0.0;
}

int
host_poll_floppy(int *drive, int *read_only, char *path, int path_len)
{
    (void) drive;
    (void) read_only;
    (void) path;
    (void) path_len;
    return 0;
}

void
host_floppy_status(uint32_t status)
{
    (void) status;
}

void
host_floppy_done(int drive, int action, int ok)
{
    (void) drive;
    (void) action;
    (void) ok;
}

int
host_poll_cdrom(int *drive, char *path, int path_len)
{
    (void) drive;
    (void) path;
    (void) path_len;
    return 0;
}

void
host_cdrom_done(int drive, int action, int ok)
{
    (void) drive;
    (void) action;
    (void) ok;
}

void
host_cdrom_status(uint32_t status)
{
    (void) status;
}
