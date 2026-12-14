/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend, browser host: host.h implemented against the
 *          `workerApi` object of the page's emulator worker
 *          (3d-web/src/vm/worker.ts). Everything here runs on the program's
 *          main thread, which is that worker's own thread: pthreads are
 *          other workers and have no workerApi.
 *
 *          Disks: every disk the page serves (workerApi.disks) appears as
 *          the file /disks/<name>, a filesystem node whose reads and writes
 *          go straight to the page's chunked disk. The hard disk code sees
 *          an ordinary raw image (86box.cfg: hdd_01_fn = disks/<name>.img).
 *
 *          Keyboard: the page sends 86Box scan codes (Set 1, extended keys
 *          as 0x1xx; 3d-web/src/vm/pc-keys.ts), passed to keyboard_input().
 *          Mouse: relative motion and two buttons, as for the Mac.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <emscripten.h>
#include <emscripten/threading.h>

#include <86box/keyboard.h>
#include <86box/mouse.h>

#include "host.h"

/* Disks: /disks/<name> for every disk the worker has, made at start-up; media
   the page inserts later (the library's floppies) get theirs on demand. The
   helper is kept on the worker's global scope (host86DiskNode) for that. */
EM_JS(void, host_js_mount_disks, (void), {
    var disks = workerApi.disks;
    /* /disks/<path> for disk `name` (path: its file name for 86Box, may hold
       folders, e.g. "m-<id>-0/GAME.IMG"); null if the worker has no such disk.
       An old node of that path is replaced: it reads through a disk id whose
       media may be closed by now. */
    self.host86DiskNode = function(name, path) {
        var id = disks.open(name);
        if (id < 0)
            return null;
        var size = disks.size(id);
        var parts = ('disks/' + path).split('/');
        var dir = '';
        for (var i = 0; i < parts.length - 1; i++) {
            dir += '/' + parts[i];
            try { FS.mkdir(dir); } catch (e) {}
        }
        var file = parts[parts.length - 1];
        try { FS.unlink(dir + '/' + file); } catch (e) {}
        var node = FS.createFile(dir, file, {}, true, true);
        Object.defineProperty(node, 'usedBytes', { get: function() { return size; } });
        /* HEAP8 for every read/write from a syscall; anything else through a copy. */
        function io(write, buffer, offset, length, position) {
            if (position >= size)
                return 0;
            length = Math.min(length, size - position);
            if (buffer.buffer === HEAPU8.buffer)
                return write ? disks.write(id, buffer.byteOffset + offset, position, length)
                             : disks.read(id, buffer.byteOffset + offset, position, length);
            var tmp = _malloc(length);
            var n;
            if (write) {
                HEAPU8.set(buffer.subarray(offset, offset + length), tmp);
                n = disks.write(id, tmp, position, length);
            } else {
                n = disks.read(id, tmp, position, length);
                buffer.set(HEAPU8.subarray(tmp, tmp + n), offset);
            }
            _free(tmp);
            return n;
        }
        /* Time spent in disk I/O (chunk fetches included), for --audio-debug. */
        function timed(write, buffer, offset, length, position) {
            var t0 = performance.now();
            var n = io(write, buffer, offset, length, position);
            workerApi.diskMs = (workerApi.diskMs || 0) + (performance.now() - t0);
            return n;
        }
        node.stream_ops = {
            read: function(stream, buffer, offset, length, position) { return timed(false, buffer, offset, length, position); },
            write: function(stream, buffer, offset, length, position) { return timed(true, buffer, offset, length, position); },
            llseek: function(stream, offset, whence) {
                var p = offset;
                if (whence === 1)
                    p += stream.position;
                else if (whence === 2)
                    p += size;
                if (p < 0)
                    throw new FS.ErrnoError(28);
                return p;
            },
            close: function(stream) { disks.flush(); }
        };
        return dir + '/' + file;
    };
    var names = disks.names ? disks.names() : [];
    try { FS.mkdir('/disks'); } catch (e) {}
    names.forEach(function(name) {
        try { self.host86DiskNode(name, name); } catch (e) { console.warn('86Box: no /disks node for ' + name + ': ' + e); }
    });
});

