#
# 86Box    A hypervisor and IBM PC system emulator that specializes in
#          running old operating systems and software designed for IBM
#          PC systems and compatibles from 1981 through fairly recent
#          system designs based on the PCI bus.
#
#          This file is part of the 86Box distribution.
#
#          CMake build script.
#
# Authors: David Hrdlička, <hrdlickadavid@outlook.com>
#          Jasmine Iwanek, <jriwanek@gmail.com>
#
#          Copyright 2020-2021 David Hrdlička.
#          Copyright 2024-2026 Jasmine Iwanek.
#

set(WITH_SYSTEM_ZLIB ON)
if(EMSCRIPTEN)
    set(WITH_SYSTEM_ZSTD OFF) # no Emscripten port; use libchdr's copy
else()
    set(WITH_SYSTEM_ZSTD ON)
endif()
add_subdirectory(libchdr)

if(SNDFILE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SNDFILE REQUIRED IMPORTED_TARGET sndfile)
endif()

add_library(cdrom OBJECT
    cdrom.c
    cdrom_aaru.c
    cdrom_image.c
    cdrom_image_viso.c
    cdrom_image_writable.c
    cdrom_mitsumi.c
    cdrom_mke.c
    cdrom_hitachi.c
    cdrom_philips.c
    cdrom_sony.c
    cdrom_cm153.c
    cm100.c
    cm100_protocol.c
    cm100_datapath.c
    cm153_uart.c
    cdrom_chd.c
)
target_link_libraries(cdrom chdr-static)
if(NOT SNDFILE)
    # A stand-in whose sf_open() always fails (see the header).
    target_include_directories(cdrom BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../wasm/compat)
elseif(NOT WIN32)
	target_include_directories(86Box PRIVATE PkgConfig::SNDFILE)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
	target_include_directories(cdrom PRIVATE /usr/local/include)
endif()
if(SNDFILE)
    target_link_libraries(86Box PkgConfig::SNDFILE)
endif()

if (SNDFILE AND WIN32)
    # MSYS2
    target_link_libraries(86Box -static ${SNDFILE_STATIC_LIBRARIES})
endif()
