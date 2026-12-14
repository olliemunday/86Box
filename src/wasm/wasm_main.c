/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend: main() and the run loop.
 *
 *          There is no UI thread. main() starts the machine and then runs
 *          the CPU loop (runctl_run_loop()) itself, so the emulation thread
 *          is the program's main thread. In the browser that thread is the
 *          page's emulator worker, the only one that can call into the page
 *          (pthreads are separate workers), so every host call (host.h)
 *          happens on it, between passes of the loop.
 *
 *          Frames: the blit thread converts each frame to RGBA in a buffer
 *          of our own and releases the emulator's buffer at once; the run
 *          loop hands the newest frame to the host on its next pass.
 *
 *          Bench mode (--bench <emulated seconds>): runs unpaced, as fast as
 *          the host allows, and prints the speed of every emulated second,
 *          optionally saving the screen as PPM files (--bench-shots <dir>,
 *          --bench-shot-every <seconds>). It does the same natively and in
 *          the browser, so the two can be compared. --bench-text <file>
 *          writes the 80x25 text screen (characters at 0xb8000) there at
 *          the end, for tests that print their results.
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/plat.h>
#include <86box/runctl.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/ui.h>
#include <86box/version.h>
#include <86box/mem.h>
#include <86box/fdd.h>
#include <86box/cdrom.h>
#include "cpu.h"
#include "host.h"

#if defined(USE_DYNAREC) && defined(__wasm32__)
/* src/codegen/codegen_backend_wasm.c */
extern void codegen_backend_wasm_print_stats(void);
extern void codegen_backend_wasm_second_stats(void);
extern double   wasm_jit_flush_ms;
extern uint64_t wasm_jit_flush_funcs;
#endif

/* --audio-debug: per-second sound statistics (wasm_sound.c) and every gap of
   more than 20 ms between two passes of the run loop, with the time spent in
   JIT batch compiles and disk I/O during it. */
extern int  wasm_audio_debug;
extern void wasm_sound_debug_second(double t);

volatile int cpu_thread_run = 1;

/* Frontend globals the core reads. */
int fixed_size_x    = 640;
int fixed_size_y    = 480;
int mouse_capture   = 0;
int kbd_req_capture = 0;
int hide_status_bar = 1;
int hide_tool_bar   = 1;
int rctrl_is_lalt   = 0;
int update_icons    = 0;

static mutex_t *blit_mutex;

/* The newest frame, RGBA. */
static mutex_t   *front_mutex;
static uint8_t   *front;
static size_t     front_size;
static int        front_w;
static int        front_h;
static atomic_int front_seq;

/* Bench mode. */
static double      bench_seconds;
static const char *bench_shots;
static int         bench_shot_every = 5;
static const char *bench_text;

void
startblit(void)
{
    thread_wait_mutex(blit_mutex);
}

void
endblit(void)
{
    thread_release_mutex(blit_mutex);
}

/* On the blit thread: take a copy of the frame, then let the emulator draw
   the next one. 86Box pixels are 0x00RRGGBB. */
static void
frontend_blit(int x, int y, int w, int h, int monitor_index)
{
    if ((monitor_index == 0) && (x >= 0) && (y >= 0) && (w > 0) && (h > 0) && (w <= 2048) && (h <= 2048)) {
        const bitmap_t *src = monitors[0].target_buffer;
        const size_t    need = (size_t) w * h * 4;

        thread_wait_mutex(front_mutex);
        if (need > front_size) {
            uint8_t *p = realloc(front, need);
            if (p) {
                front      = p;
                front_size = need;
            }
        }
        if (need <= front_size) {
            uint8_t *dst = front;
            for (int row = 0; row < h; row++) {
                const uint32_t *line = &src->line[y + row][x];
                for (int col = 0; col < w; col++) {
                    const uint32_t v = line[col];
                    dst[0] = (uint8_t) (v >> 16);
                    dst[1] = (uint8_t) (v >> 8);
                    dst[2] = (uint8_t) v;
                    dst[3] = 0xff;
                    dst += 4;
                }
            }
            front_w = w;
            front_h = h;
            atomic_fetch_add(&front_seq, 1);
        }
        thread_release_mutex(front_mutex);
    }

    video_blit_complete_monitor(monitor_index);
}

