/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend: the UI calls the core makes. There is no UI:
 *          messages go to the log, questions get their default answer, the
 *          status bar is ignored, and there are no host joysticks.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/plat_unused.h>
#include <86box/device.h>
#include <86box/gameport.h>
#include <86box/plat.h>
#include <86box/ui.h>

int
ui_msgbox_header(int flags, char *header, char *message)
{
    fprintf(stderr, "[%s] %s%s%s\n", (flags & MBX_FATAL) ? "fatal" : (flags & MBX_ERROR) ? "error" : (flags & MBX_WARNING) ? "warning" : "info",
            header ? header : "", header ? ": " : "", message ? message : "");
    /* Questions: yes (continue). */
    return (flags & MBX_QUESTION_YN) ? 1 : 0;
}

int
ui_msgbox(int flags, char *message)
{
    return ui_msgbox_header(flags, NULL, message);
}

void
ui_progress_wait(UNUSED(const char *message), int total, int (*poll)(void *arg), void *arg)
{
    while (poll(arg) < total)
        plat_delay_ms(50);
}

int
ui_confirm_unsupported_hardware(UNUSED(const ui_unsupported_hardware_t *items), int count, UNUSED(int machine_missing))
{
    if (count > 0)
        fprintf(stderr, "[warning] %d unsupported device(s) in the configuration; continuing without them\n", count);
    return 1;
}

void
ui_notify(UNUSED(int what))
{
}

void
ui_init_monitor(UNUSED(int monitor_index))
{
}

void
ui_deinit_monitor(UNUSED(int monitor_index))
{
}

void
ui_hard_reset_completed(void)
{
}

void
ui_sb_update_icon_state(UNUSED(int tag), UNUSED(int state))
{
}

void
ui_sb_update_icon(UNUSED(int tag), UNUSED(int active))
{
}

void
ui_sb_update_icon_write(UNUSED(int tag), UNUSED(int write))
{
}

void
ui_sb_update_icon_wp(UNUSED(int tag), UNUSED(int state))
{
}

void
ui_sb_update_panes(void)
{
}

void
ui_sb_set_text(UNUSED(char *str))
{
}

void
ui_sb_bugui(UNUSED(char *str))
{
}

void
ui_sb_set_ready(UNUSED(int ready))
{
}

/* No host joysticks. */
joystick_state_t      joystick_state[GAMEPORT_MAX][MAX_JOYSTICKS];
plat_joystick_state_t plat_joystick_state[MAX_PLAT_JOYSTICKS];

void
joystick_init(void)
{
}

void
joystick_close(void)
{
}

void
joystick_process(UNUSED(uint8_t gp))
{
}

void
ui_sb_update_tip(UNUSED(int arg))
{
}

/* Renderer settings that config.c loads and saves; there is no renderer. */
char gl3_shader_file[20][512];
char vk_shader_file[20][512];
