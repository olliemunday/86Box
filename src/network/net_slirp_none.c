/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          The SLiRP driver in builds without libslirp (SLIRP=OFF, the
 *          browser build): it never starts, so network.c falls back to the
 *          null driver.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/plat_unused.h>
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/network.h>

int slirp_card_num = 2;

static void *
net_slirp_none_init(UNUSED(const netcard_t *card), UNUSED(const uint8_t *mac_addr), UNUSED(void *priv), char *netdrv_errbuf)
{
    if (netdrv_errbuf)
        strcpy(netdrv_errbuf, "This build has no SLiRP networking");
    return NULL;
}

static void
net_slirp_none_in_available(UNUSED(void *priv))
{
}

static void
net_slirp_none_close(UNUSED(void *priv))
{
}

const netdrv_t net_slirp_drv = {
    .notify_in = &net_slirp_none_in_available,
    .init      = &net_slirp_none_init,
    .close     = &net_slirp_none_close,
    .priv      = NULL
};