static void
save_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    thread_wait_mutex(front_mutex);
    fprintf(f, "P6\n%d %d\n255\n", front_w, front_h);
    for (int i = 0; i < front_w * front_h; i++)
        fwrite(&front[i * 4], 1, 3, f);
    thread_release_mutex(front_mutex);
    fclose(f);
}

/* The characters of the 80x25 colour text screen, one line each, trailing
   blanks dropped */
static void
save_text(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    for (int row = 0; row < 25; row++) {
        char line[81];
        int  len = 0;
        for (int col = 0; col < 80; col++) {
            uint8_t c = mem_readb_phys(0xb8000 + (row * 80 + col) * 2);
            line[col] = ((c >= 0x20) && (c < 0x7f)) ? (char) c : '.';
            if (c != ' ')
                len = col + 1;
        }
        line[len] = 0;
        fprintf(f, "%s\n", line);
    }
    fclose(f);
}

static double
emulated_ms(void)
{
    return (double) tsc / cpu_s->rspeed * 1000.0;
}

/* Floppy swaps the page asked for, done as the Qt frontend's media menu does
   them (src/qt/qt_mediamenu.cpp floppyMount/floppyEject, without its status
   bar and config_save()). This runs between passes on the emulation thread,
   so the machine is not touching the drive meanwhile. Then the drives' motor
   and disk-in state goes back to the page when it changed. */
static void
frontend_floppy(void)
{
    static int64_t last_status = -1;
    char           path[512];
    int            drive     = 0;
    int            read_only = 0;
    const int      action    = host_poll_floppy(&drive, &read_only, path, sizeof(path));

    if (action && (drive >= 0) && (drive < FDD_NUM) && fdd_get_type(&drives[drive])) {
        fdd_drive_t *drv = &drives[drive];
        fdd_close(drv);
        if (action == 1) {
            drv->read_only = read_only ? 1 : 0;
            fdd_load(drv, path);
        }
        host_floppy_done(drive, action, (action == 1) ? !drv->empty : 1);
    } else if (action)
        host_floppy_done(drive, action, -1);

    uint32_t status = 0;
    for (int i = 0; i < FDD_NUM; i++) {
        if (!fdd_get_type(&drives[i]))
            continue;
        if (drives[i].motoron)
            status |= 1u << (i * 2);
        if (!drives[i].empty)
            status |= 2u << (i * 2);
    }
    if ((int64_t) status != last_status) {
        last_status = status;
        host_floppy_status(status);
    }
}

/* CD-ROM swaps the page asked for, done as the Qt frontend's media menu does
   them (src/qt/qt_mediamenu.cpp cdromMount/cdromEject, without its history and
   config_save()). The drive has a tray here: the page's eject opens it and the
   disc comes out, an insert closes it on the new disc, a close closes it empty.
   The guest's PREVENT MEDIUM REMOVAL refuses the page's eject or swap. The
   guest's own eject (START STOP UNIT, or a vendor eject command) opens the
   tray too, and its load closes it. 86Box would load the last disc again on a
   guest load (cdrom_reload, prev_image_path); the page has taken that disc out
   of the drive by then, so the path is forgotten at every eject. */
static int cd_tray_open[CDROM_NUM];
static int cd_had[CDROM_NUM];

static int
cd_present(int i)
{
    return cdrom[i].image_path[0] != 0;
}