/* plat.h; the PS/2 mouse only reports motion while the host has captured the
   mouse. The page decides when input goes to the guest (its own capture), so
   for the emulator the mouse is always captured. */
extern int mouse_capture;

void
host_init(void)
{
    mouse_capture = 1;
    host_js_mount_disks();
}

/* Video: the page shows whole frames; we tell it which rows changed. */
EM_JS(void, host_js_video_open, (int w, int h), { workerApi.didOpenVideo(w, h); });

EM_JS(void, host_js_blit, (const uint8_t *p, int size, int top, int bottom, int w, int pitch), {
    workerApi.blit(p, size, { top: top, left: 0, bottom: bottom, right: w }, pitch);
});

static uint8_t *shown;
static int      shown_w;
static int      shown_h;

void
host_video_frame(const uint8_t *rgba, int w, int h)
{
    const size_t pitch = (size_t) w * 4;
    const size_t size  = pitch * h;

    if ((w != shown_w) || (h != shown_h)) {
        uint8_t *p = realloc(shown, size);
        if (!p)
            return;
        shown   = p;
        shown_w = w;
        shown_h = h;
        memcpy(shown, rgba, size);
        host_js_video_open(w, h);
        host_js_blit(shown, (int) size, 0, h, w, (int) pitch);
        return;
    }

    int top = 0;
    while ((top < h) && !memcmp(shown + top * pitch, rgba + top * pitch, pitch))
        top++;
    if (top == h)
        return;
    int bottom = h;
    while ((bottom > top) && !memcmp(shown + (bottom - 1) * pitch, rgba + (bottom - 1) * pitch, pitch))
        bottom--;
    memcpy(shown + top * pitch, rgba + top * pitch, (bottom - top) * pitch);
    host_js_blit(shown, (int) size, top, bottom, w, (int) pitch);
}

/* Input: the page fills the input buffer and hands it over with a lock word
   (3d-web/src/vm/host.ts writeInput, worker.ts acquireInputLock). */
EM_JS(int, host_js_input, (int *out), {
    if (!workerApi.acquireInputLock())
        return 0;
    var a = workerApi.InputBufferAddresses;
    var v = function(k) { return workerApi.getInputValue(a[k]); };
    var moved = v('mousePositionFlagAddr');
    HEAP32[(out >> 2) + 0] = moved ? v('mouseDeltaXAddr') : 0;
    HEAP32[(out >> 2) + 1] = moved ? v('mouseDeltaYAddr') : 0;
    HEAP32[(out >> 2) + 2] = v('mouseButtonStateAddr');
    HEAP32[(out >> 2) + 3] = v('mouseButton2StateAddr');
    var key = v('keyEventFlagAddr');
    HEAP32[(out >> 2) + 4] = key ? v('keyCodeAddr') : -1;
    HEAP32[(out >> 2) + 5] = key ? v('keyStateAddr') : 0;
    workerApi.releaseInputLock();
    return 1;
});

static void
set_button(int state, int mask)
{
    if (state < 0)
        return;
    const int b = mouse_get_buttons_ex();
    mouse_set_buttons_ex(state ? (b | mask) : (b & ~mask));
}

void
host_poll_input(void)
{
    int in[6];

    emscripten_current_thread_process_queued_calls(); /* see host_idle() */
    if (!host_js_input(in))
        return;
    if (in[0] || in[1])
        mouse_scale(in[0], in[1]);
    set_button(in[2], 1); /* left */
    set_button(in[3], 2); /* right */
    if ((in[4] > 0) && (in[4] < 0x200))
        keyboard_input(in[5] ? 1 : 0, (uint16_t) in[4]);
}

/* Returns early when the page hands over input. */
EM_JS(void, host_js_sleep, (uint32_t ms), { workerApi.sleep(ms / 1000); });

