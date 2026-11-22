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
    "spu/spu_core.c"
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
    "cspace/cspace_rgb565.c"
    "unai/unai_sprite.c"
    "unai/unai_fill.c"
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
        "rv32rec/rv32rec_decode.c"
        "rv32rec/rv32rec_esp.c"
        "rv32rec/rv32rec_rvc.c"
        "rv32rec/rv32rec_gte.c")
endif()

if(CONFIG_PCSX_GPU_THREAD)
    list(APPEND pcsx_core_sources "core/plugins/gpulib/gpu_async.c")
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
    PRIV_REQUIRES vfs esp_mm heap esp_timer pcsx_platform
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_LIBRETRO
    HAVE_NO_LANGEXTRA
    NO_FRONTEND
    NO_DYLIB
    GPU_UNAI
    GPU_UNAI_NO_OLD
    USE_GPULIB=1
    # Video RAM through psxMapHook (main/pcsx_map.c)
    GPULIB_USE_MMAP=1
    REARMED
    BUILTIN_GPU=unai
    USE_MINIZ
    P_HAVE_MMAP=0
    P_HAVE_POSIX_MEMALIGN=0
    DISABLE_MEM_LUTS=0
    # Card writes reach the frontend's copy (components/pcsx_platform/pcsx_memcard.c).
    SIO_MCD_SAVE_HOOK=pcsx_memcard_written
)
# VRAM rows in memory (components/pcsx_platform/include/pcsx_vram.h)
if(CONFIG_PCSX_VRAM_PAD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PCSX_VRAM_STRIDE=1056)
endif()
if(CONFIG_PCSX_RV32REC)
    # gte.c's CTC2 clears the GTE ranges rv32rec_gte.c keeps.
    # psxRegs sits in the emulator task's stack block (main/cpu0_stack.S).
    target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC
        RV32REC_CODE_KB=${CONFIG_PCSX_RV32REC_CODE_KB} GTE_CTC2_HOOK=rv32rec_gte_ctc2
        PCSX_CPU0_STACK_REGS)
    if(NOT CONFIG_PCSX_RV32REC_RVC)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_NO_RVC)
    endif()
    if(NOT CONFIG_PCSX_RV32REC_SPLIT)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_NO_SPLIT)
    endif()
    if(CONFIG_PCSX_RV32REC_T1)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_T1_ON=1)
    endif()
    if(CONFIG_PCSX_RV32REC_STATS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_STATS)
        # Counters still run; frame range measurements print nothing until the end.
        if(NOT CONFIG_PCSX_PROFILE_FRAMES STREQUAL "")
            target_compile_definitions(${COMPONENT_LIB} PRIVATE RV32REC_STATS_QUIET)
        endif()
    endif()
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DRC_DISABLE)
endif()
if(CONFIG_PCSX_GPU_THREAD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE USE_ASYNC_GPU)
endif()

set_source_files_properties("core/deps/libchdr/deps/miniz-3.1.2/miniz.c"
    PROPERTIES COMPILE_DEFINITIONS
    "MINIZ_NO_STDIO;MINIZ_NO_DEFLATE_APIS;MINIZ_NO_ARCHIVE_APIS"
    COMPILE_OPTIONS "-Wno-error=type-limits")

# cspace/ provides bgr555_to_rgb565.
set_source_files_properties("core/frontend/cspace.c"
    PROPERTIES COMPILE_DEFINITIONS "HAVE_bgr555_to_rgb565")

# unai/ provides spans for common sprites and polygons, and a hook for plain fills.
set_source_files_properties("core/plugins/gpu_unai/gpulib_if.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wno-error=deprecated-enum-enum-conversion"
    COMPILE_DEFINITIONS "PCSX_UNAI_FAST_SPRITES;PCSX_UNAI_FAST_POLYS;PCSX_UNAI_FAST_FILL"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/unai")

# Keep game paths in the firmware so the startup check also verifies their linkage.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--undefined=retro_load_game"
    "-Wl,--undefined=retro_run"
)