static void
frontend_cdrom(void)
{
    static int64_t last_status = -1;
    char           path[512];
    int            drive  = 0;
    const int      action = host_poll_cdrom(&drive, path, sizeof(path));

    if (action && (drive >= 0) && (drive < CDROM_NUM) && (cdrom[drive].bus_type != CDROM_BUS_DISABLED)) {
        cdrom_t *dev = &cdrom[drive];
        int      ok  = 1;
        if ((action != 3) && cd_present(drive) && dev->prevent)
            ok = -3;
        else if (action == 1) {
            const int was_empty = cdrom_is_empty(drive);
            cdrom_exit(drive);
            memset(dev->image_path, 0, sizeof(dev->image_path));
            cdrom_load(dev, path, 1);
            /* Signal media change to the emulated machine; straight to UNIT
               ATTENTION if the drive was empty. */
            if (dev->insert) {
                dev->insert(dev->priv);
                if (was_empty)
                    dev->insert(dev->priv);
            }
            ok                  = cd_present(drive) && (dev->ops != NULL);
            cd_tray_open[drive] = 0;
        } else if (action == 2) {
            cdrom_eject(drive);
            cd_tray_open[drive] = 1;
        } else
            cd_tray_open[drive] = 0;
        dev->prev_image_path[0] = 0;
        cd_had[drive]           = cd_present(drive);
        host_cdrom_done(drive, action, ok);
    } else if (action)
        host_cdrom_done(drive, action, -1);

    uint32_t status = 0;
    for (int i = 0; i < CDROM_NUM; i++) {
        cdrom_t *dev = &cdrom[i];
        if (dev->bus_type == CDROM_BUS_DISABLED)
            continue;
        const int has = cd_present(i);
        if (cd_had[i] && !has) {
            /* The guest ejected it. */
            cd_tray_open[i]         = 1;
            dev->prev_image_path[0] = 0;
        } else if (!cd_had[i] && has)
            cd_tray_open[i] = 0;
        cd_had[i] = has;
        if (dev->tray_req) {
            cd_tray_open[i] = (dev->tray_req == 1);
            dev->tray_req   = 0;
        }
        uint32_t bits = (has ? 1u : 0u) | (cd_tray_open[i] ? 4u : 0u) | ((has && dev->prevent) ? 8u : 0u);
        if (i < 4)
            status |= bits << (i * 8);
    }
    if ((int64_t) status != last_status) {
        last_status = status;
        host_cdrom_status(status);
    }
}

