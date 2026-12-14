/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Embedded frontend, browser host: plat_netsocket.h (the modem's
 *          TCP sockets) implemented against `workerApi.net`
 *          (3d-web/src/vm/native-net.ts), which the desktop app backs with
 *          its local server. A browser page has no sockets, and in a plain
 *          browser workerApi.net does not exist: every call then fails, so
 *          a dialled call never connects. Runs on the main thread, like
 *          host_js.c.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <emscripten.h>

#include <86box/86box.h>
#include <86box/plat_netsocket.h>

EM_JS(int, js_net_create, (void), {
    return workerApi.net ? workerApi.net.create() : -1;
});

EM_JS(int, js_net_listen, (int port), {
    return workerApi.net ? workerApi.net.listen(port) : -1;
});

EM_JS(int, js_net_accept, (int h), {
    return workerApi.net ? workerApi.net.accept(h) : -1;
});

EM_JS(void, js_net_close, (int h), {
    if (workerApi.net)
        workerApi.net.close(h);
});

EM_JS(int, js_net_connected, (int h), {
    return workerApi.net ? workerApi.net.connected(h) : -1;
});

EM_JS(int, js_net_connect, (int h, const char *host, int port), {
    return workerApi.net ? workerApi.net.connect(h, UTF8ToString(host), port) : -1;
});

EM_JS(int, js_net_send, (int h, const unsigned char *data, unsigned int size), {
    return workerApi.net ? workerApi.net.send(h, HEAPU8.slice(data, data + size)) : -1;
});

/* Returns the bytes copied to `data`; 0 when nothing has arrived yet (*state = 0),
   and -1 once the peer has closed (*state = 1). */
EM_JS(int, js_net_receive, (int h, unsigned char *data, unsigned int size, int *state), {
    if (!workerApi.net) {
        HEAP32[state >> 2] = 1;
        return -1;
    }
    var r = workerApi.net.receive(h, size);
    if (r.data.length) {
        HEAPU8.set(r.data, data);
        HEAP32[state >> 2] = 0;
        return r.data.length;
    }
    HEAP32[state >> 2] = r.eof ? 1 : 0;
    return r.eof ? -1 : 0;
});

SOCKET
plat_netsocket_create(int type)
{
    return type == NET_SOCKET_TCP ? js_net_create() : -1;
}

SOCKET
plat_netsocket_create_server(int type, unsigned short port)
{
    return type == NET_SOCKET_TCP ? js_net_listen(port) : -1;
}

void
plat_netsocket_close(SOCKET socket)
{
    js_net_close((int) socket);
}

SOCKET
plat_netsocket_accept(SOCKET socket)
{
    return js_net_accept((int) socket);
}

int
plat_netsocket_connected(SOCKET socket)
{
    return js_net_connected((int) socket);
}

int
plat_netsocket_connect(SOCKET socket, const char *hostname, unsigned short port)
{
    return js_net_connect((int) socket, hostname, port);
}

int
plat_netsocket_send(SOCKET socket, const unsigned char *data, unsigned int size, int *wouldblock)
{
    if (wouldblock)
        *wouldblock = 0;
    return js_net_send((int) socket, data, size);
}

int
plat_netsocket_receive(SOCKET socket, unsigned char *data, unsigned int size, int *wouldblock)
{
    int state = 0;
    int n     = js_net_receive((int) socket, data, size, &state);

    /* As recv(): nothing yet is -1 with wouldblock, a peer that closed is 0. */
    if (wouldblock)
        *wouldblock = (n == 0);
    if (n > 0)
        return n;
    return n == 0 ? -1 : 0;
}