# ISA for this component's C/C++ sources; JIT instruction selection is separate.
# ESP-EMU omits XespLoop/XespV. Both builds omit Zcmp.
if(CONFIG_IDF_TARGET_ESP32P4)
    set(pcsx_isa "rv32imafc_zicsr_zifencei_zaamo_zalrsc_zba_zbb_zbs_zcb")
    if(NOT "$ENV{PCSX_BOARD}" STREQUAL "espemu")
        string(APPEND pcsx_isa "_xesploop_xespv")
        # CFG access for the checks of the PIE kernels
        target_include_directories(${COMPONENT_LIB} PRIVATE "pie")
        target_sources(${COMPONENT_LIB} PRIVATE "cspace/cspace_rgb565_esp_pie.S"
            "mdec/mdec_rgb24.c" "mdec/mdec_rgb24_esp_pie.S" "unai/unai_poly_esp_pie.S")
        set_source_files_properties("unai/unai_poly.c" "unai/unai_poly_gt.S" "unai/unai_poly_gt_il.S"
            "unai/unai_poly_rows.S" "unai/unai_poly_rows_il.S"
            PROPERTIES COMPILE_DEFINITIONS "PCSX_UNAI_PIE")
        if(CONFIG_PCSX_GPU_APPROX)
            # Pair forms of the 4 bpp rows and vector passes (console 'approx')
            # in flash: objects outside the IRAM and phased GPU mappings
            target_sources(${COMPONENT_LIB} PRIVATE "unai/unai_poly_esp_pie_ap.S"
                "unai/unai_poly_esp_pie_a2.S" "unai/unai_poly_rows_ap.S" "unai/unai_poly_rows_ap_il.S")
            set_property(SOURCE "unai/unai_poly.c" "unai/unai_poly_rows.S" "unai/unai_poly_rows_il.S"
                "unai/unai_poly_rows_ap.S" "unai/unai_poly_rows_ap_il.S" "unai/unai_poly_gt.S"
                "unai/unai_poly_gt_il.S" "unai/unai_poly_esp_pie_ap.S" "unai/unai_poly_esp_pie_a2.S"
                "core/plugins/gpu_unai/gpulib_if.cpp"
                APPEND PROPERTY COMPILE_DEFINITIONS "PCSX_GPU_APPROX")
        endif()
        set_source_files_properties("cspace/cspace_rgb565.c"
            PROPERTIES COMPILE_DEFINITIONS "PCSX_CSPACE_ESP_PIE")
        list(APPEND pcsx_mdec_defs "PCSX_MDEC_RGB24")
        # SPU channel mixing in dfsound's do_channels()
        target_sources(${COMPONENT_LIB} PRIVATE "spu/spu_mix.c" "spu/spu_mix_esp_pie.S")
        target_include_directories(${COMPONENT_LIB} PRIVATE "spu")
        set_source_files_properties("core/plugins/dfsound/spu.c"
            PROPERTIES COMPILE_DEFINITIONS "PCSX_SPU_MIX")
        # 48-byte VRAM line writes in gpulib's do_vram_line()
        target_sources(${COMPONENT_LIB} PRIVATE "vram/vram_copy48_esp_pie.S")
        target_include_directories(${COMPONENT_LIB} PRIVATE "vram")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PCSX_VRAM_COPY48)
    endif()
    target_compile_options(${COMPONENT_LIB} PRIVATE "-march=${pcsx_isa}")
    # Setup and rows of flat-lit 4 bpp triangles (Zba, Zbb); _il: bob and weave forms
    target_sources(${COMPONENT_LIB} PRIVATE "unai/unai_poly_rows.S" "unai/unai_poly_gt.S"
        "unai/unai_poly_rows_il.S" "unai/unai_poly_gt_il.S")
    # Loads the asm GPU objects before unai_poly.c: link order in iram0_text
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u unai_poly_ft_rv" "-u unai_poly_gt_rv")
    if(NOT "$ENV{PCSX_BOARD}" STREQUAL "espemu")
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-u unai_poly_4bpp_gd_esp_pie")
    endif()
    set_property(SOURCE "unai/unai_poly.c" "core/plugins/gpu_unai/gpulib_if.cpp" APPEND PROPERTY
        COMPILE_DEFINITIONS "PCSX_UNAI_ROWS_ASM")
endif()

# After the asm GPU code: its hot functions follow that code in iram0_text.
target_sources(${COMPONENT_LIB} PRIVATE "unai/unai_poly.c")

# MDEC output decoding runs where CONFIG_PCSX_MDEC_RUN says.
target_sources(${COMPONENT_LIB} PRIVATE "mdec/mdec_run.c")
list(APPEND pcsx_mdec_defs "PCSX_MDEC_RUN")
if(CONFIG_PCSX_MDEC_CHECKSUM)
    list(APPEND pcsx_mdec_defs "PCSX_MDEC_CHECKSUM")
endif()
if(CONFIG_PCSX_MDEC_RUN_SPLIT)
    target_sources(${COMPONENT_LIB} PRIVATE "mdec/mdec_split.c")
    list(APPEND pcsx_mdec_defs "PCSX_MDEC_SPLIT")
endif()
set_source_files_properties("core/libpcsxcore/mdec.c"
    PROPERTIES COMPILE_DEFINITIONS "${pcsx_mdec_defs}"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/mdec")

# Keep known upstream warnings visible without failing ESP-IDF's -Werror build.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=cast-function-type
    -Wno-error=empty-body
    -Wno-error=format
    -Wno-error=implicit-fallthrough
    -Wno-error=missing-field-initializers
)