/* Called by runctl_run_loop() after every pass. */
static void
frontend_pass(void)
{
    static int      last_seq = -1;
    static uint64_t last_onesec_ns;
    static uint64_t bench_start_ns, bench_last_ns;
    static double   bench_start_ms;
    static int      bench_second;

    if (wasm_audio_debug) {
        static uint64_t prev_ns, start_ns;
        static double   prev_disk, prev_jit;
        static uint64_t prev_funcs;
        const uint64_t  t    = plat_get_ns();
        const double    disk = host_disk_ms();
        double          jit  = 0.0;
        uint64_t        funcs = 0;
#if defined(USE_DYNAREC) && defined(__wasm32__)
        jit   = wasm_jit_flush_ms;
        funcs = wasm_jit_flush_funcs;
#endif
        if (!start_ns)
            start_ns = t;
        if (prev_ns && ((t - prev_ns) > 20000000ULL))
            printf("stall %5.1f ms at wall %6.2f s emu %6.2f s: jit flush %5.1f ms (%d blocks), disk %5.1f ms\n",
                   (t - prev_ns) / 1e6, (t - start_ns) / 1e9, emulated_ms() / 1000.0, jit - prev_jit, (int) (funcs - prev_funcs), disk - prev_disk);
        prev_ns    = t;
        prev_disk  = disk;
        prev_jit   = jit;
        prev_funcs = funcs;
    }

    const int seq = atomic_load(&front_seq);
    if (seq != last_seq) {
        last_seq = seq;
        thread_wait_mutex(front_mutex);
        if (front_w && front_h)
            host_video_frame(front, front_w, front_h);
        thread_release_mutex(front_mutex);
    }

    host_poll_input();
    frontend_floppy();
    frontend_cdrom();

    const uint64_t now = plat_get_ns();
    if (!last_onesec_ns)
        last_onesec_ns = now;
    if ((now - last_onesec_ns) >= 1000000000ULL) {
        last_onesec_ns += 1000000000ULL;
        pc_onesec();
        if (!bench_seconds)
            host_speed(runctl_speed());
        if (wasm_audio_debug) {
            printf("speed %d%% at emu %.2f s\n", runctl_speed(), emulated_ms() / 1000.0);
            wasm_sound_debug_second(emulated_ms() / 1000.0);
        }
    }

    if (bench_seconds) {
        const double ms = emulated_ms();
        if (!bench_start_ns) {
            bench_start_ns = bench_last_ns = now;
            bench_start_ms                 = ms;
        }
        if ((ms - bench_start_ms) >= (bench_second + 1) * 1000.0) {
            bench_second++;
            const double wall = (now - bench_last_ns) / 1e6;
            bench_last_ns     = now;
            printf("bench t=%5ds  step %8.1f ms  speed %5.0f%%  %dx%d\n", bench_second, wall, 1000.0 / wall * 100.0, front_w, front_h);
#if defined(USE_DYNAREC) && defined(__wasm32__)
            if (cpu_use_dynarec)
                codegen_backend_wasm_second_stats();
#endif
            fflush(stdout);
            if (bench_shots && ((bench_second % bench_shot_every) == 0)) {
                char path[1024];
                snprintf(path, sizeof(path), "%s/bench-%04d.ppm", bench_shots, bench_second);
                save_ppm(path);
            }
            if (bench_second >= bench_seconds) {
                const double total = (now - bench_start_ns) / 1e6;
                printf("bench TOTAL: %.0f emulated s in %.1f wall s = %.0f%% of real time\n",
                       bench_seconds, total / 1000.0, bench_seconds * 1000.0 / total * 100.0);
                if (bench_text)
                    save_text(bench_text);
#if defined(USE_DYNAREC) && defined(__wasm32__)
                if (cpu_use_dynarec)
                    codegen_backend_wasm_print_stats();
#endif
                fflush(stdout);
                cpu_thread_run = 0;
            }
        }
    }
}

/* Takes our own options out of argv; the rest go to pc_init(). */
static int
parse_frontend_args(int argc, char **argv)
{
    int out = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bench") && (i + 1 < argc))
            bench_seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--bench-shots") && (i + 1 < argc))
            bench_shots = argv[++i];
        else if (!strcmp(argv[i], "--bench-shot-every") && (i + 1 < argc))
            bench_shot_every = atoi(argv[++i]) > 0 ? atoi(argv[i]) : 5;
        else if (!strcmp(argv[i], "--bench-text") && (i + 1 < argc))
            bench_text = argv[++i];
        else if (!strcmp(argv[i], "--audio-debug"))
            wasm_audio_debug = 1;
        else
            argv[out++] = argv[i];
    }
    argv[out] = NULL;
    return out;
}

void
do_stop(void)
{
    cpu_thread_run = 0;
}

int
main(int argc, char **argv)
{
    argc = parse_frontend_args(argc, argv);

    host_init();

    timer_freq = 1000000000ULL; /* plat_timer_read() counts nanoseconds */

    if (!pc_init(argc, argv))
        return 0;
    if (!pc_init_roms()) {
        ui_msgbox_header(MBX_FATAL, "No ROMs found.", EMU_NAME " could not find any usable ROM images.");
        return 6;
    }
    pc_init_modules();

    for (uint8_t i = 1; i < GFXCARD_MAX; i++)
        gfxcard[i] = 0;

    blit_mutex  = thread_create_mutex();
    front_mutex = thread_create_mutex();
    video_setblit(frontend_blit);

    pc_reset_hard_init();

    if (bench_seconds)
        runctl_set_mode(RUN_MODE_FAST);

    runctl_thread_starting();
    runctl_run_loop(frontend_pass); /* returns after runctl_thread_exiting() */

    pc_close(NULL);
    return 0;
}
