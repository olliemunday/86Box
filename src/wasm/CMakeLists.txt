#
# 86Box    A hypervisor and IBM PC system emulator that specializes in
#          running old operating systems and software designed for IBM
#          PC systems and compatibles from 1981 through fairly recent
#          system designs based on the PCI bus.
#
#          This file is part of the 86Box distribution.
#
#          CMake build script for the embedded frontend: headless natively,
#          driven by a web page in the browser build (Emscripten).
#

add_library(plat OBJECT
    wasm_main.c
    wasm_plat.c
    ../unix/dummy_cdrom_ioctl.c
    ../unix/dummy_floppy_ioctl.c
    ../unix/unix_dynld.c
)

# The modem's TCP sockets: the page's worker in the browser build, the host's own sockets otherwise.
if(EMSCRIPTEN AND EMBEDDED_JS_HOST)
    target_sources(plat PRIVATE wasm_netsocket.c)
else()
    target_sources(plat PRIVATE ../unix/unix_netsocket.c)
endif()

add_library(ui OBJECT
    wasm_ui.c
    ../unix/sdl_cdrom.c
)

if(EMSCRIPTEN AND EMBEDDED_JS_HOST)
    target_sources(plat PRIVATE host_js.c)
else()
    target_sources(plat PRIVATE host_native.c)
endif()

if(NOT CPPTHREADS)
    set(THREADS_PREFER_PTHREAD_FLAG TRUE)
    find_package(Threads REQUIRED)
    target_link_libraries(86Box Threads::Threads)
    target_sources(plat PRIVATE ../unix/unix_thread.c)
endif()
