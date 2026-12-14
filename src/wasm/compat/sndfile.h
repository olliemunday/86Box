/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Stand-in for libsndfile in builds without it (SNDFILE=OFF, the
 *          browser build): the calls cdrom_image.c makes, where opening a
 *          file always fails. CD images then load without their audio-file
 *          tracks (WAV/FLAC/... referenced from a cue sheet); data tracks
 *          and raw BIN audio tracks are unaffected.
 */
#ifndef EMU_COMPAT_SNDFILE_H
#define EMU_COMPAT_SNDFILE_H

#include <stdint.h>
#include <stddef.h>
#include <wchar.h>

typedef int64_t sf_count_t;
typedef struct SNDFILE_tag SNDFILE;

typedef struct SF_INFO {
    sf_count_t frames;
    int        samplerate;
    int        channels;
    int        format;
    int        sections;
    int        seekable;
} SF_INFO;

#define SFM_READ 0x10

static inline SNDFILE *
sf_open(const char *path, int mode, SF_INFO *info)
{
    (void) path;
    (void) mode;
    (void) info;
    return NULL;
}

static inline SNDFILE *
sf_wchar_open(const wchar_t *path, int mode, SF_INFO *info)
{
    (void) path;
    (void) mode;
    (void) info;
    return NULL;
}

static inline const char *
sf_strerror(SNDFILE *file)
{
    (void) file;
    return "built without libsndfile";
}

static inline sf_count_t
sf_seek(SNDFILE *file, sf_count_t frames, int whence)
{
    (void) file;
    (void) frames;
    (void) whence;
    return -1;
}

static inline sf_count_t
sf_readf_short(SNDFILE *file, short *ptr, sf_count_t frames)
{
    (void) file;
    (void) ptr;
    (void) frames;
    return 0;
}

static inline int
sf_close(SNDFILE *file)
{
    (void) file;
    return 0;
}

#endif
