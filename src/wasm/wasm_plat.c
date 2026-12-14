/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend: platform functions (files, paths, time,
 *          memory, threads). POSIX only, so the same code serves the native
 *          headless build and the browser build (Emscripten).
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#ifdef __EMSCRIPTEN__
#    include <emscripten.h>
#endif

#include <86box/86box.h>
#include <86box/plat_unused.h>
#include <86box/timer.h>
#include <86box/config.h>
#include <86box/hdc_ide.h>
#include <86box/hdd.h>
#include <86box/mem.h>
#include <86box/nvr.h>
#include <86box/path.h>
#include <86box/plat.h>
#include <86box/rom.h>
#include <86box/runctl.h>
#include <86box/ui.h>
#include <86box/version.h>
#include "cpu.h"
#include "host.h"

/*
 * Files
 */

int
plat_getcwd(char *bufp, int max)
{
    return getcwd(bufp, max) != 0;
}

int
plat_chdir(char *str)
{
    return chdir(str);
}

FILE *
plat_fopen(const char *path, const char *mode)
{
    return fopen(path, mode);
}

FILE *
plat_fopen64(const char *path, const char *mode)
{
    return fopen(path, mode);
}

int
plat_dir_check(char *path)
{
    struct stat stats;
    if (stat(path, &stats) < 0)
        return 0;
    return S_ISDIR(stats.st_mode);
}

int
plat_file_check(const char *path)
{
    struct stat stats;
    if (stat(path, &stats) < 0)
        return 0;
    return !S_ISDIR(stats.st_mode);
}

int
plat_dir_create(char *path)
{
    return mkdir(path, S_IRWXU);
}

void
plat_remove(char *path)
{
    remove(path);
}

void
plat_tempfile(char *bufp, char *prefix, char *suffix)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    sprintf(bufp, "%s%s%lld-%06ld%s", prefix ? prefix : "", prefix ? "-" : "",
            (long long) t.tv_sec, (long) t.tv_usec, suffix ? suffix : "");
}

int
plat_is_block_device(UNUSED(const char *path))
{
    return 0;
}

int64_t
plat_get_block_device_size(UNUSED(const char *path))
{
    return -1;
}

plat_device_vol_locked_t *
plat_lock_volumes(UNUSED(FILE *file))
{
    return NULL;
}

void
plat_unlock_volumes(UNUSED(plat_device_vol_locked_t *vol))
{
}

int
plat_run_command(UNUSED(const char *cmd), UNUSED(const char **env), UNUSED(const char *title))
{
    return 0;
}

/*
 * Locations: everything is under the VM directory (-P) and the ROM
 * directory (-R); there are no per-user folders.
 */

void
plat_get_exe_name(char *s, int size)
{
    snprintf(s, size, "./" EMU_NAME);
}

void
plat_get_global_data_dir(char *outbuf, const size_t len)
{
    if (len == 0)
        return;
    strncpy(outbuf, exe_path, len);
    outbuf[len - 1] = '\0';
    path_slash(outbuf);
}

void
plat_get_global_config_dir(char *outbuf, const size_t len)
{
    plat_get_global_data_dir(outbuf, len);
}

void
plat_get_temp_dir(char *outbuf, uint8_t len)
{
    const char *tmpdir = getenv("TMPDIR");
    strncpy(outbuf, tmpdir ? tmpdir : "/tmp", len);
    path_slash(outbuf);
}

void
plat_get_vmm_dir(char *outbuf, const size_t len)
{
    if (len > 0)
        outbuf[0] = 0;
}

void
plat_init_rom_paths(void)
{
}

void
plat_init_asset_paths(void)
{
}

/*
 * Paths
 */

int
path_abs(char *path)
{
    return path[0] == '/';
}

void
path_normalize(UNUSED(char *path))
{
}

void
path_slash(char *path)
{
    if (path[strlen(path) - 1] != '/')
        strcat(path, "/");
}

const char *
path_get_slash(char *path)
{
    return (path[strlen(path) - 1] != '/') ? "/" : "";
}

char *
path_get_basename(const char *path)
{
    int c = (int) strlen(path);

    while (c > 0) {
        if (path[c] == '/')
            return ((char *) &path[c + 1]);
        c--;
    }
    return ((char *) path);
}