void
host_idle(uint32_t ms)
{
    /* Calls other threads proxied to this one (their file and console I/O)
       wait for it to look, and it never returns to the worker's event loop. */
    emscripten_current_thread_process_queued_calls();
    host_js_sleep(ms);
}

/* Sound: the page's ring buffer takes big-endian 16-bit samples
   (3d-web/src/vm/audio-worklet.ts reads them with DataView.getInt16). */
EM_JS(void, host_js_audio_open, (int rate), { workerApi.didOpenAudio(rate, 16, 2); });
EM_JS(void, host_js_audio_enqueue, (const void *p, int bytes), { workerApi.enqueueAudio(p, bytes); });
EM_JS(int, host_js_audio_queued, (void), { return workerApi.audioBufferSize(); });

void
host_audio_open(int rate)
{
    host_js_audio_open(rate);
}

void
host_audio_frames(const int16_t *frames, int count)
{
    static uint16_t *swapped;
    static int       swapped_frames;

    if (count <= 0)
        return;
    if (count > swapped_frames) {
        uint16_t *p = realloc(swapped, (size_t) count * 4);
        if (!p)
            return;
        swapped        = p;
        swapped_frames = count;
    }
    const uint16_t *in = (const uint16_t *) frames;
    for (int i = 0; i < count * 2; i++)
        swapped[i] = (uint16_t) ((in[i] << 8) | (in[i] >> 8));
    host_js_audio_enqueue(swapped, count * 4);
}

int
host_audio_queued(void)
{
    return host_js_audio_queued() / 4;
}

EM_JS(double, host_disk_ms, (void), { return workerApi.diskMs || 0; });

EM_JS(void, host_js_speed, (int percent), {
    if (workerApi.reportSpeed)
        workerApi.reportSpeed(percent);
});

void
host_speed(int percent)
{
    host_js_speed(percent);
}

/* Floppy swaps, from two places:
   - the old packed word the page writes (3d-web/src/vm/shared.ts
     packFloppyAction), taken once by workerApi.consumeFloppyAction(): bits
     0-15 disk index + 1 into workerApi.disks.names() (0 for eject), bits 16-23
     drive, bits 24-27 action (1 insert, 2 eject), bit 28 write-protected;
   - the media library's slots (3d-web/src/vm/worker-media.ts takeFloppy(),
     media word 26 + the media table): { action, drive, readOnly, name, path },
     the disk already in the worker's list; its /disks node is made here. Those
     are answered with workerApi.media.floppyDone() (out[2] = 1).
   The old word is read first. */
EM_JS(int, host_js_floppy_action, (int *out, char *path, int path_len), {
    HEAP32[(out >> 2) + 2] = 0;
    HEAPU8[path] = 0;
    var put = function(p) {
        var bytes = new TextEncoder().encode(p);
        if (bytes.length >= path_len)
            return false;
        HEAPU8.set(bytes, path);
        HEAPU8[path + bytes.length] = 0;
        return true;
    };
    var word = workerApi.consumeFloppyAction ? workerApi.consumeFloppyAction() : 0;
    if (word) {
        var action = (word >>> 24) & 0xf;
        var index  = (word & 0xffff) - 1;
        HEAP32[(out >> 2) + 0] = (word >>> 16) & 0xff;
        HEAP32[(out >> 2) + 1] = (word >>> 28) & 1;
        if (action === 1) {
            var names = workerApi.disks.names ? workerApi.disks.names() : [];
            if ((index < 0) || (index >= names.length))
                return 0;
            return put('/disks/' + names[index]) ? 1 : 0;
        }
        return (action === 2) ? 2 : 0;
    }
    var media = workerApi.media;
    var c = (media && media.takeFloppy) ? media.takeFloppy() : null;
    if (!c)
        return 0;
    HEAP32[(out >> 2) + 0] = c.drive;
    HEAP32[(out >> 2) + 1] = c.readOnly ? 1 : 0;
    HEAP32[(out >> 2) + 2] = 1;
    if (c.action === 1) {
        var p = null;
        try { p = self.host86DiskNode ? self.host86DiskNode(c.name, c.path) : null; } catch (e) { console.warn('86Box: ' + e); }
        if (!p || !put(p)) {
            /* Nothing to open: refused, and the drive keeps what it had. */
            media.floppyDone(c.drive, 1, -2);
            return 0;
        }
        return 1;
    }
    return 2;
});

