# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

set(pcsx_core_sources
    "core/libpcsxcore/cdriso.c"
    "core/libpcsxcore/cdrom.c"
    "core/libpcsxcore/cdrom-async.c"
    "core/libpcsxcore/cheat.c"
    "core/libpcsxcore/database.c"
    "core/libpcsxcore/decode_xa.c"
    "core/libpcsxcore/mdec.c"
    "core/libpcsxcore/misc.c"
    "core/libpcsxcore/plugins.c"
    "core/libpcsxcore/ppf.c"
    "core/libpcsxcore/psxbios.c"
    "core/libpcsxcore/psxcommon.c"
    "core/libpcsxcore/psxcounters.c"
    "core/libpcsxcore/psxdma.c"
    "core/libpcsxcore/psxhw.c"
    "core/libpcsxcore/psxinterpreter.c"
    "core/libpcsxcore/psxmem.c"
    "core/libpcsxcore/psxevents.c"
    "core/libpcsxcore/r3000a.c"
    "core/libpcsxcore/sio.c"
    "core/libpcsxcore/spu.c"
    "core/libpcsxcore/gpu.c"
    "core/libpcsxcore/pad.c"
    "core/libpcsxcore/gte.c"
    "core/libpcsxcore/gte_nf.c"
    "core/libpcsxcore/gte_divider.c"
    "core/libpcsxcore/new_dynarec/emu_if.c"
    "core/plugins/dfsound/dma.c"
    "core/plugins/dfsound/freeze.c"
    "core/plugins/dfsound/registers.c"
    "core/plugins/dfsound/spu.c"
    "core/plugins/dfsound/out.c"
    "core/plugins/dfsound/nullsnd.c"
    "core/plugins/gpulib/gpu.c"
    "core/plugins/gpulib/vout_pl.c"
    "core/plugins/gpulib/prim.c"
    "core/plugins/gpu_unai/gpulib_if.cpp"
    "core/frontend/cspace.c"
    "core/frontend/libretro.c"
    "core/frontend/main.c"
    "core/frontend/plugin.c"
    "core/deps/libchdr/deps/miniz-3.1.2/miniz.c"
)

# The RV32 recompiler takes the place of the ARM recompiler interface.
if(CONFIG_PCSX_RV32REC)
    list(REMOVE_ITEM pcsx_core_sources "core/libpcsxcore/new_dynarec/emu_if.c")
    list(APPEND pcsx_core_sources
        "rv32rec/rv32rec.c"
        "rv32rec/rv32rec_gen.c"
        "rv32rec/rv32rec_esp.c")
endif()

foreach(required_file
        "core/deps/libretro-common/include/libretro.h"
        "core/deps/libchdr/deps/miniz-3.1.2/miniz.c")
    if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/${required_file}")
        message(FATAL_ERROR "Missing ${required_file}; initialize the submodules listed in README.md")
    endif()
endforeach()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_LIST_DIR}/UPSTREAM")
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/UPSTREAM" pcsx_revision_line REGEX "^Revision: ")
    string(REPLACE "Revision: " "" PCSX_UPSTREAM_REVISION "${pcsx_revision_line}")
    string(SUBSTRING "${PCSX_UPSTREAM_REVISION}" 0 10 PCSX_UPSTREAM_REVISION)
    configure_file("${CMAKE_CURRENT_LIST_DIR}/revision.h.in"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/revision.h" @ONLY)
endif()

idf_component_register(
    SRCS ${pcsx_core_sources}
    INCLUDE_DIRS "core/deps/libretro-common/include"
    PRIV_INCLUDE_DIRS
        "core/include"
        "core/deps/libchdr/deps/miniz-3.1.2"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
    LDFRAGMENTS "pcsx_memory.lf"
    PRIV_REQUIRES vfs esp_mm heap esp_timer
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_LIBRETRO
    HAVE_NO_LANGEXTRA
    NO_FRONTEND
    NO_DYLIB
    GPU_UNAI
    GPU_UNAI_NO_OLD
    USE_GPULIB=1
    REARMED
    BUILTIN_GPU=unai
    USE_MINIZ
    P_HAVE_MMAP=0
    P_HAVE_POSIX_MEMALIGN=0
    DISABLE_MEM_LUTS=0
)
if(CONFIG_PCSX_RV32REC)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC)
    if(CONFIG_PCSX_RV32REC_STATS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_STATS)
    endif()
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DRC_DISABLE)
endif()

set_source_files_properties("core/deps/libchdr/deps/miniz-3.1.2/miniz.c"
    PROPERTIES COMPILE_DEFINITIONS
    "MINIZ_NO_STDIO;MINIZ_NO_DEFLATE_APIS;MINIZ_NO_ARCHIVE_APIS"
    COMPILE_OPTIONS "-Wno-error=type-limits")

set_source_files_properties("core/plugins/gpu_unai/gpulib_if.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wno-error=deprecated-enum-enum-conversion")

# Keep game paths in the firmware so the startup check also verifies their linkage.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--undefined=retro_load_game"
    "-Wl,--undefined=retro_run"
)

# Keep known upstream warnings visible without failing ESP-IDF's -Werror build.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=cast-function-type
    -Wno-error=empty-body
    -Wno-error=format
    -Wno-error=implicit-fallthrough
    -Wno-error=missing-field-initializers
)