char *
path_get_filename(char *s)
{
    int c = (int) strlen(s) - 1;

    while (c > 0) {
        if ((s[c] == '/') || (s[c] == '\\'))
            return &s[c + 1];
        c--;
    }
    return s;
}

char *
path_get_extension(char *s)
{
    int c = (int) strlen(s) - 1;

    if (c <= 0)
        return s;
    while (c && (s[c] != '.'))
        c--;
    if (!c)
        return &s[strlen(s)];
    return &s[c + 1];
}

void
path_append_filename(char *dest, const char *s1, const char *s2)
{
    strcpy(dest, s1);
    path_slash(dest);
    strcat(dest, s2);
}

void
path_get_dirname(char *dest, const char *path)
{
    int         c   = (int) strlen(path);
    const char *ptr = path;

    while (c > 0) {
        if ((path[c] == '/') || (path[c] == '\\')) {
            ptr = &path[c];
            break;
        }
        c--;
    }
    while (path < ptr)
        *dest++ = *path++;
    *dest = '\0';
}

/*
 * Strings
 */

char *
plat_get_string(UNUSED(int i))
{
    return "";
}

int
plat_language_code(UNUSED(char *langcode))
{
    return 0;
}

void
plat_language_code_r(UNUSED(int id), UNUSED(char *outbuf), UNUSED(int len))
{
}

int
stricmp(const char *s1, const char *s2)
{
    return strcasecmp(s1, s2);
}

int
strnicmp(const char *s1, const char *s2, size_t n)
{
    return strncasecmp(s1, s2, n);
}

/*
 * Time
 */

uint64_t
plat_get_ns(void)
{
#ifdef __EMSCRIPTEN__
    /* performance.now(), in ms with sub-ms precision. */
    return (uint64_t) (emscripten_get_now() * 1e6);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t) ts.tv_sec * 1000000000ULL) + (uint64_t) ts.tv_nsec;
#endif
}

uint64_t
plat_timer_read(void)
{
    /* Ticks of timer_freq (see main()), here nanoseconds. */
    return plat_get_ns();
}

uint32_t
plat_get_ticks(void)
{
    return (uint32_t) (plat_get_ns() / 1000000ULL);
}

void
plat_delay_ms(uint32_t count)
{
    host_idle(count);
}

/*
 * Memory
 */

void *
plat_mmap(size_t size, uint8_t executable, uint8_t *large)
{
    if (large)
        *large = 0;
#ifdef __EMSCRIPTEN__
    /* No executable memory, and Emscripten's mmap() is malloc() anyway. */
    (void) executable;
    void *ret = NULL;
    if (posix_memalign(&ret, 4096, size))
        return NULL;
    memset(ret, 0, size);
    return ret;
#else
    void *ret = mmap(0, size, PROT_READ | PROT_WRITE | (executable ? PROT_EXEC : 0),
                     MAP_ANON | MAP_PRIVATE
#    if defined __APPLE__ && defined MAP_JIT
                         | (executable ? MAP_JIT : 0)
#    endif
                     , -1, 0);
    return (ret == MAP_FAILED) ? NULL : ret;
#endif
}

void
plat_munmap(void *ptr, size_t size)
{
#ifdef __EMSCRIPTEN__
    (void) size;
    free(ptr);
#else
    munmap(ptr, size);
#endif
}

/*
 * Threads
 */

void
plat_set_thread_name(void *thread, const char *name)
{
#if defined(__APPLE__)
    if (!thread)
        pthread_setname_np(name);
#else
    (void) thread;
    (void) name;
#endif
}

/*
 * Emulator support
 */

void
plat_power_off(void)
{
    confirm_exit_cmdl = 0;
    ide_wait_for_async_reads();
    hdd_image_sync_all();
    nvr_save();
    config_save();

    /* Deduct a sufficiently large number of cycles that no instructions will
       run before the main thread is terminated */
    cycles -= 99999999;

    runctl_request_stop();
}

void
plat_get_cpu_string(char *outbuf, uint8_t len)
{
    strncpy(outbuf, "Unknown", len);
}

char *
plat_vidapi_name(UNUSED(int i))
{
    return "default";
}

int
plat_vidapi(UNUSED(const char *name))
{
    return 0;
}

void
plat_resize_request(UNUSED(int x), UNUSED(int y), UNUSED(int monitor_index))
{
    /* Frames carry their own size. */
}

void
plat_mouse_capture(int on)
{
    mouse_capture = on;
}