static int floppy_from_media;

int
host_poll_floppy(int *drive, int *read_only, char *path, int path_len)
{
    int out[3];
    int action         = host_js_floppy_action(out, path, path_len);
    *drive             = out[0];
    *read_only         = out[1];
    floppy_from_media  = action ? out[2] : 0;
    return action;
}

EM_JS(void, host_js_floppy_done, (int drive, int action, int ok), {
    if (workerApi.media && workerApi.media.floppyDone)
        workerApi.media.floppyDone(drive, action, ok);
});

void
host_floppy_done(int drive, int action, int ok)
{
    if (floppy_from_media)
        host_js_floppy_done(drive, action, ok);
    floppy_from_media = 0;
}

EM_JS(void, host_js_floppy_status, (uint32_t status), {
    if (workerApi.floppyStatus)
        workerApi.floppyStatus(status >>> 0);
});

void
host_floppy_status(uint32_t status)
{
    host_js_floppy_status(status);
}

/* CD-ROM commands, from two places:
   - the page's tray word (3d-web/src/vm/shared.ts CdromTrayAction, the eject
     button and the Eject key), taken once by workerApi.consumeCdromTrayAction():
     1 eject button (open the tray), 2 close, for drive 0;
   - the media library's slot (3d-web/src/vm/worker-media.ts takeCdrom(), media
     word 26 + the media table): { action, drive, name, path }, the disc already
     in the worker's list; its /disks node is made here. Those are answered with
     workerApi.media.cdromDone() (out[1] = 1).
   The tray word is read first. */
EM_JS(int, host_js_cdrom_action, (int *out, char *path, int path_len), {
    HEAP32[(out >> 2) + 0] = 0;
    HEAP32[(out >> 2) + 1] = 0;
    HEAPU8[path] = 0;
    var tray = workerApi.consumeCdromTrayAction ? workerApi.consumeCdromTrayAction() : 0;
    if (tray === 1)
        return 2;
    if (tray === 2)
        return 3;
    var media = workerApi.media;
    var c = (media && media.takeCdrom) ? media.takeCdrom() : null;
    if (!c)
        return 0;
    HEAP32[(out >> 2) + 0] = c.drive;
    HEAP32[(out >> 2) + 1] = 1;
    if (c.action === 1) {
        var p = null;
        try { p = self.host86DiskNode ? self.host86DiskNode(c.name, c.path) : null; } catch (e) { console.warn('86Box: ' + e); }
        var bytes = p ? new TextEncoder().encode(p) : null;
        if (!bytes || (bytes.length >= path_len)) {
            /* Nothing to open: refused, and the drive keeps what it had. */
            media.cdromDone(c.drive, 1, -2);
            return 0;
        }
        HEAPU8.set(bytes, path);
        HEAPU8[path + bytes.length] = 0;
    }
    return c.action;
});

static int cdrom_from_media;

int
host_poll_cdrom(int *drive, char *path, int path_len)
{
    int out[2];
    int action       = host_js_cdrom_action(out, path, path_len);
    *drive           = out[0];
    cdrom_from_media = action ? out[1] : 0;
    return action;
}

EM_JS(void, host_js_cdrom_done, (int drive, int action, int ok), {
    if (workerApi.media && workerApi.media.cdromDone)
        workerApi.media.cdromDone(drive, action, ok);
});

void
host_cdrom_done(int drive, int action, int ok)
{
    if (cdrom_from_media)
        host_js_cdrom_done(drive, action, ok);
    cdrom_from_media = 0;
}

EM_JS(void, host_js_cdrom_status, (uint32_t status), {
    if (workerApi.cdromStatus)
        workerApi.cdromStatus(status >>> 0);
});

void
host_cdrom_status(uint32_t status)
{
    host_js_cdrom_status(status);
}
