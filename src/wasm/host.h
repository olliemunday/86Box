/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend: what the frontend needs from the program
 *          hosting it. The browser build implements this in host_js.c
 *          (it talks to the page's worker); the native headless build in
 *          host_native.c (it only logs). Every function is called on the
 *          emulation thread, which is also the thread that runs main().
 */
#ifndef WASM_HOST_H
#define WASM_HOST_H

#include <stdint.h>

/* Start-up, before the machine is created. */
void host_init(void);

/* A new frame: w x h pixels, RGBA, rows `w * 4` bytes apart. */
void host_video_frame(const uint8_t *rgba, int w, int h);

/* The host's input since the last call, delivered through keyboard_input()
   and mouse_*(). Called every pass of the run loop (every 1 ms or so). */
void host_poll_input(void);

/* Sleep up to `ms` while the guest has nothing to do; may return early
   when the host has input waiting. */
void host_idle(uint32_t ms);

/* Sound output: stereo 16-bit frames at `rate` Hz (wasm_sound.c: 48000,
   about 960 frames every 20 ms of emulated time). */
void host_audio_open(int rate);
void host_audio_frames(const int16_t *frames, int count);
/* Frames the host has queued but not played yet, or -1 if it can't tell
   (then the mixer hands over every frame, in emulated time). With a
   count, the mixer keeps the queue near 80 ms and drops above 200 ms. */
int host_audio_queued(void);

/* Once per emulated-or-real second: the speed in percent of real time. */
void host_speed(int percent);

/* Floppy swaps the host asked for while running. Returns 0 if none, 1 to
   insert (path is set to "/disks/<name>", NUL-terminated, at most path_len
   bytes; *read_only says whether to mount it write-protected) or 2 to eject.
   *drive is the drive number (0 = A:). Called every pass of the run loop. */
int host_poll_floppy(int *drive, int *read_only, char *path, int path_len);

/* The swap host_poll_floppy() handed out is done: ok is 1 (for an insert:
   the disk is in), 0 (the image was refused; the drive is empty now) or -1
   (no such drive; nothing changed). Called in the same pass. */
void host_floppy_done(int drive, int action, int ok);

/* The floppy drives' state changed: for drive i, bit 2i is the motor (LED)
   and bit 2i+1 whether a disk is in. Called only when the value changes. */
void host_floppy_status(uint32_t status);

/* CD-ROM swaps the host asked for while running. Returns 0 if none, 1 to
   insert (path is set to "/disks/<name>" as for a floppy; the tray closes on
   the disc), 2 to open the tray (the eject button: the disc comes out unless
   the guest locked it) or 3 to close the tray (empty). *drive is the CD-ROM
   drive number (0 = cdrom_01). Called every pass of the run loop. */
int host_poll_cdrom(int *drive, char *path, int path_len);

/* The command host_poll_cdrom() handed out is done: ok is 1 (for an insert:
   the disc is in), 0 (the image was refused; the drive is empty now), -1 (no
   such drive; nothing changed) or -3 (the guest locked the disc in with
   PREVENT MEDIUM REMOVAL; nothing changed). Called in the same pass. */
void host_cdrom_done(int drive, int action, int ok);

/* The CD-ROM drives' state changed: for drive i, byte i holds bit 0 disc in,
   bit 2 tray open, bit 3 locked by the guest (bit 1, busy, is unused). The
   bits are the page's MediaStatus (3d-web/src/vm/shared.ts). A guest eject
   shows as the disc going out with the tray open. Called only on a change. */
void host_cdrom_status(uint32_t status);

/* Milliseconds spent in disk I/O so far (0 if the host doesn't count), for --audio-debug. */
double host_disk_ms(void);

#endif
