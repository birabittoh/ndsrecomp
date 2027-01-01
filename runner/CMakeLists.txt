cmake_minimum_required(VERSION 3.20)
project(nds_runner VERSION 0.6.11 LANGUAGES C CXX)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsCompilerCache.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsJobPools.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NdsTomlPlusPlus.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/../external/arm-recomp-core/cmake/ArmRecompCore.cmake")
enable_testing()
add_executable(execution_model_test tests/execution_model_test.cpp src/execution_model.cpp)
target_include_directories(execution_model_test PRIVATE src)
add_test(NAME execution_model_test COMMAND execution_model_test)
add_executable(execution_model_native_test tests/execution_model_test.cpp src/execution_model.cpp)
target_include_directories(execution_model_native_test PRIVATE src)
target_compile_definitions(execution_model_native_test PRIVATE
    NDS_ARM9_DYNARMIC=1 NDS_ARM7_NATIVE=1 NDS_MKDS_PERFORMANCE=1 NDS_MPH_PERFORMANCE=1)
add_test(NAME execution_model_native_test COMMAND execution_model_native_test)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)   # the recompiled banks are huge; -O matters
endif()
if(NOT MSVC)
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

arm_recomp_core_sources(NDS_ARM_RECOMP_SOURCES armv4t)
arm_recomp_core_include_dirs(NDS_ARM_RECOMP_INCLUDE_DIRS armv4t)

option(NDS_BOOTSTRAP_FIRMWARE
    "Build with BIOS banks only so guest-produced firmware RAM can be captured"
    OFF)
# The retail BIOS banks are recompiled from the user's biosnds{7,9}.rom. A
# title that only runs on FreeBIOS (system.freebios with --boot direct) can
# leave them out, and then needs no dump to build or to run.
option(NDS_RETAIL_BIOS_BANKS
    "Link the retail BIOS banks (generated/arm{9,7}_bios.c, from the user's dumps)"
    ON)
if(NOT NDS_RETAIL_BIOS_BANKS AND NOT NDS_BOOTSTRAP_FIRMWARE)
    message(FATAL_ERROR
        "NDS_RETAIL_BIOS_BANKS=OFF requires NDS_BOOTSTRAP_FIRMWARE=ON: "
        "the firmware banks run on the retail BIOS")
endif()
option(NDS_ENABLE_COMPUTE_RENDERER
    "Build the selected melonDS accelerated renderer (OpenGL 4.3 context)"
    ON)
set(NDS_ACCELERATED_RENDERER "PLUME" CACHE STRING
    "Accelerated renderer: PLUME (Vulkan, D3D12 on Windows, MoltenVK on Apple; default), or the GL backends COMPUTE or OPENGL")
set_property(CACHE NDS_ACCELERATED_RENDERER PROPERTY STRINGS COMPUTE OPENGL PLUME)
option(NDS_BUILD_NATIVE_GL_TESTS "Build focused SDL3/native-GL context checks" OFF)
option(NDS_LEAN_DIAGNOSTICS "Experiment: diagnostic sampling is explicitly armed" OFF)
set(NDS_CLANG_PROFILE_LIST "" CACHE FILEPATH
    "Clang: count the functions this -fprofile-list file allows. Such a build writes runner.profraw to the diagnostics folder while --diagnostics is on")
set(NDS_CLANG_PROFILE "" CACHE FILEPATH
    "Clang: optimize with this profile (llvm-profdata merge of runner.profraw)")
option(NDS_RUNNER_THINLTO
    "Clang: optimize the runner's own sources (not the banks) across files" OFF)
option(NDS_REGIONS
    "The banks are region code (nds_recompile --regions)" OFF)
if(NDS_REGIONS)
    set(NDS_FLAT_ARM9_TIMING ON CACHE BOOL "Implied by NDS_REGIONS" FORCE)
endif()
option(NDS_FLAT_ARM9_TIMING
    "ARM9 banks charge fixed cached-memory costs: approximate guest timing, about a third less bank code" OFF)
set(NDS_FUNCTION_ORDER_FILE "" CACHE FILEPATH
    "Linker symbol order (lld): one hot function per line, laid out together")
option(NDS_CAPTURE_VIEW_REUSE "Experiment: reuse unchanged immutable capture texture views" OFF)
option(NDS_GX_COMMAND_CACHE
    "Use guarded Main-RAM FIFO ingress and exact integer projection reuse" OFF)
option(NDS_MKDS_PERFORMANCE
    "Include selectable portable flat-AOT MKDS execution alongside faithful banks" OFF)
option(NDS_MPH_PERFORMANCE
    "Include experimental native ARM9 MPH execution alongside faithful banks" OFF)
option(NDS_ARM7_NATIVE
    "Experiment: translate ARM7 ARMv4T with modeled devices in native performance builds" OFF)
option(NDS_NATIVE_PRECISE_WRITES
    "Use physical-page native store notifications instead of rescanning unrelated code" ON)
option(NDS_NATIVE_PUBLISHED_STORES
    "Candidate: generated ordinary RAM stores with complete physical publication" OFF)
option(NDS_NATIVE_CONTROL
    "Experiment: native pure status/multiply and stateless ARM9 cache operations" OFF)
option(NDS_TIER3_CANONICAL_STATE
    "Share canonical registers/banks with faithful execution" ON)
option(NDS_INTERPRETER
    "Link the Tier-3 interpreter; OFF makes code with no live bank a fatal error"
    ON)
set(NDS_MKDS_PERFORMANCE_BANK_DIR "" CACHE PATH
    "Generated mkds_perf_arm9 and mkds_perf_arm9_itcm banks")
set(NDS_ARM9_DYNARMIC_ROOT "" CACHE PATH "Optional pinned Dynarmic source for experimental ARM9 native execution")
set(NDS_ARM9_DYNARMIC_ENABLED OFF)
if(NDS_ARM9_DYNARMIC_ROOT)
    if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$")
        if(NOT NDS_MKDS_PERFORMANCE AND NOT NDS_MPH_PERFORMANCE)
            message(FATAL_ERROR "ARM9 native execution requires a supported title performance model")
        endif()
        file(READ "${NDS_ARM9_DYNARMIC_ROOT}/src/dynarmic/interface/A32/config.h" _nds_dynarmic_config)
        if(NOT _nds_dynarmic_config MATCHES "NDS_READONLY_PAGE_TABLE_V1")
            message(FATAL_ERROR "Pinned Dynarmic needs runner/cmake/dynarmic-readonly-pages.patch; see docs/mkds-boundary-consolidation.md")
        endif()
        if(NDS_NATIVE_PUBLISHED_STORES)
            if(NOT NDS_NATIVE_PRECISE_WRITES OR NOT _nds_dynarmic_config MATCHES "NDS_PUBLISHED_STORES_V1")
                message(FATAL_ERROR "Published native stores need physical-page watches and the published-store SDK patch")
            endif()
            set_property(SOURCE src/arm9_native.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_PUBLISHED_STORES=1)
        endif()
        file(READ "${NDS_ARM9_DYNARMIC_ROOT}/src/dynarmic/backend/x64/reg_alloc.h" _nds_dynarmic_allocator)
        if(NOT _nds_dynarmic_allocator MATCHES "NDS_COLD_REGISTER_ALLOCATION_V1")
            message(FATAL_ERROR "Pinned Dynarmic needs runner/cmake/dynarmic-cold-register-allocation.patch; see docs/loading-hitches-20261027.md")
        endif()
        file(READ "${NDS_ARM9_DYNARMIC_ROOT}/src/dynarmic/interface/A32/a32.h" _nds_dynarmic_preparation)
        if(NOT _nds_dynarmic_preparation MATCHES "NDS_PREPARED_BLOCKS_V1")
            message(FATAL_ERROR "Pinned Dynarmic needs runner/cmake/dynarmic-prepared-blocks.patch; see docs/loading-hitches-20261027.md")
        endif()
        set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
        set(DYNARMIC_FRONTENDS A32 CACHE STRING "" FORCE)
        set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
        set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
        add_subdirectory("${NDS_ARM9_DYNARMIC_ROOT}" "${CMAKE_BINARY_DIR}/optional/dynarmic" EXCLUDE_FROM_ALL)
        set(NDS_ARM9_DYNARMIC_ENABLED ON)
    else()
        message(STATUS "Optional ARM9 native host unavailable; retaining portable faithful execution")
    endif()
endif()
if(NOT NDS_ACCELERATED_RENDERER MATCHES "^(COMPUTE|OPENGL|PLUME)$")
    message(FATAL_ERROR "NDS_ACCELERATED_RENDERER must be COMPUTE, OPENGL or PLUME")
endif()
set(NDS_SDL_BACKEND "SDL3" CACHE STRING
    "Host presentation backend: SDL3, SDL2, or NONE")
set_property(CACHE NDS_SDL_BACKEND PROPERTY STRINGS SDL3 SDL2 NONE)
option(NDS_ENABLE_PCAP_BACKEND
    "Build the vendored melonDS Net_PCap backend (dynamically loads Npcap/WinPcap at runtime; off by default per docs/adr-melonds-wifi-vendoring.md §2)"
    OFF)
option(NDS_PROFILE_HLE_HEAT
    "Build candidate-only sampled leaf heat instrumentation"
    OFF)
set(NDS_MPH_MATH_IMPLEMENTATION "LLE" CACHE STRING
    "Developer build choice for MPH vector math: LLE or HLE (no runtime switch)")
set_property(CACHE NDS_MPH_MATH_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MPH_MATH_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MPH_MATH_IMPLEMENTATION must be LLE or HLE")
endif()
set(NDS_MPH_SUBMIT_IMPLEMENTATION "LLE" CACHE STRING
    "Developer build choice for MPH geometry submission: LLE or HLE")
set_property(CACHE NDS_MPH_SUBMIT_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MPH_SUBMIT_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MPH_SUBMIT_IMPLEMENTATION must be LLE or HLE")
endif()
option(NDS_PROFILE_MEM_TIMING
    "Build candidate-only runtime memory-timing census instrumentation"
    OFF)
set(NDS_MKDS_IMPLEMENTATION "LLE" CACHE STRING
    "Developer build choice for MKDS vector math: LLE or HLE")
set_property(CACHE NDS_MKDS_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
set(NDS_MKDS_HLE_GROUPS "VECTOR" CACHE STRING
    "MKDS HLE groups available in this build: VECTOR")
if(NOT NDS_MKDS_HLE_GROUPS STREQUAL "VECTOR")
    message(FATAL_ERROR "Only VECTOR HLE is integrated; MATH and SUBMIT remain draft work")
endif()
set(NDS_MKDS_HLE_GROUP_MASK 1)
set(NDS_MKDS_STREAM_IMPLEMENTATION "LLE" CACHE STRING
    "Build choice for the complete MKDS streaming LZ job: LLE or HLE")
set_property(CACHE NDS_MKDS_STREAM_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MKDS_STREAM_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_STREAM_IMPLEMENTATION must be LLE or HLE")
endif()
if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
    if(NOT NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
        message(FATAL_ERROR "Streaming LZ HLE requires MKDS HLE bindings")
    endif()
    set(NDS_MKDS_HLE_GROUP_MASK 9)
endif()
set(NDS_MKDS_CARD_PIO_IMPLEMENTATION "LLE" CACHE STRING
    "Build choice for the complete MKDS CPU card PIO reader: LLE or HLE")
set_property(CACHE NDS_MKDS_CARD_PIO_IMPLEMENTATION PROPERTY STRINGS LLE HLE)
if(NOT NDS_MKDS_CARD_PIO_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_CARD_PIO_IMPLEMENTATION must be LLE or HLE")
endif()
if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
    if(NOT NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
        message(FATAL_ERROR "Card PIO HLE requires MKDS HLE bindings")
    endif()
    math(EXPR NDS_MKDS_HLE_GROUP_MASK "${NDS_MKDS_HLE_GROUP_MASK} | 16")
endif()
if(NOT NDS_MKDS_IMPLEMENTATION MATCHES "^(LLE|HLE)$")
    message(FATAL_ERROR "NDS_MKDS_IMPLEMENTATION must be LLE or HLE")
endif()
set(NDS_BUILD_VARIANT "")
if(NDS_GX_COMMAND_CACHE)
    set(NDS_BUILD_VARIANT "gx-cache-v1")
endif()
if(NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    set(NDS_BUILD_VARIANT "mph-submit-hle-v3")
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_ACCELERATED_RENDERER STREQUAL "OPENGL")
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "native-gl-v1")
endif()
# A GL host (COMPUTE or OPENGL): glad, OpenGLSupport and the GL tests. PLUME
# shares the frontend-facing host API but none of the GL sources.
set(NDS_GL_HOST OFF)
if(NDS_ENABLE_COMPUTE_RENDERER AND NOT NDS_ACCELERATED_RENDERER STREQUAL "PLUME")
    set(NDS_GL_HOST ON)
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_ACCELERATED_RENDERER STREQUAL "PLUME")
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "plume-v1")
endif()
if(NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
    if(NDS_BUILD_VARIANT)
        string(APPEND NDS_BUILD_VARIANT "-")
    endif()
    string(APPEND NDS_BUILD_VARIANT "mkds-hle")
    if(NOT NDS_MKDS_HLE_GROUP_MASK EQUAL 7)
        string(APPEND NDS_BUILD_VARIANT "-groups${NDS_MKDS_HLE_GROUP_MASK}")
    endif()
endif()
if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
    string(APPEND NDS_BUILD_VARIANT "-stream-lz-native-v1")
endif()
if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
    string(APPEND NDS_BUILD_VARIANT "-card-pio-native-v1")
endif()
if(NDS_TIER3_CANONICAL_STATE)
    string(APPEND NDS_BUILD_VARIANT "-canonical-tier3-v1")
endif()
if(NDS_INTERPRETER)
    set(NDS_TIER3_SOURCE src/tier3.cpp)
else()
    set(NDS_TIER3_SOURCE src/tier3_absent.cpp)
    string(APPEND NDS_BUILD_VARIANT "-no-interpreter-v1")
endif()
foreach(_experiment NDS_CAPTURE_VIEW_REUSE NDS_LEAN_DIAGNOSTICS)
    if(${_experiment})
        string(APPEND NDS_BUILD_VARIANT "-${_experiment}-v1")
    endif()
endforeach()
option(NDS_CORE_IPO
    "GCC LTO for runner/core targets only; keep imported banks and SDK opaque"
    OFF)
if(NDS_CORE_IPO)
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "GNU" OR
       NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
       NOT CMAKE_C_COMPILER_VERSION VERSION_EQUAL CMAKE_CXX_COMPILER_VERSION)
        message(FATAL_ERROR "NDS_CORE_IPO requires matching GCC C/C++ compilers")
    endif()
    if(CMAKE_INTERPROCEDURAL_OPTIMIZATION)
        message(FATAL_ERROR
            "NDS_CORE_IPO is target-scoped; disable global IPO")
    endif()
    foreach(_nds_core_config IN ITEMS ${CMAKE_BUILD_TYPE} ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER "${_nds_core_config}" _nds_core_config)
        if(CMAKE_INTERPROCEDURAL_OPTIMIZATION_${_nds_core_config})
            message(FATAL_ERROR
                "NDS_CORE_IPO is target-scoped; disable global configuration IPO")
        endif()
    endforeach()
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _nds_core_ipo_supported
        OUTPUT _nds_core_ipo_error LANGUAGES C CXX)
    if(NOT _nds_core_ipo_supported)
        message(FATAL_ERROR "NDS_CORE_IPO unavailable: ${_nds_core_ipo_error}")
    endif()
    string(APPEND NDS_BUILD_VARIANT
        "-core-ipo-gcc${CMAKE_CXX_COMPILER_VERSION}-v1")
endif()
set(NDS_PGO_MODE "OFF" CACHE STRING
    "Runner-only GCC PGO mode: OFF, GENERATE, or USE")
set_property(CACHE NDS_PGO_MODE PROPERTY STRINGS OFF GENERATE USE)
option(NDS_PGO_PARTIAL_TRAINING
    "Keep functions the training route never executed on normal optimization \
instead of letting -fprofile-use size-optimize them as cold"
    ON)
option(NDS_PGO_REQUIRE_PROFILE
    "Fail configuration when NDS_PGO_MODE=USE and no .gcda profile data is \
present, instead of silently producing an unoptimized binary"
    ON)
set(NDS_GENERATED_DIR "" CACHE PATH
    "Optional ignored generated directory override for worktree builds")
set(NDS_SM64DS_BANK_DIR "" CACHE PATH
    "Optional ignored directory containing generated sm64ds_arm7/arm9 banks")
set(NDS_TITLE_BANK_DIR "" CACHE PATH
    "Optional ignored directory containing generated title banks")
set(NDS_TITLE_ROM_SHA1 "" CACHE STRING
    "Exact lowercase ROM SHA-1 allowed to register NDS_TITLE_BANK_DIR")
# Multi-title form: parallel lists, one bank directory per exact ROM SHA-1.
# One runner binary can then serve several cartridges (e.g. a two-in-one
# repository like Pokemon Black/White), registering only the bank group whose
# SHA-1 matches the inserted ROM. The singular variables above remain fully
# supported and are folded in as one extra group.
set(NDS_TITLE_BANK_DIRS "" CACHE STRING
    "Semicolon list of generated title bank directories (parallel to NDS_TITLE_ROM_SHA1S)")
set(NDS_TITLE_ROM_SHA1S "" CACHE STRING
    "Semicolon list of exact lowercase ROM SHA-1s (parallel to NDS_TITLE_BANK_DIRS)")

# The recompiled ARM9 BIOS bank (generated; compiled as C). Generated TUs
# trade warning-cleanliness for uniform emission — silence the expected
# unused-temp warnings rather than touch generated/.
if(NDS_GENERATED_DIR)
    set(GEN "${NDS_GENERATED_DIR}")
else()
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/../generated)
endif()
if(NDS_BOOTSTRAP_FIRMWARE)
    set(FW_BANK_BODIES)
    set(FW_BANK_DISPATCH)
else()
    file(GLOB FW_BANK_BODIES CONFIGURE_DEPENDS "${GEN}/fw_*_[0-9][0-9].c")
    file(GLOB FW_BANK_DISPATCH CONFIGURE_DEPENDS "${GEN}/fw_*_dispatch.c")
endif()
list(SORT FW_BANK_BODIES)
if(NDS_RETAIL_BIOS_BANKS)
    set(RETAIL_BIOS_ARM9_SOURCES ${GEN}/arm9_bios.c ${GEN}/arm9_bios_dispatch.c)
    set(RETAIL_BIOS_ARM7_SOURCES ${GEN}/arm7_bios.c ${GEN}/arm7_bios_dispatch.c)
else()
    set(RETAIL_BIOS_ARM9_SOURCES)
    set(RETAIL_BIOS_ARM7_SOURCES)
endif()
list(SORT FW_BANK_DISPATCH)
set(SM64DS_BANK_SOURCES)
if(NDS_SM64DS_BANK_DIR)
    file(GLOB SM64DS_BANK_SOURCES CONFIGURE_DEPENDS
        "${NDS_SM64DS_BANK_DIR}/sm64ds_arm7_*.c"
        "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_*.c")
    list(SORT SM64DS_BANK_SOURCES)
    if(NOT SM64DS_BANK_SOURCES)
        message(FATAL_ERROR
            "NDS_SM64DS_BANK_DIR has no generated sm64ds bank sources")
    endif()
endif()
# Fold the singular variables and the list variables into one set of
# (bank dir, ROM SHA-1) groups. Every group is validated identically; the
# generated registry gates each group's banks behind its own SHA-1, so one
# runner binary serves exactly the cartridges it was configured for.
set(TITLE_GROUP_DIRS)
set(TITLE_GROUP_SHA1S)
if(NDS_TITLE_BANK_DIR)
    list(APPEND TITLE_GROUP_DIRS "${NDS_TITLE_BANK_DIR}")
    list(APPEND TITLE_GROUP_SHA1S "${NDS_TITLE_ROM_SHA1}")
endif()
if(NDS_TITLE_BANK_DIRS)
    list(LENGTH NDS_TITLE_BANK_DIRS _title_dirs_len)
    list(LENGTH NDS_TITLE_ROM_SHA1S _title_sha1s_len)
    if(NOT _title_dirs_len EQUAL _title_sha1s_len)
        message(FATAL_ERROR
            "NDS_TITLE_BANK_DIRS (${_title_dirs_len}) and "
            "NDS_TITLE_ROM_SHA1S (${_title_sha1s_len}) must be parallel "
            "lists of equal length")
    endif()
    list(APPEND TITLE_GROUP_DIRS ${NDS_TITLE_BANK_DIRS})
    list(APPEND TITLE_GROUP_SHA1S ${NDS_TITLE_ROM_SHA1S})
endif()

set(TITLE_BANK_BODIES)
set(TITLE_BANK_DISPATCH)
set(TITLE_BANK_SOURCES)
set(TITLE_GROUP_COUNT 0)
list(LENGTH TITLE_GROUP_DIRS TITLE_GROUP_COUNT)
if(TITLE_GROUP_COUNT GREATER 0)
    math(EXPR _title_last "${TITLE_GROUP_COUNT} - 1")
    foreach(_gi RANGE 0 ${_title_last})
        list(GET TITLE_GROUP_DIRS ${_gi} _group_dir)
        list(GET TITLE_GROUP_SHA1S ${_gi} _group_sha1)
        string(LENGTH "${_group_sha1}" _group_sha1_len)
        if(NOT _group_sha1_len EQUAL 40 OR _group_sha1 MATCHES "[^0-9a-f]")
            message(FATAL_ERROR
                "title bank group ${_gi}: ROM SHA-1 must be exactly 40 "
                "lowercase hex digits (got '${_group_sha1}')")
        endif()
        file(GLOB _group_bodies CONFIGURE_DEPENDS
            "${_group_dir}/*_[0-9][0-9].c")
        file(GLOB _group_dispatch CONFIGURE_DEPENDS
            "${_group_dir}/*_dispatch.c")
        list(SORT _group_bodies)
        list(SORT _group_dispatch)
        # Optional explicit registration priority. Runtime dispatch is
        # first-match-wins in registration order; the default order is this
        # alphabetical sort. A title may ship registration-order.txt in its
        # bank dir listing bank names (one per line, comments with #) that
        # must register FIRST, in the listed order; unlisted banks follow in
        # sorted order. Content validation still gates every row, so for
        # banks whose byte content differs this changes only which candidate
        # is CONSULTED first, never which code runs. It exists so a
        # whole-module bank (e.g. an ARM7 alias) can precede single-page
        # generation banks that would otherwise suppress its superblock
        # coalescing (see MPH, beads-0vo).
        set(_order_file "${_group_dir}/registration-order.txt")
        if(EXISTS "${_order_file}")
            file(STRINGS "${_order_file}" _order_names)
            set(_ordered)
            foreach(_name IN LISTS _order_names)
                string(STRIP "${_name}" _name)
                if(_name STREQUAL "" OR _name MATCHES "^#")
                    continue()
                endif()
                set(_want "${_group_dir}/${_name}_dispatch.c")
                list(FIND _group_dispatch "${_want}" _idx)
                if(_idx EQUAL -1)
                    message(FATAL_ERROR
                        "registration-order.txt names bank '${_name}' but "
                        "${_want} does not exist in the group")
                endif()
                list(APPEND _ordered "${_want}")
                list(REMOVE_ITEM _group_dispatch "${_want}")
            endforeach()
            list(INSERT _group_dispatch 0 ${_ordered})
        endif()
        if(NOT _group_bodies OR NOT _group_dispatch)
            message(FATAL_ERROR
                "title bank group ${_gi} (${_group_dir}) must contain "
                "generated bank body and dispatch sources")
        endif()
        set(TITLE_GROUP_${_gi}_SHA1 "${_group_sha1}")
        set(TITLE_GROUP_${_gi}_DISPATCH ${_group_dispatch})
        list(APPEND TITLE_BANK_BODIES ${_group_bodies})
        list(APPEND TITLE_BANK_DISPATCH ${_group_dispatch})
    endforeach()
    set(TITLE_BANK_SOURCES ${TITLE_BANK_BODIES} ${TITLE_BANK_DISPATCH})
endif()
set(NDS_PREBUILT_BANK_ARCHIVE "" CACHE FILEPATH
    "Developer reuse of an already validated bank archive with matching runtime ABI")
set(NDS_PREBUILT_BANK_ARCHIVE_SHA256 "" CACHE STRING
    "Required SHA256 of NDS_PREBUILT_BANK_ARCHIVE")
if(NDS_PREBUILT_BANK_ARCHIVE)
    if(NOT EXISTS "${NDS_PREBUILT_BANK_ARCHIVE}" OR NOT NDS_PREBUILT_BANK_ARCHIVE_SHA256)
        message(FATAL_ERROR "Prebuilt bank archive requires an existing file and expected SHA256")
    endif()
    file(SHA256 "${NDS_PREBUILT_BANK_ARCHIVE}" _bank_archive_sha256)
    if(NOT _bank_archive_sha256 STREQUAL NDS_PREBUILT_BANK_ARCHIVE_SHA256)
        message(FATAL_ERROR "Prebuilt bank archive SHA256 mismatch")
    endif()
    # A changed generated-code/compiler profile must never share a save-state
    # identity merely because the framework Git revision stayed unchanged.
    string(SUBSTRING "${_bank_archive_sha256}" 0 16 _bank_profile)
    string(APPEND NDS_BUILD_VARIANT "-banks${_bank_profile}")
    add_library(nds_banks STATIC IMPORTED)
    set_target_properties(nds_banks PROPERTIES IMPORTED_LOCATION "${NDS_PREBUILT_BANK_ARCHIVE}")
    message(STATUS "Reusing bank archive ${_bank_archive_sha256}; release inventory checks remain required")
else()
add_library(nds_banks STATIC
    ${RETAIL_BIOS_ARM9_SOURCES}
    ${RETAIL_BIOS_ARM7_SOURCES}
    ${GEN}/freebios_arm9.c
    ${GEN}/freebios_arm9_dispatch.c
    ${GEN}/freebios_arm7.c
    ${GEN}/freebios_arm7_dispatch.c
    ${FW_BANK_BODIES}
    ${FW_BANK_DISPATCH}
    ${SM64DS_BANK_SOURCES}
    ${TITLE_BANK_SOURCES})
if(NDS_REGIONS)
    target_sources(nds_banks PRIVATE src/region_thunks.c)
    set_source_files_properties(src/region_thunks.c PROPERTIES
        COMPILE_OPTIONS "-O2;-g0")
endif()
if(ANDROID OR NDS_SWITCH)
    # The NDK's default, and nothing in a bank indexes a host array by a guest
    # value: the only ones are the fixed register lists of block stores.
    target_compile_options(nds_banks PRIVATE -fno-stack-protector)
endif()
if(NDS_FLAT_ARM9_TIMING)
    target_compile_definitions(nds_banks PRIVATE NDS_FLAT_ARM9_TIMING=1)
endif()
ndsrecomp_limit_generated_compiles(nds_banks)
ndsrecomp_limit_link(nds_banks)
target_include_directories(nds_banks PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
    ${NDS_ARM_RECOMP_INCLUDE_DIRS}
    ${NDS_SM64DS_BANK_DIR}
    ${TITLE_GROUP_DIRS})
endif()
set_source_files_properties(
    ${RETAIL_BIOS_ARM9_SOURCES}
    ${RETAIL_BIOS_ARM7_SOURCES}
    ${GEN}/freebios_arm9.c ${GEN}/freebios_arm9_dispatch.c
    ${GEN}/freebios_arm7.c ${GEN}/freebios_arm7_dispatch.c
    ${FW_BANK_BODIES}
    ${FW_BANK_DISPATCH}
    ${SM64DS_BANK_SOURCES}
    ${TITLE_BANK_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-variable;-Wno-unused-but-set-variable")
# Generated bodies touch a dozen runtime globals per guest instruction
# (g_cpu, g_runtime_cycles, g_nds_fast_limit, g_insn_count, ...). Clang's
# PIE default reaches each through a GOT entry, which the linker relaxes to
# a separate `lea` before every access. The banks are linked into the
# runner itself, which defines all of them, so address them RIP-relative
# directly: -6% bank text and one instruction less per access. GCC already
# does this for PIE (copy relocations); ELF only, COFF has no GOT here.
set(NDS_GAME_BANK_COMPILE_OPTIONS "-w;-O2;-g0")
if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND NOT WIN32 AND NOT APPLE)
    list(APPEND NDS_GAME_BANK_COMPILE_OPTIONS "-fdirect-access-external-data")
endif()
# A shared runner (Android) builds the banks -fPIC, where clang ignores the
# flag above; declaring the runtime hidden gets the same direct access
# (src/bank_hidden_visibility.h).
if(ANDROID)
    list(APPEND NDS_GAME_BANK_COMPILE_OPTIONS
        "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/bank_hidden_visibility.h")
endif()
if(SM64DS_BANK_SOURCES AND NOT MSVC)
    # Game banks are on the hot path (the ARM7 runtime-RAM bank carries the
    # sound engine); boot correctness is gate-proven (G1/G2/G3), so compile
    # them optimized. -g0 keeps the large generated TUs cheap to link.
    set_source_files_properties(${SM64DS_BANK_SOURCES}
        PROPERTIES COMPILE_OPTIONS "${NDS_GAME_BANK_COMPILE_OPTIONS}")
endif()
if(TITLE_BANK_SOURCES AND NOT MSVC)
    set_source_files_properties(${TITLE_BANK_SOURCES}
        PROPERTIES COMPILE_OPTIONS "${NDS_GAME_BANK_COMPILE_OPTIONS}")
endif()

# Every immutable bank is CPU-specific even though both use one runtime ABI.
# Tell the C compiler which core owns each source so it can fold the emitted
# timing selection without changing generated C or the two-CPU scheduler.
set(ARM9_BANK_SOURCES ${RETAIL_BIOS_ARM9_SOURCES}
    ${GEN}/freebios_arm9.c ${GEN}/freebios_arm9_dispatch.c)
set(ARM7_BANK_SOURCES ${RETAIL_BIOS_ARM7_SOURCES}
    ${GEN}/freebios_arm7.c ${GEN}/freebios_arm7_dispatch.c)
set(SM64DS_ARM9_BANK_SOURCES)
set(SM64DS_HLE_PROFILE_SOURCES)
foreach(src IN LISTS FW_BANK_BODIES FW_BANK_DISPATCH)
    if(src MATCHES "/fw_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
    elseif(src MATCHES "/fw_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    endif()
endforeach()
foreach(src IN LISTS SM64DS_BANK_SOURCES)
    if(src MATCHES "sm64ds_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
        list(APPEND SM64DS_ARM9_BANK_SOURCES ${src})
        if(src MATCHES "/sm64ds_arm9_([0-9][0-9]|dispatch)\\.c$")
            list(APPEND SM64DS_HLE_PROFILE_SOURCES ${src})
        endif()
    elseif(src MATCHES "sm64ds_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    endif()
endforeach()
foreach(src IN LISTS TITLE_BANK_SOURCES)
    if(src MATCHES "([_/]|^)arm9_" OR src MATCHES "_arm9_")
        list(APPEND ARM9_BANK_SOURCES ${src})
    elseif(src MATCHES "([_/]|^)arm7_" OR src MATCHES "_arm7_")
        list(APPEND ARM7_BANK_SOURCES ${src})
    else()
        message(FATAL_ERROR
            "Cannot infer title-bank CPU from source name: ${src}. "
            "Include _arm9_ or _arm7_ in every bank name.")
    endif()
endforeach()
set_source_files_properties(${ARM9_BANK_SOURCES}
    PROPERTIES COMPILE_DEFINITIONS "NDS_STATIC_CPU=0")
set_source_files_properties(${ARM7_BANK_SOURCES}
    PROPERTIES COMPILE_DEFINITIONS "NDS_STATIC_CPU=1")

if(NDS_MKDS_PERFORMANCE)
    target_compile_definitions(execution_model_test PRIVATE NDS_MKDS_PERFORMANCE=1)
endif()
if(NDS_MPH_PERFORMANCE AND NDS_ARM9_DYNARMIC_ENABLED)
    target_compile_definitions(execution_model_test PRIVATE NDS_MPH_PERFORMANCE=1)
endif()
# The native adapter falls back to the faithful runtime, and never registers
# the rejected flat banks. Keep flat banks available for portable builds while
# avoiding a large unused native-build dependency.
if(NDS_MKDS_PERFORMANCE AND NOT NDS_ARM9_DYNARMIC_ENABLED)
    set(_perf_dispatch)
    set(_perf_sources)
    foreach(_bank mkds_perf_arm9 mkds_perf_arm9_itcm)
        set(_dispatch "${NDS_MKDS_PERFORMANCE_BANK_DIR}/${_bank}_dispatch.c")
        file(GLOB _bodies CONFIGURE_DEPENDS
            "${NDS_MKDS_PERFORMANCE_BANK_DIR}/${_bank}_[0-9][0-9].c")
        if(NOT EXISTS "${_dispatch}" OR NOT _bodies)
            message(FATAL_ERROR "Missing performance bank ${_bank}; generate with --flat-execution --validate-live-bytes")
        endif()
        file(READ "${_dispatch}" _dispatch_text)
        if(NOT _dispatch_text MATCHES "ndsrecomp-flat-aot-v3")
            message(FATAL_ERROR "Performance bank ${_bank} lacks flat-AOT identity")
        endif()
        list(APPEND _perf_dispatch "${_dispatch}")
        list(APPEND _perf_sources ${_bodies} "${_dispatch}")
    endforeach()
    add_library(nds_performance_banks STATIC ${_perf_sources})
    target_include_directories(nds_performance_banks PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t"
        ${NDS_ARM_RECOMP_INCLUDE_DIRS} "${NDS_MKDS_PERFORMANCE_BANK_DIR}")
    target_compile_definitions(nds_performance_banks PRIVATE NDS_STATIC_CPU=0)
    if(NOT MSVC)
        target_compile_options(nds_performance_banks PRIVATE -w -O2 -g0)
    endif()
    ndsrecomp_limit_generated_compiles(nds_performance_banks)
    ndsrecomp_limit_link(nds_performance_banks)
    set(_perf_identity "")
    foreach(_src IN LISTS _perf_sources)
        file(SHA256 "${_src}" _sha)
        string(APPEND _perf_identity "${_sha}")
    endforeach()
    string(SHA256 _perf_sha "${_perf_identity}")
    string(SUBSTRING "${_perf_sha}" 0 16 _perf_short)
    string(APPEND NDS_BUILD_VARIANT "-flat${_perf_short}")
endif()

if(NDS_ARM9_DYNARMIC_ENABLED)
    string(APPEND NDS_BUILD_VARIANT "-arm9-native-v2-timing2-dynarmica41c380-narrow-reads-v1")
    if(NDS_NATIVE_PRECISE_WRITES)
        string(APPEND NDS_BUILD_VARIANT "-physical-write-publication-v1")
    endif()
    if(NDS_NATIVE_CONTROL)
        string(APPEND NDS_BUILD_VARIANT "-native-control-v1")
    endif()
    if(NDS_ARM7_NATIVE)
        string(APPEND NDS_BUILD_VARIANT "-arm7-native-v1-timing2")
    endif()
    if(NDS_MPH_PERFORMANCE)
        string(APPEND NDS_BUILD_VARIANT "-mph-native-services-v1")
    endif()
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dynarmic-readonly-pages.patch" _nds_read_patch_sha)
    string(SUBSTRING "${_nds_read_patch_sha}" 0 12 _nds_read_patch_short)
    string(APPEND NDS_BUILD_VARIANT "-pages${_nds_read_patch_short}")
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dynarmic-cold-register-allocation.patch" _nds_alloc_patch_sha)
    string(SUBSTRING "${_nds_alloc_patch_sha}" 0 12 _nds_alloc_patch_short)
    string(APPEND NDS_BUILD_VARIANT "-alloc${_nds_alloc_patch_short}")
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dynarmic-prepared-blocks.patch" _nds_prepare_patch_sha)
    string(SUBSTRING "${_nds_prepare_patch_sha}" 0 12 _nds_prepare_patch_short)
    string(APPEND NDS_BUILD_VARIANT "-prepare${_nds_prepare_patch_short}")
    if(NDS_NATIVE_PUBLISHED_STORES)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/dynarmic-published-stores.patch" _nds_store_patch_sha)
        string(SUBSTRING "${_nds_store_patch_sha}" 0 12 _nds_store_patch_short)
        string(APPEND NDS_BUILD_VARIANT "-published-stores${_nds_store_patch_short}")
    endif()
    if(NDS_MKDS_PERFORMANCE)
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/src/mkds_native_preparation.inc" _nds_prepare_seed_sha)
        string(SUBSTRING "${_nds_prepare_seed_sha}" 0 12 _nds_prepare_seed_short)
        string(APPEND NDS_BUILD_VARIANT "-seed${_nds_prepare_seed_short}")
    endif()
endif()

# Build one registry translation unit from the configured dispatch filenames.
# This keeps game names and the number of overlay/runtime generations out of
# shared runner source. Every generated table is registered only after the
# exact configured ROM hash matches.
set(TITLE_BANK_REGISTRY
    "${CMAKE_CURRENT_BINARY_DIR}/title_bank_registry.cpp")
file(WRITE "${TITLE_BANK_REGISTRY}"
    "#include \"title_banks.h\"\n"
    "#include \"state.h\"\n"
    "#include \"execution_model.h\"\n"
    "#include <cstring>\n\n")
foreach(src IN LISTS _perf_dispatch)
    get_filename_component(_stem "${src}" NAME_WE)
    string(REGEX REPLACE "_dispatch$" "" _bank "${_stem}")
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "extern \"C\" const DispatchEntry g_dispatch_${_bank}[];\n"
        "extern \"C\" const unsigned g_dispatch_${_bank}_len;\n")
endforeach()
foreach(src IN LISTS TITLE_BANK_DISPATCH)
    get_filename_component(dispatch_stem "${src}" NAME_WE)
    string(REGEX REPLACE "_dispatch$" "" bank "${dispatch_stem}")
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "extern \"C\" const DispatchEntry g_dispatch_${bank}[];\n"
        "extern \"C\" const unsigned g_dispatch_${bank}_len;\n")
endforeach()
file(APPEND "${TITLE_BANK_REGISTRY}"
    "\nbool nds_register_configured_title_banks(const char* rom_sha1) {\n")
if(TITLE_BANK_DISPATCH)
    # One SHA-1 gate per configured bank group: only the group generated from
    # the exact inserted cartridge registers, so a multi-title runner never
    # selects another game's banks by address coincidence.
    # Groups accumulate rather than return on the first match. Several groups
    # may legitimately carry the SAME ROM SHA-1 -- that is how one cartridge
    # gets banks from more than one generated directory (e.g. the main image in
    # one, an ahead-of-time overlay bank in another, without regenerating or
    # polluting either tree). Returning on the first match silently dropped
    # every later group: its nds_register_dispatch call was emitted but sat
    # after an unconditional return, so the banks linked, the registry reported
    # success, and the rows were simply never in the dispatch list.
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "    if (!rom_sha1) return false;\n"
        "    bool registered = false;\n")
    math(EXPR _title_last "${TITLE_GROUP_COUNT} - 1")
    foreach(_gi RANGE 0 ${_title_last})
        file(APPEND "${TITLE_BANK_REGISTRY}"
            "    if (std::strcmp(rom_sha1, "
            "\"${TITLE_GROUP_${_gi}_SHA1}\") == 0) {\n")
        if(NDS_MKDS_PERFORMANCE AND NOT NDS_ARM9_DYNARMIC_ENABLED AND TITLE_GROUP_${_gi}_SHA1 STREQUAL "691e00d9a5dd80b04f80cc7559503e8b06848785")
            file(APPEND "${TITLE_BANK_REGISTRY}" "        if (nds_performance_execution()) {\n")
            foreach(_bank mkds_perf_arm9 mkds_perf_arm9_itcm)
                file(APPEND "${TITLE_BANK_REGISTRY}"
                    "            nds_register_dispatch(NDS_ARM9, g_dispatch_${_bank}, g_dispatch_${_bank}_len, 0xFFFF0000u);\n")
            endforeach()
            file(APPEND "${TITLE_BANK_REGISTRY}" "        }\n")
        endif()
        foreach(src IN LISTS TITLE_GROUP_${_gi}_DISPATCH)
            get_filename_component(dispatch_stem "${src}" NAME_WE)
            string(REGEX REPLACE "_dispatch$" "" bank "${dispatch_stem}")
            if(bank MATCHES "(^|_)arm9($|_)")
                set(bank_cpu "NDS_ARM9")
                set(bank_mask "0xFFFF0000u")
            elseif(bank MATCHES "(^|_)arm7($|_)")
                set(bank_cpu "NDS_ARM7")
                set(bank_mask "0x00000000u")
            else()
                message(FATAL_ERROR
                    "Cannot infer title-bank CPU from dispatch name: ${bank}")
            endif()
            file(APPEND "${TITLE_BANK_REGISTRY}"
                "        nds_register_dispatch(${bank_cpu}, "
                "g_dispatch_${bank}, g_dispatch_${bank}_len, ${bank_mask});\n")
        endforeach()
        file(APPEND "${TITLE_BANK_REGISTRY}"
            "        registered = true;\n"
            "    }\n")
    endforeach()
    file(APPEND "${TITLE_BANK_REGISTRY}" "    return registered;\n")
else()
    file(APPEND "${TITLE_BANK_REGISTRY}"
        "    (void)rom_sha1;\n"
        "    return false;\n")
endif()
file(APPEND "${TITLE_BANK_REGISTRY}" "}\n")

# The same tables, by bank name, for code that reads their validation copies
# (release_recipe.cpp rebuilds a release's code from them).
file(APPEND "${TITLE_BANK_REGISTRY}"
    "\nvoid nds_visit_configured_title_banks(const char* rom_sha1,\n"
    "        NdsTitleBankVisitor visit, void* context) {\n"
    "    if (!rom_sha1 || !visit) return;\n")
if(TITLE_BANK_DISPATCH)
    math(EXPR _title_last "${TITLE_GROUP_COUNT} - 1")
    foreach(_gi RANGE 0 ${_title_last})
        file(APPEND "${TITLE_BANK_REGISTRY}"
            "    if (std::strcmp(rom_sha1, "
            "\"${TITLE_GROUP_${_gi}_SHA1}\") == 0) {\n")
        foreach(src IN LISTS TITLE_GROUP_${_gi}_DISPATCH)
            get_filename_component(dispatch_stem "${src}" NAME_WE)
            string(REGEX REPLACE "_dispatch$" "" bank "${dispatch_stem}")
            file(APPEND "${TITLE_BANK_REGISTRY}"
                "        visit(\"${bank}\", g_dispatch_${bank}, "
                "g_dispatch_${bank}_len, context);\n")
        endforeach()
        file(APPEND "${TITLE_BANK_REGISTRY}" "    }\n")
    endforeach()
endif()
file(APPEND "${TITLE_BANK_REGISTRY}" "}\n")

# SHA-1 helper (reused from the recompiler support lib).
add_library(nds_support STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support/sha1.cpp)
target_include_directories(nds_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)

# Vendored libslirp 4.8.0 (BSD-3-Clause), built via melonDS's own hand-written
# CMakeLists.txt (not upstream's meson.build, which wants real GLib2 -- see
# docs/adr-melonds-wifi-vendoring.md §9). That CMakeLists ships its own glib
# shim (glib/glib.c, not real GLib) and already wires ws2_32/iphlpapi on
# WIN32 internally, so no extra link setup is needed beyond depending on the
# `slirp` target it defines. cmake_minimum_required(VERSION 3.16) there is
# satisfied by this project's own C:\msys64\mingw64\bin\cmake.exe (4.2.2,
# verified by direct invocation, not assumed); __WIN32__ (which
# Net_Slirp.h/.cpp guard socket includes on) is defined by this mingw-w64
# installation's own g++ (verified via `g++ -dM -E -`, not assumed).
add_subdirectory(vendor/melonds/net/libslirp EXCLUDE_FROM_ALL)
if(NDS_SWITCH)
    # The POSIX headers newlib lacks (sys/uio.h, net/if.h, ...).
    target_include_directories(slirp PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/switch/include")
endif()
if(NOT MSVC)
    # libslirp's own CMakeLists.txt does not set its own warning posture, so
    # it inherits this project's top-level -Wall -Wextra (add_compile_options
    # is directory-scoped and propagates into add_subdirectory'd targets).
    # Same "don't edit vendored code to satisfy our own warning flags"
    # rationale as the GPU3D/Wifi/net -w suppressions below, applied to a
    # separate CMake target instead of a source-file property since libslirp
    # builds as its own target (`slirp`), not as sources listed directly in
    # nds_runner.
    target_compile_options(slirp PRIVATE -w)
endif()

# The runner: runtime ABI + DS bus + CP15 + driver.
# The portable ARMv4T/v5TE core (decoders + IR + the Tier-3 interpreter).
add_library(nds_armv4t STATIC ${NDS_ARM_RECOMP_SOURCES})
target_include_directories(nds_armv4t PUBLIC
    ${NDS_ARM_RECOMP_INCLUDE_DIRS})

# On Android the runner is libnds_runner.so, which SDL's Java glue loads and
# enters through SDL_main (src/main.cpp); the APK packages it.
if(ANDROID)
    set(NDS_RUNNER_TARGET_KIND add_library)
    set(NDS_RUNNER_TARGET_TYPE SHARED)
else()
    set(NDS_RUNNER_TARGET_KIND add_executable)
    set(NDS_RUNNER_TARGET_TYPE "")
endif()
cmake_language(CALL ${NDS_RUNNER_TARGET_KIND} nds_runner ${NDS_RUNNER_TARGET_TYPE}
    src/arm9_native.cpp
    src/runtime_arm.cpp
    src/execution_region.cpp
    src/execution_model.cpp
    # Out-of-line runtime_tick / runtime_should_yield / runtime_unwinding for
    # live shards published before those became header inlines. Must stay a
    # separate TU: it defines NDS_RUNTIME_ABI_SHIMS to suppress the inlines.
    src/runtime_abi_shims.cpp
    src/savestate.cpp
    src/savestate_slots.cpp
    src/live_overlay.cpp
    src/live_overlay_platform.cpp
    src/battery_save.cpp
    src/save_blocks.cpp
    src/firmware_state.cpp
    src/generated_firmware.cpp
    src/firmware_user_settings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/freebios/freebios_images.cpp
    src/bus.cpp
    src/cart_backup.cpp
    src/cp15.cpp
    src/direct_boot.cpp
    src/io.cpp
    src/wifi_net.cpp
    src/network_savestate_guard.cpp
    src/net/net_ring.cpp
    src/net/net_classify.cpp
    src/net/net_capture.cpp
    src/net/net_pcap.cpp
    src/net/net_sanitize.cpp
    src/net/net_replay.cpp
    src/net/wfc_provider.cpp
    src/net/wfc_local_server.cpp
    src/net/mp_wire.cpp
    src/net/mp_reliable.cpp
    src/net/mp_link.cpp
    src/net/mp_beacon.cpp
    src/net/netplay_chat.cpp
    src/spu.cpp
    src/vram.cpp
    src/gpu2d.cpp
    src/gpu3d.cpp
    src/gpu3d_interp.cpp
    src/gpu3d_queue.cpp
    src/gpu3d_gxstream.cpp
    src/title_patches.cpp
    src/title_settings.cpp
    src/title_menu.cpp
    src/title_presence.cpp
    src/title_progress.cpp
    src/title_dls.cpp
    src/discord_rpc.cpp
    src/title_save.cpp
    src/close_prompt.cpp
    ${NDS_TIER3_SOURCE}
    src/coverage_manifest.cpp
    src/diagnostics.cpp
    src/dispatch_timing.cpp
    src/emu_profile.cpp
    src/pc_profile.cpp
    src/host_prof_ring.cpp
    src/host_unwind_x64.cpp
    src/host_profile.cpp
    src/guest_job_profile.cpp
    src/host_info.cpp
    src/perf_governor.cpp
    src/profile_report.cpp
    src/scheduler.cpp
    src/debug_server.cpp
    src/frontend_config.cpp
    src/settings_writer.cpp
    src/player_launch.cpp
    src/rom_folder.cpp
    src/rom_store.cpp
    src/release_recipe.cpp
    src/progress.cpp
    src/log_file.cpp
    src/screenshot.cpp
    src/relative_mouse_touch.cpp
    src/frontend.cpp
    src/chat_overlay.cpp
    src/status_icon.cpp
    src/touch_buttons.cpp
    src/rom_icon.cpp
    src/rom_title.cpp
    src/cpu_render_handoff.cpp
    src/main.cpp
    src/runtime_exports.def
    "${TITLE_BANK_REGISTRY}"
    vendor/melonds/GPU3D.cpp
    vendor/melonds/GPU3D_Soft.cpp
    vendor/melonds/Savestate.cpp
    # Vendored melonDS Wifi device model + net glue (GPL-3.0-or-later),
    # tag 1.0rc commit e3fa6f4224e0d706df3ee262ae41cfb0deadc593, patched per
    # vendor/melonds/patches/ (WifiAP.cpp AP identity + net-ring hooks;
    # Wifi.cpp net-ring hooks; Net_Slirp.cpp non-blocking poll). Wired to
    # bus.cpp/scheduler.cpp via src/wifi_net.cpp, which is now the sole
    # Wi-Fi device model -- the hand-written src/wifi.cpp was retired.
    # Net_PCap.cpp is added below, gated behind NDS_ENABLE_PCAP_BACKEND.
    vendor/melonds/Wifi.cpp
    vendor/melonds/WifiAP.cpp
    vendor/melonds/net/Net.cpp
    vendor/melonds/net/PacketDispatcher.cpp
    vendor/melonds/net/Net_Slirp.cpp)
set_target_properties(nds_runner PROPERTIES ENABLE_EXPORTS ON)
if(NDS_SWITCH)
    # newlib has pthreads in libc: no library to find.
    add_library(Threads::Threads INTERFACE IMPORTED)
    target_sources(nds_runner PRIVATE
        src/switch/platform.cpp src/switch/profiler.cpp
        src/switch/runtime_stubs.c)
    target_include_directories(nds_runner PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/switch/include")
    # src/switch/platform.cpp says why.
    target_link_options(nds_runner PRIVATE
        -Wl,--wrap=pthread_create -Wl,--wrap=pthread_detach
        -Wl,--wrap=rename -Wl,--wrap=abort
        -Wl,--wrap=threadCreate -Wl,--wrap=threadClose)
    set(NDS_SWITCH_HOT_ORDER "" CACHE FILEPATH
        "Section order from tools/switch_hot_order.py, or empty")
    if(NDS_SWITCH_HOT_ORDER)
        target_link_options(nds_runner PRIVATE
            "-Wl,--section-ordering-file=${NDS_SWITCH_HOT_ORDER}")
        set_property(TARGET nds_runner APPEND PROPERTY
            LINK_DEPENDS "${NDS_SWITCH_HOT_ORDER}")
    endif()
else()
    find_package(Threads REQUIRED)
endif()
target_link_libraries(nds_runner PRIVATE Threads::Threads)
if(NDS_MPH_MATH_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mph_math.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_MPH_MATH_HLE=1)
endif()
message(STATUS "MPH math implementation: ${NDS_MPH_MATH_IMPLEMENTATION}")
if(NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mph_submit.cpp)
    # Do not invalidate/recompile ROM-derived banks for a runner-only service.
    set_property(SOURCE src/main.cpp src/runtime_arm.cpp src/arm9_native.cpp src/debug_server.cpp src/io.cpp src/gpu3d.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_MPH_SUBMIT_HLE=1>")
endif()
message(STATUS "MPH submit implementation: ${NDS_MPH_SUBMIT_IMPLEMENTATION}")
if(NDS_GX_COMMAND_CACHE OR NDS_MPH_SUBMIT_IMPLEMENTATION STREQUAL "HLE")
    # Shared device work; independent of any title-specific CPU replacement.
    set_property(SOURCE src/io.cpp src/gpu3d.cpp src/debug_server.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,nds_runner>:NDS_GX_COMMAND_CACHE=1>")
endif()
if(NDS_MKDS_IMPLEMENTATION STREQUAL "HLE")
    target_sources(nds_runner PRIVATE src/hle_mkds.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_MKDS_HLE=1
        NDS_MKDS_HLE_GROUP_MASK=${NDS_MKDS_HLE_GROUP_MASK})
    if(NDS_MKDS_STREAM_IMPLEMENTATION STREQUAL "HLE")
        target_sources(nds_runner PRIVATE src/hle_mkds_stream.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_MKDS_STREAM_HLE=1)
    endif()
    if(NDS_MKDS_CARD_PIO_IMPLEMENTATION STREQUAL "HLE")
        target_sources(nds_runner PRIVATE src/hle_mkds_card_pio.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_MKDS_PIO_HLE=1)
    endif()
endif()
message(STATUS "MKDS implementation: ${NDS_MKDS_IMPLEMENTATION}")
message(STATUS "MKDS card PIO implementation: ${NDS_MKDS_CARD_PIO_IMPLEMENTATION}")
# The .exe's own icon (Explorer, taskbar before the window opens, Alt-Tab) on
# Windows: the cartridge banner icon of NDS_EXE_ICON_ROM, converted at build
# time. The window icon is applied at run time from the loaded ROM instead
# (src/rom_icon.cpp), on every platform.
set(NDS_EXE_ICON_ROM "" CACHE FILEPATH
    "ROM (.nds or unpacked folder) whose banner icon becomes the Windows .exe icon (empty = none)")
# What the banner is read from: the file, or an unpacked folder's banner.bin.
if(IS_DIRECTORY "${NDS_EXE_ICON_ROM}")
    set(_nds_banner_source "${NDS_EXE_ICON_ROM}/banner.bin"
        "${NDS_EXE_ICON_ROM}/header.bin")
else()
    set(_nds_banner_source "${NDS_EXE_ICON_ROM}")
endif()
if(WIN32 AND NDS_EXE_ICON_ROM AND EXISTS "${NDS_EXE_ICON_ROM}")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    enable_language(RC)
    set(_nds_ico "${CMAKE_CURRENT_BINARY_DIR}/nds_icon.ico")
    set(_nds_rc "${CMAKE_CURRENT_BINARY_DIR}/nds_icon.rc")
    add_custom_command(
        OUTPUT "${_nds_ico}" "${_nds_rc}"
        COMMAND "${Python3_EXECUTABLE}" -I
                "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_nds_icon.py"
                "${NDS_EXE_ICON_ROM}" "${_nds_ico}" "${_nds_rc}"
        DEPENDS ${_nds_banner_source}
                "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_nds_icon.py"
                "${CMAKE_CURRENT_LIST_DIR}/../tools/nds_folder.py"
        COMMENT "Converting the cartridge banner icon to an .exe icon")
    target_sources(nds_runner PRIVATE "${_nds_rc}")
    set_source_files_properties("${_nds_rc}" PROPERTIES OBJECT_DEPENDS "${_nds_ico}")
endif()

# The game's name in every banner language, from the same ROM, for the window
# title and the player's dialogs (src/rom_title.cpp). Without a ROM they fall
# back to [game].name.
if(NDS_EXE_ICON_ROM AND EXISTS "${NDS_EXE_ICON_ROM}")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(_nds_titles "${CMAKE_CURRENT_BINARY_DIR}/nds_rom_titles.generated.h")
    add_custom_command(
        OUTPUT "${_nds_titles}"
        COMMAND "${Python3_EXECUTABLE}" -I
                "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_nds_title.py"
                "${NDS_EXE_ICON_ROM}" "${_nds_titles}"
        DEPENDS ${_nds_banner_source}
                "${CMAKE_CURRENT_LIST_DIR}/../tools/gen_nds_title.py"
                "${CMAKE_CURRENT_LIST_DIR}/../tools/nds_folder.py"
        COMMENT "Reading the game's names from the cartridge banner")
    set_source_files_properties(src/rom_title.cpp
        PROPERTIES COMPILE_DEFINITIONS
        "NDS_ROM_TITLES_HEADER=\"${_nds_titles}\""
        OBJECT_DEPENDS "${_nds_titles}")
endif()

# Title-owned handlers for hooks baked into title banks by
# `nds_recompile --hooks` (docs/midasm-hooks.md). A bank generated with hooks
# references its handlers by name, so leaving them out fails at link time
# rather than at run time. Sources compile only into nds_runner, never into
# the bank archive, so editing a handler does not rebuild any bank.
set(NDS_TITLE_HOOK_SOURCES "" CACHE STRING
    "Semicolon list of C/C++ sources defining title hook handlers")
if(NDS_TITLE_HOOK_SOURCES)
    foreach(_hook_source IN LISTS NDS_TITLE_HOOK_SOURCES)
        if(NOT IS_ABSOLUTE "${_hook_source}" OR NOT EXISTS "${_hook_source}")
            message(FATAL_ERROR
                "NDS_TITLE_HOOK_SOURCES entry '${_hook_source}' must be an "
                "existing absolute path")
        endif()
    endforeach()
    target_sources(nds_runner PRIVATE ${NDS_TITLE_HOOK_SOURCES})
    list(LENGTH NDS_TITLE_HOOK_SOURCES _hook_source_count)
    message(STATUS "Title hook sources: ${_hook_source_count}")
endif()

# Online lobbies for local wireless:
# ICE through a TURN relay (libjuice) and Discord sign-in for the lobby
# server (recomp-net's auth.h). recomp-net is a sibling checkout (or
# RECOMP_NET_ROOT); only its account module and the libjuice it builds are
# used.
option(NDS_ONLINE "Online lobbies for local wireless (needs recomp-net)" OFF)
if(NDS_ONLINE)
    if(DEFINED ENV{RECOMP_NET_ROOT})
        set(NDS_RECOMP_NET_ROOT_DEFAULT "$ENV{RECOMP_NET_ROOT}")
    else()
        set(NDS_RECOMP_NET_ROOT_DEFAULT "${CMAKE_CURRENT_LIST_DIR}/../../../recomp-net")
    endif()
    set(NDS_RECOMP_NET_ROOT "${NDS_RECOMP_NET_ROOT_DEFAULT}" CACHE PATH
        "Path to the recomp-net checkout (NDS_ONLINE)")
    if(NOT EXISTS "${NDS_RECOMP_NET_ROOT}/include/recomp_net/auth.h")
        message(FATAL_ERROR "NDS_ONLINE needs recomp-net at NDS_RECOMP_NET_ROOT "
            "(${NDS_RECOMP_NET_ROOT}); clone "
            "https://github.com/RetroPortingToolKit/recomp-net there")
    endif()
    # libjuice first, the release recomp-net pins, so that its TURN server
    # stays in: ice_link_test relays through it on 127.0.0.1. recomp-net's
    # own FetchContent of it (NO_SERVER forced on) then finds it populated.
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(NO_TESTS ON CACHE BOOL "" FORCE)
    set(NO_SERVER OFF CACHE BOOL "" FORCE)
    set(USE_NETTLE OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        libjuice
        URL https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.2.tar.gz
        URL_HASH SHA256=75159867c4a5a689a6559e11aa0d30c9eba12ce73a4ae3d898b521467e1f635d)
    FetchContent_MakeAvailable(libjuice)
    set(RNET_ENABLE_ICE ON CACHE BOOL "" FORCE)
    set(RNET_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(RNET_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(RNET_BUILD_MODULE OFF CACHE BOOL "" FORCE)
    add_subdirectory("${NDS_RECOMP_NET_ROOT}" "${CMAKE_BINARY_DIR}/recomp-net"
                     EXCLUDE_FROM_ALL)
    target_sources(nds_runner PRIVATE
        src/net/ice_link.cpp
        src/net/lobby_json.cpp
        src/net/lobby_ws.cpp
        src/net/online_lobby.cpp
        src/netplay_menu.cpp)
    if(ANDROID)
        # recomp-net's browser launcher needs xdg-open: use SDL's instead.
        target_sources(nds_runner PRIVATE src/net/open_url_android.cpp)
    endif()
    if(NDS_SWITCH)
        target_sources(nds_runner PRIVATE src/switch/online_shims.c)
        # The POSIX headers newlib lacks, and what it hides from strict C11.
        foreach(_target IN ITEMS recomp_net juice-static)
            target_include_directories(${_target} PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/src/switch/include")
            target_compile_definitions(${_target} PRIVATE _GNU_SOURCE)
        endforeach()
        target_compile_definitions(juice-static PRIVATE
            pipe=nds_switch_pipe poll=nds_switch_poll)
        # Its sources count on other headers to bring these in.
        target_compile_options(recomp_net PRIVATE
            "SHELL:-include sys/socket.h" "SHELL:-include arpa/inet.h")
    endif()
    target_link_libraries(nds_runner PRIVATE recomp_net Libjuice::Libjuice)
    target_include_directories(nds_runner PRIVATE
        "${NDS_RECOMP_NET_ROOT}/include")
    target_compile_definitions(nds_runner PRIVATE NDS_ONLINE=1)
    message(STATUS "Online lobbies: on (recomp-net ${NDS_RECOMP_NET_ROOT})")
endif()
# The companion app (src/companion.h): recomp-companion's rcomp client, a
# pairing row in the runtime settings and its QR code over the game. The
# checkout is a sibling of ndsrecomp (a title's ext/recomp-companion) or
# NDS_RCOMP_ROOT; [companion] in the game config names the server.
option(NDS_COMPANION "Companion app client (needs recomp-companion)" OFF)
if(NDS_COMPANION)
    set(NDS_RCOMP_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../recomp-companion"
        CACHE PATH "Path to the recomp-companion checkout (NDS_COMPANION)")
    if(NOT EXISTS "${NDS_RCOMP_ROOT}/client/include/rcomp/rcomp.h")
        message(FATAL_ERROR "NDS_COMPANION needs recomp-companion at "
            "NDS_RCOMP_ROOT (${NDS_RCOMP_ROOT})")
    endif()
    if(NDS_SWITCH)
        # The portlibs' libcurl, on the console's own TLS and certificates.
        set(RCOMP_WITH_CURL ON CACHE STRING "" FORCE)
    endif()
    add_subdirectory("${NDS_RCOMP_ROOT}/client"
                     "${CMAKE_BINARY_DIR}/recomp-companion" EXCLUDE_FROM_ALL)
    target_sources(nds_runner PRIVATE src/companion.cpp)
    target_link_libraries(nds_runner PRIVATE rcomp::rcomp)
    target_compile_definitions(nds_runner PRIVATE NDS_COMPANION=1)
    message(STATUS "Companion app: on (recomp-companion ${NDS_RCOMP_ROOT})")
endif()
ndsrecomp_limit_link(nds_runner)
if(NDS_REGIONS)
    target_compile_definitions(nds_runner PRIVATE NDS_REGIONS=1)
endif()
if(NDS_FLAT_ARM9_TIMING)
    # What the banks' memory runs call (mem_run_access.h).
    target_compile_definitions(nds_runner PRIVATE NDS_FLAT_ARM9_TIMING=1)
endif()
if(NDS_RUNNER_THINLTO)
    target_compile_options(nds_runner PRIVATE
        "$<$<COMPILE_LANGUAGE:C,CXX>:-flto=thin>")
    target_link_options(nds_runner PRIVATE -flto=thin)
    # Windows links with lld already, and Apple's linker does it too.
    if(UNIX AND NOT APPLE)
        target_link_options(nds_runner PRIVATE -fuse-ld=lld -Wl,--thinlto-jobs=8)
    endif()
endif()
if(NDS_CLANG_PROFILE_LIST)
    foreach(_target IN ITEMS nds_runner nds_banks)
        target_compile_options(${_target} PRIVATE -fprofile-generate
            "-fprofile-list=${NDS_CLANG_PROFILE_LIST}")
    endforeach()
    target_compile_definitions(nds_runner PRIVATE NDS_CLANG_PROFILE_GENERATE=1)
    target_link_options(nds_runner PRIVATE -fprofile-generate)
elseif(NDS_CLANG_PROFILE)
    # Code that changed since the profile, or never ran in it, is built as
    # without one.
    foreach(_target IN ITEMS nds_runner nds_banks)
        target_compile_options(${_target} PRIVATE
            "-fprofile-use=${NDS_CLANG_PROFILE}"
            -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
            -Wno-backend-plugin)
    endforeach()
endif()
if(NDS_FUNCTION_ORDER_FILE)
    # Names come and go with the banks: a missing one is not an error.
    target_link_options(nds_runner PRIVATE
        "-Wl,--symbol-ordering-file=${NDS_FUNCTION_ORDER_FILE}"
        -Wl,--no-warn-symbol-ordering)
    set_property(TARGET nds_runner APPEND PROPERTY
        LINK_DEPENDS "${NDS_FUNCTION_ORDER_FILE}")
endif()
if(NDS_CORE_IPO)
    # Do not enable global IPO: imported banks, the native SDK and slirp keep
    # their existing object/archive identities. Exported runtime ABI stays on.
    foreach(_nds_core_target IN ITEMS nds_runner nds_armv4t nds_support)
        set_property(TARGET ${_nds_core_target} PROPERTY
            INTERPROCEDURAL_OPTIMIZATION TRUE)
        # Override CMake's GCC -flto=auto with the declared two-worker budget.
        target_compile_options(${_nds_core_target} PRIVATE -flto=2)
    endforeach()
    target_link_options(nds_runner PRIVATE -flto=2)
endif()
option(NDS_CXX_LTO
    "GCC: link-time optimization of the runner's own C++ (the C can have another compiler)"
    OFF)
if(NDS_CXX_LTO)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR NDS_CORE_IPO)
        message(FATAL_ERROR "NDS_CXX_LTO needs g++, and NDS_CORE_IPO off")
    endif()
    target_compile_options(nds_runner PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:-flto=auto>")
    target_link_options(nds_runner PRIVATE -flto=4 -O3)
endif()
if(NOT NDS_PGO_MODE STREQUAL "OFF")
    if(MSVC)
        message(FATAL_ERROR "NDS_PGO_MODE currently supports GCC/MinGW only")
    endif()
    if(NOT NDS_PGO_MODE STREQUAL "GENERATE" AND
       NOT NDS_PGO_MODE STREQUAL "USE")
        message(FATAL_ERROR "NDS_PGO_MODE must be OFF, GENERATE, or USE")
    endif()

    # A compiler cache must not stand between the profile data and the
    # optimized objects. ccache's handling of -fprofile-use inputs is not
    # something a release artifact should depend on, so PGO builds always
    # compile directly.
    if(NOT NDSRECOMP_COMPILER_CACHE STREQUAL "OFF")
        message(FATAL_ERROR
            "NDS_PGO_MODE=${NDS_PGO_MODE} requires "
            "-DNDSRECOMP_COMPILER_CACHE=OFF so profile data, not a cache "
            "hit, decides each object")
    endif()

    # Deliberately no -fprofile-dir. On mingw-gcc 15.2 it mangles the object
    # directory into a nested path under the profile directory (prof/C~/Users/
    # .../objdir/x.gcda); for this tree's path depth gcc cannot create it and
    # reports "Cannot create directory ... Skip", writing no profile at all.
    # Verified empirically 2026-08-27. So profiles stay beside the object
    # files, which makes the build directory the profile store: the GENERATE
    # and USE phases MUST run in the same build directory. That is also the
    # cheap path, because PGO flags are private to nds_runner and switching
    # modes in place never recompiles a generated bank TU.
    #
    # gcc derives the profile name from the object file name, so the two
    # phases must also produce identically named objects. Reconfiguring one
    # build directory satisfies that automatically.

    if(NDS_PGO_MODE STREQUAL "GENERATE")
        # Instrument only runner-owned host code. Generated ARM banks and
        # portable support libraries remain byte-for-byte baseline objects,
        # so switching modes in place never recompiles a bank TU.
        # -fprofile-update=atomic is required: the runner counts from the
        # emulation, audio and presentation threads at once, and mingw-gcc's
        # non-atomic counters lose and corrupt updates under that.
        target_compile_options(nds_runner PRIVATE
            -fprofile-generate -fprofile-update=atomic)
        target_link_options(nds_runner PRIVATE -fprofile-generate)
        if(NDS_CORE_IPO)
            target_link_options(nds_runner PRIVATE -fprofile-update=atomic)
        endif()
    else()
        # -fprofile-use with no profile data present is not an error: gcc
        # warns under -Wmissing-profile and still exits 0, so an untrained
        # tree would quietly produce a binary with none of the optimization
        # the release is being labelled with. Verified empirically on
        # mingw-gcc 15.2. Refuse to configure instead.
        file(GLOB_RECURSE _nds_pgo_probe
            "${CMAKE_CURRENT_BINARY_DIR}/*.gcda")
        list(LENGTH _nds_pgo_probe _nds_pgo_count)
        if(_nds_pgo_count EQUAL 0)
            if(NDS_PGO_REQUIRE_PROFILE)
                message(FATAL_ERROR
                    "NDS_PGO_MODE=USE found no .gcda profile data under "
                    "${CMAKE_CURRENT_BINARY_DIR}. Configure this same build "
                    "directory with NDS_PGO_MODE=GENERATE, build it, run the "
                    "training route, then reconfigure with USE. Set "
                    "-DNDS_PGO_REQUIRE_PROFILE=OFF only to deliberately "
                    "accept an untrained binary.")
            endif()
            message(WARNING
                "NDS_PGO_MODE=USE with no profile data: this binary will not "
                "actually be profile-optimized")
        else()
            message(STATUS
                "ndsrecomp: PGO USE with ${_nds_pgo_count} profile file(s)")
        endif()
        # -fprofile-correction is required, not defensive: the runner updates
        # counters from the emulation, audio and presentation threads, and
        # mingw-gcc profile output under threads is inconsistent often enough
        # that gcc would otherwise reject the profile outright.
        # -Wmissing-profile keeps per-TU training gaps visible in the log
        # rather than silent.
        target_compile_options(nds_runner PRIVATE
            -fprofile-use -fprofile-correction -Wmissing-profile)
        if(NDS_PGO_PARTIAL_TRAINING)
            # The training routes cover attract, FMV and one adventure route.
            # Without this, every function they never reach - multiplayer,
            # wifi, the settings menus - is treated as cold and size-
            # optimized, so a narrow training set would pessimize everything
            # it did not visit.
            target_compile_options(nds_runner PRIVATE
                -fprofile-partial-training)
        endif()
        target_link_options(nds_runner PRIVATE -fprofile-use)
        if(NDS_CORE_IPO)
            # LTO performs optimization at link time too. Keep the selected
            # PGO policy there, including normal treatment of untrained code.
            target_link_options(nds_runner PRIVATE -fprofile-correction)
            if(NDS_PGO_PARTIAL_TRAINING)
                target_link_options(nds_runner PRIVATE -fprofile-partial-training)
            endif()
        endif()
    endif()
endif()
if(NDS_PROFILE_MEM_TIMING)
    # Keep the production memory-timing helper object unchanged. Only the
    # helper implementation and passive query command see the census define.
    set_property(SOURCE src/bus.cpp src/debug_server.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_MEM_TIMING=1)
endif()
if(NDS_PROFILE_HLE_HEAT)
    # Only title ARM9 sources can contain the selected wrappers/descriptors.
    # Do not force the hundreds of unrelated firmware-bank TUs to rebuild for
    # a default-off profiling experiment.
    set_property(SOURCE ${SM64DS_HLE_PROFILE_SOURCES} APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_HLE_HEAT=1)
    set_property(SOURCE src/main.cpp src/runtime_arm.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS NDS_PROFILE_HLE_HEAT=1)
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_ACCELERATED_RENDERER STREQUAL "PLUME")
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/NdsPlume.cmake")
    nds_add_plume_renderer(nds_runner)
elseif(NDS_ENABLE_COMPUTE_RENDERER)
    if(NDS_ACCELERATED_RENDERER STREQUAL "OPENGL")
        target_sources(nds_runner PRIVATE vendor/melonds/GPU3D_OpenGL.cpp
            src/melonds_compute/CaptureReference.cpp
            src/melonds_compute/TextureUpscaleStub.cpp)
        target_compile_definitions(nds_runner PRIVATE NDS_USE_NATIVE_GL=1 OGLRENDERER_ENABLED=1)
    else()
        target_sources(nds_runner PRIVATE vendor/melonds/GPU3D_Compute.cpp
            src/melonds_compute/TextureUpscale.cpp)
    endif()
    target_sources(nds_runner PRIVATE
        vendor/melonds/GPU3D_Texcache.cpp
        vendor/melonds/GPU3D_TexcacheOpenGL.cpp
        src/melonds_compute/GPU_OpenGL.cpp
        src/melonds_compute/PlatformCompute.cpp
        src/melonds_compute/ComputeHost.cpp
        vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c
        vendor/melonds/xxhash/xxhash.c)
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_COMPUTE_RENDERER=1
        MELONDS_GL_HEADER="glad/glad.h")
else()
    target_sources(nds_runner PRIVATE
        src/melonds_compute/TextureUpscaleStub.cpp)
endif()
if(NDS_ENABLE_PCAP_BACKEND)
    # Net_PCap.cpp only needs <pcap/pcap.h> (the freely-distributable libpcap
    # public headers, BSD-licensed, vendored wholesale at vendor/melonds/net/
    # pcap/ -- same tree melonDS itself vendors) at compile time; the actual
    # wpcap.dll/Packet.dll is loaded at runtime via Platform::DynamicLibrary_*
    # (src/wifi_net.cpp), so there is no link-time Npcap/WinPcap SDK
    # dependency. Off by default: docs/adr-melonds-wifi-vendoring.md §2.
    target_sources(nds_runner PRIVATE vendor/melonds/net/Net_PCap.cpp)
    target_compile_definitions(nds_runner PRIVATE NDS_ENABLE_PCAP_BACKEND=1)
endif()
# A title's game.toml, embedded so the executable runs with no arguments and
# from any directory (player_launch.h). Unset, a no-argument run stays a plain
# batch run.
set(NDS_TITLE_CONFIG "" CACHE FILEPATH
    "game.toml to embed for the no-argument player launch")
set(_nds_title_config_bytes "")
if(NDS_TITLE_CONFIG)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${NDS_TITLE_CONFIG}")
    file(READ "${NDS_TITLE_CONFIG}" _nds_title_config_hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," _nds_title_config_bytes
        "${_nds_title_config_hex}")
endif()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/nds_title_config.inc"
    CONTENT "${_nds_title_config_bytes}0x00\n" @ONLY)
# Release recipes (tools/release_recipe.py): each rebuilds the title's code
# from another release's ROM, so a player with that release can play
# (release_recipe.h). Embedded for the player launch; a picked ROM that one
# applies to is converted when it is unpacked.
set(NDS_RELEASE_RECIPES "" CACHE STRING
    "Semicolon list of release recipe files to embed")
set(_nds_recipes_inc "")
set(_nds_recipes_list "")
set(_nds_recipe_index 0)
foreach(_recipe IN LISTS NDS_RELEASE_RECIPES)
    if(NOT EXISTS "${_recipe}")
        message(FATAL_ERROR "NDS_RELEASE_RECIPES: ${_recipe} does not exist")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_recipe}")
    file(READ "${_recipe}" _hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," _bytes "${_hex}")
    string(APPEND _nds_recipes_inc
        "static const unsigned char kRecipe${_nds_recipe_index}[] = {${_bytes}};\n")
    string(APPEND _nds_recipes_list
        "    {kRecipe${_nds_recipe_index}, sizeof kRecipe${_nds_recipe_index}},\n")
    math(EXPR _nds_recipe_index "${_nds_recipe_index} + 1")
endforeach()
if(_nds_recipe_index GREATER 0)
    message(STATUS "Embedding ${_nds_recipe_index} release recipe(s)")
endif()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/nds_release_recipes.inc"
    CONTENT "${_nds_recipes_inc}struct NdsBuiltinRecipe {\n    const unsigned char* data;\n    unsigned long size;\n};\n// The last entry is empty.\nstatic const NdsBuiltinRecipe kReleaseRecipes[] = {\n${_nds_recipes_list}    {nullptr, 0},\n};\n" @ONLY)

# Optional: bake the BIOS and firmware dumps into the executable so a title
# build only has to ask for the game. Point NDS_EMBED_DUMPS_DIR at a folder
# holding biosnds7.rom, biosnds9.rom and firmware.bin; the runtime still
# verifies their SHA-1 before booting.
set(NDS_EMBED_DUMPS_DIR "" CACHE PATH
    "Folder with biosnds7.rom, biosnds9.rom, firmware.bin to embed")
set(_nds_have_embedded 0)
if(NDS_EMBED_DUMPS_DIR AND EXISTS "${NDS_EMBED_DUMPS_DIR}/biosnds7.rom"
   AND EXISTS "${NDS_EMBED_DUMPS_DIR}/biosnds9.rom"
   AND EXISTS "${NDS_EMBED_DUMPS_DIR}/firmware.bin")
    set(_nds_have_embedded 1)
    foreach(_dump biosnds7.rom biosnds9.rom firmware.bin)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${NDS_EMBED_DUMPS_DIR}/${_dump}")
        file(READ "${NDS_EMBED_DUMPS_DIR}/${_dump}" _hex HEX)
        string(REGEX REPLACE "(..)" "0x\\1," _bytes "${_hex}")
        file(CONFIGURE OUTPUT
            "${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_${_dump}.inc"
            CONTENT "${_bytes}\n" @ONLY)
    endforeach()
    message(STATUS "Embedding BIOS and firmware dumps from ${NDS_EMBED_DUMPS_DIR}")
    set_property(SOURCE src/player_launch.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "NDS_EMBEDDED_DUMPS=1")
endif()
set_property(SOURCE src/player_launch.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    "NDS_SOURCE_BIOS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../bios\"")

# beads-yjp.28: stamped into the coverage manifest so an ingested playthrough
# can be tied to the build whose static coverage it was measured against.
# beads-yjp.44: re-read at BUILD time, not configure time. The old
# execute_process froze the id at `cmake -B`, so every incremental build after
# that reported a stale commit -- a shipped v0.6.3 runner reported 12ee1b9
# while containing 8de5d86-only behaviour, which made its field diagnostics
# bundle lie about what code the player ran. The script writes the header only
# when the id actually changes, so an unchanged HEAD costs no recompile, and it
# still degrades to "unknown" with no git or outside a work tree.
set(NDS_BUILD_ID_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/nds_build_id.h")
set(NDS_BUILD_ID_SCRIPT
    "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/NdsBuildIdScript.cmake")
# Seed at configure time so the header exists before the first compile even if
# the custom target has not run yet.
execute_process(COMMAND "${CMAKE_COMMAND}"
    "-DNDS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    "-DNDS_OUT_FILE=${NDS_BUILD_ID_HEADER}"
    "-DNDS_VERSION_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../VERSION"
    "-DNDS_TITLE_DIR=${NDS_TITLE_BANK_DIR}"
    "-DNDS_TITLE_VERSION=${NDS_TITLE_VERSION}"
    "-DNDS_BUILD_VARIANT=${NDS_BUILD_VARIANT}"
    -P "${NDS_BUILD_ID_SCRIPT}")
add_custom_target(nds_build_id ALL
    BYPRODUCTS "${NDS_BUILD_ID_HEADER}"
    COMMAND "${CMAKE_COMMAND}"
        "-DNDS_SRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DNDS_OUT_FILE=${NDS_BUILD_ID_HEADER}"
        "-DNDS_VERSION_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../VERSION"
        "-DNDS_TITLE_DIR=${NDS_TITLE_BANK_DIR}"
        "-DNDS_TITLE_VERSION=${NDS_TITLE_VERSION}"
        "-DNDS_BUILD_VARIANT=${NDS_BUILD_VARIANT}"
        -P "${NDS_BUILD_ID_SCRIPT}"
    COMMENT "Stamping git HEAD into nds_build_id.h"
    VERBATIM)
add_dependencies(nds_runner nds_build_id)

target_include_directories(nds_runner PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated"   # nds_build_id.h (build-time)
    $<$<BOOL:${NDS_ENABLE_COMPUTE_RENDERER}>:${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute>
    $<$<BOOL:${NDS_ENABLE_PCAP_BACKEND}>:${CMAKE_CURRENT_SOURCE_DIR}/vendor/melonds/net>
    src
    vendor/melonds                                     # vendored melonDS GPU3D + Wifi + shims (GPL-3.0-or-later)
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t   # runtime_arm.h
    ${NDS_ARM_RECOMP_INCLUDE_DIRS}                     # shared ARM core headers
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support   # sha1.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../vendor/freebios)     # embedded FreeBIOS (BSD-2-Clause)
ndsrecomp_link_tomlpp(nds_runner)
if(NOT MSVC)
    # Unmodified upstream melonDS sources carry their own warning posture;
    # keep the runner's -Wall -Wextra signal clean without editing vendored
    # code.
    set_source_files_properties(
        vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp
        vendor/melonds/Savestate.cpp
        vendor/melonds/Wifi.cpp
        vendor/melonds/WifiAP.cpp
        vendor/melonds/net/Net.cpp
        vendor/melonds/net/PacketDispatcher.cpp
        vendor/melonds/net/Net_Slirp.cpp
        PROPERTIES COMPILE_OPTIONS "-w")
    if(NDS_ENABLE_PCAP_BACKEND)
        set_source_files_properties(vendor/melonds/net/Net_PCap.cpp
            PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    if(NDS_GL_HOST)
        set_source_files_properties(
            vendor/melonds/GPU3D_Compute.cpp
            vendor/melonds/GPU3D_Texcache.cpp
            vendor/melonds/GPU3D_TexcacheOpenGL.cpp
            vendor/melonds/OpenGLSupport.cpp
            vendor/melonds/glad/glad.c
            vendor/melonds/xxhash/xxhash.c
            PROPERTIES COMPILE_OPTIONS "-w")
    endif()
endif()
if(NDS_GL_HOST)
    if(MSVC)
        set_source_files_properties(vendor/melonds/OpenGLSupport.cpp
            PROPERTIES COMPILE_OPTIONS
            "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute/PlatformCompute.h")
    else()
        set_source_files_properties(vendor/melonds/OpenGLSupport.cpp
            PROPERTIES COMPILE_OPTIONS
            "-w;-include;${CMAKE_CURRENT_SOURCE_DIR}/src/melonds_compute/PlatformCompute.h")
    endif()
endif()
target_link_libraries(nds_runner PRIVATE nds_banks nds_support nds_armv4t slirp)
if(NDS_MKDS_PERFORMANCE)
    if(TARGET nds_performance_banks)
        target_link_libraries(nds_runner PRIVATE nds_performance_banks)
    endif()
    target_compile_definitions(nds_runner PRIVATE NDS_MKDS_PERFORMANCE=1)
endif()
if(NDS_ARM9_DYNARMIC_ENABLED)
    if(NDS_MPH_PERFORMANCE)
        target_compile_definitions(nds_runner PRIVATE NDS_MPH_PERFORMANCE=1)
    endif()
    target_compile_definitions(nds_runner PRIVATE NDS_ARM9_DYNARMIC=1)
    if(NDS_NATIVE_PRECISE_WRITES)
        set_property(SOURCE src/arm9_native.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_PRECISE_WRITES=1)
    endif()
    if(NDS_NATIVE_CONTROL)
        set_property(SOURCE src/arm9_native.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_NATIVE_CONTROL=1)
    endif()
    if(NDS_ARM7_NATIVE)
        set_property(SOURCE src/arm9_native.cpp src/execution_model.cpp APPEND PROPERTY COMPILE_DEFINITIONS NDS_ARM7_NATIVE=1)
    endif()
    target_include_directories(nds_runner PRIVATE ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
    target_link_libraries(nds_runner PRIVATE dynarmic merry::mcl)
    add_executable(arm9_native_probe tests/arm9_dynarmic_probe.cpp)
    if(NDS_NATIVE_PRECISE_WRITES)
        target_compile_definitions(arm9_native_probe PRIVATE NDS_NATIVE_PRECISE_WRITES=1)
    endif()
    if(NDS_NATIVE_CONTROL)
        target_compile_definitions(arm9_native_probe PRIVATE NDS_NATIVE_CONTROL=1)
    endif()
    target_include_directories(arm9_native_probe PRIVATE ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
    target_link_libraries(arm9_native_probe PRIVATE dynarmic merry::mcl nds_armv4t)
    if(NDS_NATIVE_PUBLISHED_STORES)
        add_executable(native_published_store_probe tests/native_published_store_probe.cpp)
        target_include_directories(native_published_store_probe PRIVATE
            ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
        target_link_libraries(native_published_store_probe PRIVATE dynarmic merry::mcl nds_armv4t)
        add_test(NAME native_published_store_probe COMMAND native_published_store_probe)
        set_tests_properties(native_published_store_probe PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME arm9_native_probe COMMAND arm9_native_probe)
    set_tests_properties(arm9_native_probe PROPERTIES TIMEOUT 30)
    if(NDS_ARM7_NATIVE)
        add_executable(arm7_native_probe tests/arm9_dynarmic_probe.cpp)
        target_compile_definitions(arm7_native_probe PRIVATE NDS_ARM7_NATIVE=1)
        if(NDS_NATIVE_PRECISE_WRITES)
            target_compile_definitions(arm7_native_probe PRIVATE NDS_NATIVE_PRECISE_WRITES=1)
        endif()
        if(NDS_NATIVE_CONTROL)
            target_compile_definitions(arm7_native_probe PRIVATE NDS_NATIVE_CONTROL=1)
        endif()
        target_include_directories(arm7_native_probe PRIVATE ${NDS_ARM_RECOMP_INCLUDE_DIRS} ${Boost_INCLUDE_DIR} ${Boost_INCLUDE_DIRS})
        target_link_libraries(arm7_native_probe PRIVATE dynarmic merry::mcl nds_armv4t)
        add_test(NAME arm7_native_probe COMMAND arm7_native_probe)
        set_tests_properties(arm7_native_probe PROPERTIES TIMEOUT 30)
    endif()
endif()
if(NDS_BOOTSTRAP_FIRMWARE)
    target_compile_definitions(nds_runner PRIVATE NDS_BOOTSTRAP_FIRMWARE=1)
elseif(EXISTS "${GEN}/fw_arm9_calibration_save_dispatch.c")
    # The seven core captures are enough for an authentic reset-to-menu/game
    # boot.  Interaction-specific captures are optional and are registered
    # only when the complete extended set has been generated locally.
    target_compile_definitions(nds_runner PRIVATE NDS_HAVE_FW_EXTENDED_BANKS=1)
endif()
if(NDS_RETAIL_BIOS_BANKS)
    target_compile_definitions(nds_runner PRIVATE NDS_HAVE_RETAIL_BIOS_BANKS=1)
endif()
if(SM64DS_BANK_SOURCES)
    target_compile_definitions(nds_runner PRIVATE NDS_HAVE_SM64DS_BANKS=1)
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm7_ram_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_RAM_BANKS=1)
    endif()
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_ram_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_ARM9_RAM_BANKS=1)
    endif()
    if(EXISTS "${NDS_SM64DS_BANK_DIR}/sm64ds_arm9_ram_gameplay_dispatch.c")
        target_compile_definitions(nds_runner PRIVATE
            NDS_HAVE_SM64DS_ARM9_GAMEPLAY_RAM_BANKS=1)
    endif()
endif()

# SDL is a host-only presentation layer. SDL3 is the default runtime frontend;
# SDL2 and a no-frontend headless build are explicit compatibility choices.
if(NDS_SDL_BACKEND STREQUAL "SDL3")
    find_package(SDL3 CONFIG REQUIRED)
    if(NOT TARGET SDL3::SDL3)
        message(FATAL_ERROR "NDS_SDL_BACKEND=SDL3 requires target SDL3::SDL3")
    endif()
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_SDL3=1
        NDS_SDL_BACKEND_NAME="SDL3")
    target_link_libraries(nds_runner PRIVATE SDL3::SDL3)
elseif(NDS_SDL_BACKEND STREQUAL "SDL2")
    find_package(SDL2 CONFIG REQUIRED)
    if(NOT TARGET SDL2::SDL2)
        message(FATAL_ERROR "NDS_SDL_BACKEND=SDL2 requires target SDL2::SDL2")
    endif()
    target_compile_definitions(nds_runner PRIVATE
        NDS_HAVE_SDL2=1
        NDS_SDL_BACKEND_NAME="SDL2")
    target_link_libraries(nds_runner PRIVATE SDL2::SDL2)
elseif(NDS_SDL_BACKEND STREQUAL "NONE")
    target_compile_definitions(nds_runner PRIVATE NDS_SDL_BACKEND_NAME="NONE")
else()
    message(FATAL_ERROR "NDS_SDL_BACKEND must be SDL3, SDL2, or NONE")
endif()
if(NDS_ENABLE_COMPUTE_RENDERER AND NDS_SDL_BACKEND STREQUAL "NONE")
    message(FATAL_ERROR "NDS_ENABLE_COMPUTE_RENDERER requires NDS_SDL_BACKEND=SDL3 or SDL2")
endif()
if(CMAKE_DL_LIBS AND NOT NDS_SWITCH)
    target_link_libraries(nds_runner PRIVATE ${CMAKE_DL_LIBS})
endif()
if(WIN32)
    # iphlpapi: the local wireless LAN link lists the network interfaces
    # (net/mp_link.cpp), and the pcap backend uses it too.
    # shell32: --prepare-content reads the UTF-16 command line
    # (player_launch.cpp).
    target_link_libraries(nds_runner PRIVATE ws2_32 iphlpapi shell32)
    # Common Controls v6, merged into the embedded manifest: TaskDialog, for
    # the player's prompts with the game's icon (player_launch.cpp).
    target_sources(nds_runner PRIVATE src/windows/common_controls.manifest)
endif()

# Self-update (src/update/self_update.h, offered to titles through
# src/title_update.h): checks NDS_UPDATE_REPO's latest GitHub release for an
# asset named NDS_UPDATE_ASSET_FORMAT ("{tag}" and "{platform}" filled in)
# plus the platform's extension, and compares its tag with
# NDS_RELEASE_VERSION. That version is an explicit override, else the
# release tag CI passes in NDS_VERSION_NAME (the Android Gradle build reads
# it too), else the newest v* tag reachable in the title repo (the one
# holding NDS_TITLE_BANK_DIR), else empty, which leaves the updater off; a
# leading "v" is dropped. Unlike NDS_GAME_VERSION (a diagnostics string that
# can be a hash or "-dirty"), it is always a plain X.Y.Z or empty.
# Recomputed on every configure, so a new tag reaches an old build dir.
set(NDS_UPDATE_REPO "" CACHE STRING
    "GitHub repo (owner/name) the self-updater checks; empty turns it off")
set(NDS_UPDATE_ASSET_FORMAT "" CACHE STRING
    "Release asset name without its extension, with {tag} and {platform}")
set(NDS_RELEASE_VERSION_OVERRIDE "" CACHE STRING
    "Version embedded for the self-updater (vX.Y.Z or X.Y.Z); empty to derive it")
set(NDS_RELEASE_VERSION "${NDS_RELEASE_VERSION_OVERRIDE}")
if(NDS_RELEASE_VERSION STREQUAL "")
    set(NDS_RELEASE_VERSION "$ENV{NDS_VERSION_NAME}")
endif()
if(NDS_RELEASE_VERSION STREQUAL "")
    if(NDS_TITLE_BANK_DIR AND EXISTS "${NDS_TITLE_BANK_DIR}")
        set(_nds_release_git_dir "${NDS_TITLE_BANK_DIR}")
    else()
        set(_nds_release_git_dir "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --tags --abbrev=0 --match "v*"
            WORKING_DIRECTORY "${_nds_release_git_dir}"
            OUTPUT_VARIABLE NDS_RELEASE_VERSION
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    endif()
endif()
string(REGEX REPLACE "^[vV]" "" NDS_RELEASE_VERSION "${NDS_RELEASE_VERSION}")
message(STATUS "nds_runner: release version '${NDS_RELEASE_VERSION}', "
               "updates from '${NDS_UPDATE_REPO}'")

# Discord Rich Presence on Android (src/discord_rpc.h): the desktop builds
# talk to the Discord app's IPC themselves, Android needs Discord's Social
# SDK. Point NDS_DISCORD_SOCIAL_SDK_AAR at its discord_partner_sdk.aar
# (DiscordSocialSdk-<version>.zip, lib/release/), the same file the Gradle
# build packages (it brings the .so and the Java side into the APK). Empty:
# no Discord activity on Android.
set(NDS_DISCORD_SOCIAL_SDK_AAR "" CACHE FILEPATH
    "Discord Social SDK discord_partner_sdk.aar (Android Rich Presence)")
target_sources(nds_runner PRIVATE src/discord_rpc_social_sdk.cpp)
if(ANDROID AND NDS_DISCORD_SOCIAL_SDK_AAR)
    if(NOT EXISTS "${NDS_DISCORD_SOCIAL_SDK_AAR}")
        message(FATAL_ERROR
            "NDS_DISCORD_SOCIAL_SDK_AAR not found: ${NDS_DISCORD_SOCIAL_SDK_AAR}")
    endif()
    set(_discord_dir "${CMAKE_BINARY_DIR}/discord_social_sdk")
    file(ARCHIVE_EXTRACT INPUT "${NDS_DISCORD_SOCIAL_SDK_AAR}"
         DESTINATION "${_discord_dir}"
         PATTERNS "prefab/modules/discord_partner_sdk/include/*"
                  "jni/${ANDROID_ABI}/*")
    add_library(discord_partner_sdk SHARED IMPORTED)
    set_target_properties(discord_partner_sdk PROPERTIES
        IMPORTED_LOCATION
            "${_discord_dir}/jni/${ANDROID_ABI}/libdiscord_partner_sdk.so"
        INTERFACE_INCLUDE_DIRECTORIES
            "${_discord_dir}/prefab/modules/discord_partner_sdk/include")
    target_link_libraries(nds_runner PRIVATE discord_partner_sdk)
    target_compile_definitions(nds_runner PRIVATE NDS_DISCORD_SOCIAL_SDK=1)
    message(STATUS "nds_runner: Discord Social SDK from "
                   "${NDS_DISCORD_SOCIAL_SDK_AAR}")
endif()

target_sources(nds_runner PRIVATE
    src/title_update.cpp
    src/update/self_update.cpp
    src/update/archive.cpp
    vendor/miniz/miniz.c)
if(NDS_SWITCH)
    # The portlibs' libcurl. Before Vulkan, which brings the zlib it needs too.
    find_package(CURL REQUIRED)
    target_link_libraries(nds_runner PRIVATE CURL::libcurl)
    target_sources(nds_runner PRIVATE
        src/update/http_curl.cpp
        src/update/self_update_switch.cpp)
    if(NDS_ACCELERATED_RENDERER STREQUAL "PLUME" AND NDS_ENABLE_COMPUTE_RENDERER)
        # Mesa's NVK, a static library with no loader. After SDL, which asks
        # it for vkGetInstanceProcAddr.
        find_package(Vulkan CONFIG REQUIRED)
        target_link_libraries(nds_runner PRIVATE Vulkan::Vulkan)
    endif()
    target_link_libraries(nds_runner PRIVATE nx)
elseif(WIN32)
    # A GUI program, so that no console window opens with the game; main()
    # stays the entry point (log_file.cpp reattaches a launching terminal).
    set_target_properties(nds_runner PROPERTIES WIN32_EXECUTABLE ON)
    if(MSVC OR CMAKE_C_SIMULATE_ID STREQUAL "MSVC")
        target_link_options(nds_runner PRIVATE "LINKER:/ENTRY:mainCRTStartup")
    endif()
    target_sources(nds_runner PRIVATE
        src/update/http_win.cpp
        src/update/self_update_win.cpp)
    target_link_libraries(nds_runner PRIVATE winhttp)
elseif(ANDROID)
    # Bionic has no libcurl: HTTP goes through HttpURLConnection over JNI,
    # and the update is handed to the package installer the same way.
    # The bottom LCD on a dual-screen handheld's second panel.
    target_sources(nds_runner PRIVATE
        src/update/http_android.cpp
        src/update/self_update_android.cpp
        src/android_second_display.cpp
        src/android_perf_hint.cpp)
    # liblog: stdout/stderr forwarded to logcat (src/main.cpp); libandroid:
    # ANativeWindow, which Plume's Vulkan backend sizes its swapchain from.
    target_link_libraries(nds_runner PRIVATE log android)
    # Bind the library's calls to its own functions at link time. Without it
    # every call from the generated banks into the runtime (bus_read_u32,
    # runtime_dispatch, ...) goes through a PLT stub: ~4 percent of the
    # emulation thread on a Cortex-A720.
    target_link_options(nds_runner PRIVATE -Wl,-Bsymbolic-functions)
else()
    find_package(CURL REQUIRED)
    target_link_libraries(nds_runner PRIVATE CURL::libcurl)
    target_sources(nds_runner PRIVATE src/update/http_curl.cpp)
    if(APPLE)
        target_sources(nds_runner PRIVATE src/update/self_update_mac.cpp)
    else()
        target_sources(nds_runner PRIVATE src/update/self_update_posix.cpp)
    endif()
endif()
# Vendored single-file libraries (THIRD_PARTY_ATTRIBUTION.md): miniz for the
# .zip / .tar.gz payloads, picosha2 for the asset digest, nlohmann/json for
# the release response. toml++ (ndsrecomp_link_tomlpp above) merges shipped
# TOML files.
target_include_directories(nds_runner SYSTEM PRIVATE
    vendor/miniz
    vendor/picosha2
    vendor)
if(NOT MSVC)
    set_source_files_properties(vendor/miniz/miniz.c
        PROPERTIES COMPILE_OPTIONS "-w")
endif()
# Only the files that read them, so a new version or repo does not rebuild
# the whole runner.
set_source_files_properties(src/title_update.cpp src/update/self_update.cpp
    PROPERTIES COMPILE_DEFINITIONS
    "NDS_RELEASE_VERSION=\"${NDS_RELEASE_VERSION}\";NDS_UPDATE_REPO=\"${NDS_UPDATE_REPO}\";NDS_UPDATE_ASSET_FORMAT=\"${NDS_UPDATE_ASSET_FORMAT}\"")

# The dual-CPU boot nests deeply enough to exhaust the 8 MB main-thread stack
# macOS gives a process by default, faulting in ___chkstk_darwin before the
# firmware hands off. Linux's 8 MB soft limit is raisable per-shell; the macOS
# main thread size is fixed at link time, so ask for it here.
if(APPLE)
    target_link_options(nds_runner PRIVATE -Wl,-stack_size,0x4000000)
endif()

if(NDS_LEAN_DIAGNOSTICS)
    target_compile_definitions(nds_runner PRIVATE NDS_LEAN_DIAGNOSTICS=1)
endif()
if(NDS_TIER3_CANONICAL_STATE)
    target_compile_definitions(nds_runner PRIVATE NDS_TIER3_CANONICAL_STATE=1)
endif()
if(NDS_CAPTURE_VIEW_REUSE)
    target_compile_definitions(nds_runner PRIVATE NDS_CAPTURE_VIEW_REUSE=1)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)

add_executable(physical_write_test tests/physical_write_test.cpp)
target_include_directories(physical_write_test PRIVATE src
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
add_test(NAME physical_write_test COMMAND physical_write_test)

add_executable(cpu_render_handoff_test tests/cpu_render_handoff_test.cpp src/cpu_render_handoff.cpp)
target_include_directories(cpu_render_handoff_test PRIVATE src)
target_link_libraries(cpu_render_handoff_test PRIVATE Threads::Threads)
add_test(NAME cpu_render_handoff_test COMMAND cpu_render_handoff_test)

add_executable(audio_stretch_test tests/audio_stretch_test.cpp)
target_include_directories(audio_stretch_test PRIVATE src)
add_test(NAME audio_stretch_test COMMAND audio_stretch_test)

  add_executable(rom_folder_test
      tests/rom_folder_test.cpp
      src/rom_folder.cpp
      src/progress.cpp
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support/sha1.cpp)
target_include_directories(rom_folder_test PRIVATE src
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
ndsrecomp_link_tomlpp(rom_folder_test)
  add_test(NAME rom_folder_test COMMAND rom_folder_test)

  add_executable(rom_store_test
      tests/rom_store_test.cpp
      src/rom_store.cpp
      src/rom_folder.cpp
      src/progress.cpp
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support/sha1.cpp)
target_include_directories(rom_store_test PRIVATE src
    ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
ndsrecomp_link_tomlpp(rom_store_test)
  add_test(NAME rom_store_test COMMAND rom_store_test)

  add_executable(frontend_config_test
      tests/frontend_config_test.cpp
      src/frontend_config.cpp
      src/settings_writer.cpp
      src/perf_governor.cpp)
target_include_directories(frontend_config_test PRIVATE src)
ndsrecomp_link_tomlpp(frontend_config_test)
  add_test(NAME frontend_config_test COMMAND frontend_config_test)

  add_executable(frontend_window_size_test
      tests/frontend_window_size_test.cpp)
  target_include_directories(frontend_window_size_test PRIVATE src)
  add_test(NAME frontend_window_size_test COMMAND frontend_window_size_test)

  add_executable(frontend_screen_route_test
      tests/frontend_screen_route_test.cpp)
  target_include_directories(frontend_screen_route_test PRIVATE src)
  add_test(NAME frontend_screen_route_test COMMAND frontend_screen_route_test)

  add_executable(wfc_provider_test
      tests/wfc_provider_test.cpp
      src/net/wfc_provider.cpp)
  target_include_directories(wfc_provider_test PRIVATE src)
  add_test(NAME wfc_provider_test COMMAND wfc_provider_test)

  add_executable(mp_reliable_test
      tests/mp_reliable_test.cpp
      src/net/mp_wire.cpp
      src/net/mp_reliable.cpp)
  target_include_directories(mp_reliable_test PRIVATE src)
  add_test(NAME mp_reliable_test COMMAND mp_reliable_test)

  add_executable(mp_beacon_test
      tests/mp_beacon_test.cpp
      src/net/mp_beacon.cpp)
  target_include_directories(mp_beacon_test PRIVATE src)
  add_test(NAME mp_beacon_test COMMAND mp_beacon_test)

  add_executable(netplay_chat_test
      tests/netplay_chat_test.cpp
      src/net/netplay_chat.cpp)
  target_include_directories(netplay_chat_test PRIVATE src)
  add_test(NAME netplay_chat_test COMMAND netplay_chat_test)

  add_executable(chat_overlay_test
      tests/chat_overlay_test.cpp
      src/chat_overlay.cpp
      src/net/netplay_chat.cpp)
  target_include_directories(chat_overlay_test PRIVATE src)
  add_test(NAME chat_overlay_test COMMAND chat_overlay_test)

  add_executable(touch_buttons_test
      tests/touch_buttons_test.cpp
      src/touch_buttons.cpp)
  target_include_directories(touch_buttons_test PRIVATE src)
  add_test(NAME touch_buttons_test COMMAND touch_buttons_test)

  add_executable(mp_link_test
      tests/mp_link_test.cpp
      src/net/mp_wire.cpp
      src/net/mp_reliable.cpp
      src/net/mp_link.cpp)
  target_include_directories(mp_link_test PRIVATE src)
  if(WIN32)
    target_link_libraries(mp_link_test PRIVATE ws2_32 iphlpapi)
  endif()
  add_test(NAME mp_link_test COMMAND mp_link_test)

  if(NDS_ONLINE)
    add_executable(ice_link_test
        tests/ice_link_test.cpp
        src/net/mp_wire.cpp
        src/net/ice_link.cpp)
    target_include_directories(ice_link_test PRIVATE src)
    target_link_libraries(ice_link_test PRIVATE Libjuice::Libjuice
                          Threads::Threads)
    if(WIN32)
      target_link_libraries(ice_link_test PRIVATE ws2_32)
    endif()
    add_test(NAME ice_link_test COMMAND ice_link_test)

    add_executable(lobby_json_test
        tests/lobby_json_test.cpp
        src/net/lobby_json.cpp
        src/net/lobby_ws.cpp)
    target_include_directories(lobby_json_test PRIVATE src
                               "${NDS_RECOMP_NET_ROOT}/include")
    target_link_libraries(lobby_json_test PRIVATE recomp_net)
    if(WIN32)
      target_link_libraries(lobby_json_test PRIVATE ws2_32)
    endif()
    add_test(NAME lobby_json_test COMMAND lobby_json_test)

    # Two-process run against a lobby server; see the test's header. Not a
    # ctest, since it needs that server.
    add_executable(online_lobby_test
        tests/online_lobby_test.cpp
        src/net/online_lobby.cpp
        src/net/ice_link.cpp
        src/net/lobby_json.cpp
        src/net/lobby_ws.cpp
        src/net/mp_beacon.cpp
        src/net/mp_wire.cpp
        src/net/netplay_chat.cpp)
    target_include_directories(online_lobby_test PRIVATE src
                               "${NDS_RECOMP_NET_ROOT}/include")
    target_link_libraries(online_lobby_test PRIVATE recomp_net
                          Libjuice::Libjuice Threads::Threads)
    if(WIN32)
      target_link_libraries(online_lobby_test PRIVATE ws2_32)
    endif()
  endif()

  add_executable(net_ring_test
      tests/net_ring_test.cpp
      src/net/net_ring.cpp)
  target_include_directories(net_ring_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME net_ring_test COMMAND net_ring_test)

  add_executable(relative_mouse_touch_test
      tests/relative_mouse_touch_test.cpp
      src/relative_mouse_touch.cpp)
  target_include_directories(relative_mouse_touch_test PRIVATE src)
  add_test(NAME relative_mouse_touch_test COMMAND relative_mouse_touch_test)

  add_executable(title_patches_test
      tests/title_patches_test.cpp
      src/title_patches.cpp)
  target_include_directories(title_patches_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${CMAKE_CURRENT_SOURCE_DIR}/../external/arm-recomp-core/common)
  add_test(NAME title_patches_test COMMAND title_patches_test)

  add_executable(hle_mph_math_test
      tests/hle_mph_math_test.cpp
      src/hle_mph_math.cpp)
  target_compile_definitions(hle_mph_math_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mph_math_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mph_math_test PRIVATE nds_support nds_armv4t)
  add_test(NAME hle_mph_math_test COMMAND hle_mph_math_test)

  add_executable(hle_mph_submit_test tests/hle_mph_submit_test.cpp src/hle_mph_submit.cpp)
  target_compile_definitions(hle_mph_submit_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mph_submit_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mph_submit_test PRIVATE nds_support)
  add_test(NAME hle_mph_submit_test COMMAND hle_mph_submit_test)

  add_executable(gx_command_batch_test tests/gx_command_batch_test.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gx_command_batch_test PRIVATE vendor/melonds)
  add_test(NAME gx_command_batch_test COMMAND gx_command_batch_test)

  # These tests keep whole geometry engines or frames in locals: more than the
  # 1 MiB main-thread stack Windows gives by default (8 MiB on Linux).
  function(ndsrecomp_test_stack target)
    if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
      target_link_options(${target} PRIVATE "LINKER:/STACK:16777216")
    elseif(WIN32)
      target_link_options(${target} PRIVATE "LINKER:--stack,16777216")
    endif()
  endfunction()

  add_executable(gpu3d_gxstream_test tests/gpu3d_gxstream_test.cpp
      src/gpu3d_gxstream.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gpu3d_gxstream_test PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  ndsrecomp_test_stack(gpu3d_gxstream_test)
  add_test(NAME gpu3d_gxstream_test COMMAND gpu3d_gxstream_test)

  find_package(Threads REQUIRED)
  add_executable(gpu3d_queue_test tests/gpu3d_queue_test.cpp
      src/gpu3d_queue.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gpu3d_queue_test PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(gpu3d_queue_test PRIVATE Threads::Threads)
  ndsrecomp_test_stack(gpu3d_queue_test)
  add_test(NAME gpu3d_queue_test COMMAND gpu3d_queue_test)

  add_executable(gpu3d_interp_test tests/gpu3d_interp_test.cpp
      src/gpu3d_interp.cpp src/gpu3d_gxstream.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gpu3d_interp_test PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(gpu3d_interp_test PRIVATE Threads::Threads)
  ndsrecomp_test_stack(gpu3d_interp_test)
  add_test(NAME gpu3d_interp_test COMMAND gpu3d_interp_test)

  # Offline smooth_3d diagnosis of an NDS_GX_CMD_TRACE (not a test).
  add_executable(gx_interp_diag tests/gx_interp_diag.cpp
      src/gpu3d_gxstream.cpp
      vendor/melonds/GPU3D.cpp vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp)
  target_include_directories(gx_interp_diag PRIVATE src vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})

  if(NDS_BUILD_NATIVE_GL_TESTS AND NDS_GL_HOST AND NDS_SDL_BACKEND STREQUAL "SDL3")
    add_executable(native_gl_test tests/native_gl_test.cpp
        src/melonds_compute/CaptureReference.cpp src/melonds_compute/GPU_OpenGL.cpp
        src/melonds_compute/PlatformCompute.cpp vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp
        vendor/melonds/GPU3D_OpenGL.cpp vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c)
    target_include_directories(native_gl_test PRIVATE vendor/melonds src/melonds_compute)
    target_compile_definitions(native_gl_test PRIVATE OGLRENDERER_ENABLED=1 MELONDS_GL_HEADER="glad/glad.h")
    if(NDS_CAPTURE_VIEW_REUSE)
        target_compile_definitions(native_gl_test PRIVATE NDS_CAPTURE_VIEW_REUSE=1)
    endif()
    target_link_libraries(native_gl_test PRIVATE SDL3::SDL3)
    add_test(NAME native_gl_test COMMAND native_gl_test)
    set_tests_properties(native_gl_test PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(compute_capture_first_test tests/compute_capture_first_test.cpp
        src/melonds_compute/GPU_OpenGL.cpp src/melonds_compute/PlatformCompute.cpp
        src/melonds_compute/TextureUpscaleStub.cpp vendor/melonds/GPU3D.cpp
        vendor/melonds/GPU3D_Soft.cpp vendor/melonds/Savestate.cpp
        vendor/melonds/GPU3D_Compute.cpp vendor/melonds/GPU3D_Texcache.cpp
        vendor/melonds/GPU3D_TexcacheOpenGL.cpp vendor/melonds/OpenGLSupport.cpp
        vendor/melonds/glad/glad.c vendor/melonds/xxhash/xxhash.c)
    target_include_directories(compute_capture_first_test PRIVATE vendor/melonds src/melonds_compute)
    target_compile_definitions(compute_capture_first_test PRIVATE MELONDS_GL_HEADER="glad/glad.h")
    target_link_libraries(compute_capture_first_test PRIVATE SDL3::SDL3)
    add_test(NAME compute_capture_first_test COMMAND compute_capture_first_test)
    set_tests_properties(compute_capture_first_test PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  add_executable(hle_mkds_test tests/hle_mkds_test.cpp src/hle_mkds.cpp)
  target_compile_definitions(hle_mkds_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mkds_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mkds_test PRIVATE nds_support)
  add_test(NAME hle_mkds_test COMMAND hle_mkds_test)

  add_executable(hle_mkds_stream_test tests/hle_mkds_stream_test.cpp src/hle_mkds_stream.cpp
      src/hle_mkds_card_pio.cpp)
  target_compile_definitions(hle_mkds_stream_test PRIVATE NDS_RUNTIME_ABI_SHIMS=1)
  target_include_directories(hle_mkds_stream_test PRIVATE src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_link_libraries(hle_mkds_stream_test PRIVATE nds_support nds_armv4t)
  add_test(NAME hle_mkds_stream_test COMMAND hle_mkds_stream_test)

  add_executable(perf_governor_test
      tests/perf_governor_test.cpp
      src/perf_governor.cpp)
  target_include_directories(perf_governor_test PRIVATE src)
  add_test(NAME perf_governor_test COMMAND perf_governor_test)

  add_executable(frontend_bindings_test tests/frontend_bindings_test.cpp)
  target_include_directories(frontend_bindings_test PRIVATE src)
  add_test(NAME frontend_bindings_test COMMAND frontend_bindings_test)

  # Always-on host CPU sampler (host_profile.h). Three things are gated here:
  # the sample ring's residency/eviction/tear rules, the leaf histogram, and --
  # the one that actually needs proving -- the x64 .pdata/.xdata unwinder, both
  # against a synthetic table the test builds itself AND against the OS's own
  # RtlCaptureStackBackTrace over real compiler-generated prologues.
  add_executable(guest_job_profile_test
      tests/guest_job_profile_test.cpp src/guest_job_profile.cpp)
  target_include_directories(guest_job_profile_test PRIVATE src)
  add_test(NAME guest_job_profile_test COMMAND guest_job_profile_test)

  add_executable(host_prof_test
      tests/host_prof_test.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp
      src/host_profile.cpp)
  target_include_directories(host_prof_test PRIVATE src)
  if(WIN32)
    # beads-yjp.70: a scratch DLL with REAL toolchain-emitted unwind data, so
    # the test can load it, walk it, FreeLibrary it, and then drive both
    # sampler-side reads at its unmapped range. A module that vanishes out from
    # under the module map used to fault the sampler and kill the process
    # silently (no SEH in a MinGW build); this is the gate on that.
    add_library(host_prof_probe_dll MODULE tests/host_prof_probe_dll.c)
    set_target_properties(host_prof_probe_dll PROPERTIES
        PREFIX "" OUTPUT_NAME "host_prof_probe")
    add_dependencies(host_prof_test host_prof_probe_dll)
    target_compile_definitions(host_prof_test PRIVATE
        "NDS_HOST_PROF_PROBE_DLL=\"$<TARGET_FILE:host_prof_probe_dll>\"")
  endif()
  add_test(NAME host_prof_test COMMAND host_prof_test)

  add_executable(battery_save_test
      tests/battery_save_test.cpp
      src/battery_save.cpp
      src/save_blocks.cpp)
  target_include_directories(battery_save_test PRIVATE src)
  add_test(NAME battery_save_test COMMAND battery_save_test)

  add_executable(save_blocks_test
      tests/save_blocks_test.cpp
      src/battery_save.cpp
      src/save_blocks.cpp)
  target_include_directories(save_blocks_test PRIVATE src)
  add_test(NAME save_blocks_test COMMAND save_blocks_test)

  add_executable(firmware_state_test
      tests/firmware_state_test.cpp
      src/firmware_state.cpp
      src/battery_save.cpp
      src/save_blocks.cpp)
  target_include_directories(firmware_state_test PRIVATE src)
  add_test(NAME firmware_state_test COMMAND firmware_state_test)

  add_executable(savestate_test
      tests/savestate_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      # scheduler_run_round() samples both cores' parked PCs into the always-on
      # histogram, whose table lives in this translation unit.
      src/pc_profile.cpp)
  target_include_directories(savestate_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(savestate_test)
  target_link_libraries(savestate_test PRIVATE nds_armv4t nds_support)
  add_test(NAME savestate_test COMMAND savestate_test)

  if(NDS_REGIONS)
    find_package(Threads REQUIRED)
    add_executable(spu_thread_test
        tests/spu_thread_test.cpp
        src/spu.cpp
        src/dispatch_timing.cpp
        src/emu_profile.cpp)
    target_compile_definitions(spu_thread_test PRIVATE NDS_REGIONS=1)
    target_include_directories(spu_thread_test PRIVATE
        src
        ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
        ${NDS_ARM_RECOMP_INCLUDE_DIRS})
    target_link_libraries(spu_thread_test PRIVATE Threads::Threads)
    add_test(NAME spu_thread_test COMMAND spu_thread_test)
  endif()

  # Bit-exactness rail for the fused timed-access fast path (yjp.70 ph2 B):
  # sweeps every region boundary / width / seq / CPU / CP15 configuration
  # asserting the inline path == the retained reference implementations.
  # Same link set as savestate_test: the real bus + CP15 + runtime, device
  # calls stubbed.
  add_executable(mem_timing_test
      tests/mem_timing_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      src/pc_profile.cpp)
  target_include_directories(mem_timing_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(mem_timing_test)
  target_link_libraries(mem_timing_test PRIVATE nds_armv4t nds_support)
  add_test(NAME mem_timing_test COMMAND mem_timing_test)
  add_test(NAME native_ram_transactions_test COMMAND mem_timing_test --native-ram-only)
  add_test(NAME native_store_pages_test COMMAND mem_timing_test --native-store-pages-only)

  # Same real runtime/bus/CP15/scheduler as the timing fixture; real Tier3 and
  # controlled device events. The driver compares OFF/ON full transcripts.
  get_target_property(_tier3_fixture_sources mem_timing_test SOURCES)
  list(REMOVE_ITEM _tier3_fixture_sources tests/mem_timing_test.cpp)
  add_executable(tier3_state_test tests/tier3_state_test.cpp src/tier3.cpp
      ${_tier3_fixture_sources})
  get_target_property(_tier3_fixture_includes mem_timing_test INCLUDE_DIRECTORIES)
  target_include_directories(tier3_state_test PRIVATE ${_tier3_fixture_includes})
  target_compile_definitions(tier3_state_test PRIVATE
      NDS_BUILD_TIER3_STATE_TEST=1 NDS_TIER3_CANONICAL_STATE=1)
  ndsrecomp_link_tomlpp(tier3_state_test)
  target_link_libraries(tier3_state_test PRIVATE nds_armv4t nds_support)
  add_test(NAME tier3_state_test COMMAND ${CMAKE_COMMAND}
      -DTEST_EXE=$<TARGET_FILE:tier3_state_test>
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_tier3_state.cmake)

  # Real runtime/bus/dispatch cache; tier3 and devices stubbed.
  get_target_property(_code_watch_sources mem_timing_test SOURCES)
  list(REMOVE_ITEM _code_watch_sources tests/mem_timing_test.cpp)
  add_executable(code_watch_test tests/code_watch_test.cpp
      ${_code_watch_sources})
  target_include_directories(code_watch_test PRIVATE ${_tier3_fixture_includes})
  ndsrecomp_link_tomlpp(code_watch_test)
  target_link_libraries(code_watch_test PRIVATE nds_armv4t nds_support)
  add_test(NAME code_watch_test COMMAND code_watch_test)

  add_executable(irq_thread_switch_test tests/irq_thread_switch_test.cpp
      ${_code_watch_sources})
  target_include_directories(irq_thread_switch_test PRIVATE
      ${_tier3_fixture_includes})
  ndsrecomp_link_tomlpp(irq_thread_switch_test)
  target_link_libraries(irq_thread_switch_test PRIVATE nds_armv4t nds_support)
  add_test(NAME irq_thread_switch_test COMMAND irq_thread_switch_test)

  add_executable(savestate_slots_test
      tests/savestate_slots_test.cpp
      src/savestate_slots.cpp)
  target_include_directories(savestate_slots_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME savestate_slots_test COMMAND savestate_slots_test)

  add_executable(network_savestate_guard_test
      tests/network_savestate_guard_test.cpp
      src/network_savestate_guard.cpp)
  target_include_directories(network_savestate_guard_test PRIVATE src)
  add_test(NAME network_savestate_guard_test
           COMMAND network_savestate_guard_test)

  add_executable(video_savestate_test
      tests/video_savestate_test.cpp
      tests/video_savestate_test_stubs.cpp
      src/vram.cpp
      src/gpu2d.cpp
      src/gpu3d.cpp
      src/gpu3d_interp.cpp
      src/gpu3d_queue.cpp
      src/gpu3d_gxstream.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp
      vendor/melonds/GPU3D.cpp
      vendor/melonds/GPU3D_Soft.cpp
      vendor/melonds/Savestate.cpp)
  target_include_directories(video_savestate_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  target_compile_definitions(video_savestate_test PRIVATE
      NDS_BUILD_VIDEO_SAVESTATE_TEST=1)
  add_test(NAME video_savestate_test COMMAND video_savestate_test)
  set_tests_properties(video_savestate_test PROPERTIES TIMEOUT 20)

  # AUXSPI backup-chip protocol: pins the write-enable latch's lifetime across
  # chip-select transfers, which is what silently dropped every cartridge save.
  add_executable(cart_backup_test
      tests/cart_backup_test.cpp
      src/cart_backup.cpp)
  target_include_directories(cart_backup_test PRIVATE src)
  add_test(NAME cart_backup_test COMMAND cart_backup_test)

  # Direct boot has no LLE run to be checked against from the inside, so the
  # sequence is pinned here against melonDS's SetupDirectBoot instead.
  add_executable(direct_boot_test
      tests/direct_boot_test.cpp
      src/direct_boot.cpp)
  target_include_directories(direct_boot_test PRIVATE src)
  add_test(NAME direct_boot_test COMMAND direct_boot_test)

  # Generated firmware is pinned against melonDS Firmware(0); with an output
  # path argument it writes the image so the oracle byte-diff can be re-run
  # (ndsref firmware_dump produces the golden bytes).
  add_executable(generated_firmware_test
      tests/generated_firmware_test.cpp
      src/generated_firmware.cpp)
  target_include_directories(generated_firmware_test PRIVATE src)
  add_test(NAME generated_firmware_test COMMAND generated_firmware_test)

  # Wiimmfi M8: format round-trip, corruption/truncation detection, and
  # sanitizer determinism -- pure host-side logic with zero melonDS/
  # emulator dependency, so this links only the three net/* sources it
  # actually needs (matching frontend_config_test's minimal-link style).
  # In-memory firmware user-settings patches (touch calibration, startup
  # mode, per-instance MAC, player name). Pure byte/CRC logic with no
  # emulator dependency, so it links one source, matching
  # frontend_config_test's minimal-link style.
  add_executable(firmware_user_settings_test
      tests/firmware_user_settings_test.cpp
      src/firmware_user_settings.cpp
      src/generated_firmware.cpp)
  target_include_directories(firmware_user_settings_test PRIVATE src)
  add_test(NAME firmware_user_settings_test
           COMMAND firmware_user_settings_test)

  add_executable(net_capture_test
      tests/net_capture_test.cpp
      src/net/net_capture.cpp
      src/net/net_pcap.cpp
      src/net/net_sanitize.cpp)
  target_include_directories(net_capture_test PRIVATE src)
  add_test(NAME net_capture_test COMMAND net_capture_test)

  add_executable(live_overlay_preflight_test
      tests/live_overlay_preflight_test.cpp
      src/live_overlay.cpp
      src/live_overlay_platform.cpp
      # live_overlay_poll() opens an NDS_EMU_OVERLAY region, whose accumulators
      # and tick calibration live in these two translation units.
      src/emu_profile.cpp
      src/dispatch_timing.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp)
  target_include_directories(live_overlay_preflight_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  set_target_properties(live_overlay_preflight_test PROPERTIES ENABLE_EXPORTS ON)
  if(WIN32)
    # beads-yjp.68: the codegen-gate test builds a REAL shard DLL that binds to
    # this executable's runner data symbols, exactly as a field shard binds to
    # nds_runner.exe through src/runtime_exports.def. Same mechanism, smaller
    # surface: an explicit .def names the exports, --out-implib names the
    # import library the shard links against. ENABLE_EXPORTS alone produces
    # neither under MinGW.
    if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
      # link.exe / lld-link: CMake passes a .def source as /DEF, and
      # ENABLE_EXPORTS writes live_overlay_preflight_test.lib by itself.
      target_sources(live_overlay_preflight_test PRIVATE
          tests/live_overlay_preflight_exports.def)
    else()
      target_link_options(live_overlay_preflight_test PRIVATE
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_preflight_exports.def"
          "-Wl,--out-implib,${CMAKE_CURRENT_BINARY_DIR}/liblive_overlay_preflight_test.dll.a")
    endif()
    set_property(TARGET live_overlay_preflight_test APPEND PROPERTY
        LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_preflight_exports.def")
  endif()
  if(CMAKE_DL_LIBS)
    target_link_libraries(live_overlay_preflight_test PRIVATE ${CMAKE_DL_LIBS})
  endif()
  add_test(NAME live_overlay_preflight_test
           COMMAND live_overlay_preflight_test)

  add_executable(live_overlay_platform_test
      tests/live_overlay_platform_test.cpp
      src/live_overlay_platform.cpp)
  target_include_directories(live_overlay_platform_test PRIVATE src)
  add_test(NAME live_overlay_platform_test COMMAND live_overlay_platform_test)

  add_executable(dispatch_lookup_test
      tests/dispatch_lookup_test.cpp)
  target_include_directories(dispatch_lookup_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME dispatch_lookup_test COMMAND dispatch_lookup_test)

  # beads-yjp.70 phase 2A: the emitted inline code-fetch cost must equal
  # runtime_code_cycles() exactly. Links the real bus/cp15 units (with the
  # savestate test's device stubs) so it pins the runtime, not a model.
  add_executable(code_cycles_fold_test
      tests/code_cycles_fold_test.cpp
      tests/savestate_test_stubs.cpp
      src/savestate.cpp
      src/bus.cpp
      src/cp15.cpp
      src/scheduler.cpp
      src/spu.cpp
      src/runtime_arm.cpp
      src/dispatch_timing.cpp
      src/emu_profile.cpp
      src/pc_profile.cpp)
  target_include_directories(code_cycles_fold_test PRIVATE
      src
      vendor/melonds
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS}
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/support)
  ndsrecomp_link_tomlpp(code_cycles_fold_test)
  target_link_libraries(code_cycles_fold_test PRIVATE nds_armv4t nds_support)
  add_test(NAME code_cycles_fold_test COMMAND code_cycles_fold_test)

  add_executable(gpu2d_window_test
      tests/gpu2d_window_test.cpp
      # The test #includes src/gpu2d.cpp wholesale, so it inherits the
      # NDS_EMU_RASTER2D region in nds_gpu2d_render_scanline and needs the
      # accumulators and tick calibration those two units define.
      src/emu_profile.cpp
      src/dispatch_timing.cpp
      # The worker threads in these units register themselves with the
      # always-on host CPU sampler (host_profile.h), so the sampler's own
      # units come along.
      src/host_profile.cpp
      src/host_prof_ring.cpp
      src/host_unwind_x64.cpp)
  target_include_directories(gpu2d_window_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  ndsrecomp_test_stack(gpu2d_window_test)
  add_test(NAME gpu2d_window_test COMMAND gpu2d_window_test)

  add_executable(vram_generation_test
      tests/vram_generation_test.cpp src/vram.cpp)
  target_include_directories(vram_generation_test PRIVATE
      src
      ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t
      ${NDS_ARM_RECOMP_INCLUDE_DIRS})
  add_test(NAME vram_generation_test COMMAND vram_generation_test)

  if(NDS_BUILD_NATIVE_GL_TESTS AND NDS_GL_HOST AND NDS_SDL_BACKEND STREQUAL "SDL3")
    add_executable(gpu2d_direct_gl_test tests/gpu2d_direct_gl_test.cpp
        src/emu_profile.cpp src/dispatch_timing.cpp src/host_profile.cpp
        src/host_prof_ring.cpp src/host_unwind_x64.cpp vendor/melonds/glad/glad.c)
    target_include_directories(gpu2d_direct_gl_test PRIVATE src vendor/melonds
        ${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/armv4t ${NDS_ARM_RECOMP_INCLUDE_DIRS})
    target_link_libraries(gpu2d_direct_gl_test PRIVATE SDL3::SDL3)
    add_test(NAME gpu2d_direct_gl_test COMMAND gpu2d_direct_gl_test)
    set_tests_properties(gpu2d_direct_gl_test PROPERTIES SKIP_RETURN_CODE 77)
  endif()

  if(Python3_Interpreter_FOUND)
    if(NDS_ARM9_DYNARMIC_ENABLED)
      add_test(NAME dynarmic_register_selection_test
          COMMAND "${Python3_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dynarmic_register_allocation.py"
              --sdk "${NDS_ARM9_DYNARMIC_ROOT}" --cxx "${CMAKE_CXX_COMPILER}"
              --compiler-id "${CMAKE_CXX_COMPILER_ID}"
              --out "${CMAKE_CURRENT_BINARY_DIR}/register-selection-test")
    endif()
    # The deadline-bounded per-instruction machinery has no value anyone can
    # assert; its correctness is a set of structural properties (fast path
    # present and slice-bounded, every re-arm site zeroing it, faithful path
    # still selectable, no divergent shard semantics). Each is one named
    # assertion in the test.
    add_test(
        NAME machinery_perf_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_machinery_perf_guards.py")
    # beads-yjp.54: the emu-time partition's value is WHERE its regions sit,
    # not any value it computes. Deleting one region still builds, still runs,
    # and silently folds that cost back into an enclosing bucket.
    add_test(
        NAME emu_attrib_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_emu_attrib_guards.py")
    # beads-yjp.48: WHEN a halted core's clock may stop is a shape property of
    # scheduler_run_round(), not a value. Shortening a halted ARM7's catch-up
    # target to its own next timer overflow still built, still booted, still
    # matched every frame hash -- and reddened all eight G1 firmware scenarios
    # with an SPU mismatch 0.15 s downstream of the real defect.
    add_test(
        NAME scheduler_halt_fidelity_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scheduler_halt_fidelity.py")
    add_test(
        NAME savestate_frontend_guards_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_savestate_frontend_guards.py")
    # Two runners may share one live-overlay cache directory, so the shard
    # index read-modify-write has to survive concurrent writers.
    add_test(
        NAME live_index_lock_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_index_lock_test.py"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-index-lock-work")
    # beads-yjp.51: the pending-work queue is what makes a player's backlog
    # converge across runs and across sessions. Its format is schema-versioned
    # and must tolerate every corruption, its order must be hottest-first by
    # execution weight, and it must survive a hard kill of the writer.
    add_test(
        NAME live_queue_persist_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_queue_persist_test.py")
    # The shard wrapper's static_cpu must follow -DNDS_STATIC_CPU, which is
    # what the runner cross-checks against the bank's metadata CPU.
    add_test(
        NAME live_shard_wrapper_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_shard_wrapper_test.py"
                --gcc "${CMAKE_C_COMPILER}"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-shard-wrapper-work")
    # beads-yjp.68: the producer-codegen load gate. A shard built at
    # kCodegenVersion-1 must be refused OUTRIGHT and moved into the cache's
    # quarantine subtree; one built at kCodegenVersion must pass the gate.
    # Both halves are driven through the real loader (prepare_bank_dll) with
    # real DLLs, because that is the only code path a cached shard can take.
    add_test(
        NAME live_shard_codegen_gate_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_shard_codegen_gate_test.py"
                --cc "${CMAKE_C_COMPILER}"
                --runner-test "$<TARGET_FILE:live_overlay_preflight_test>"
                --implib-dir "${CMAKE_CURRENT_BINARY_DIR}"
                --codegen-identity-header
                "${CMAKE_CURRENT_SOURCE_DIR}/../recompiler/src/codegen_identity.h"
                --work "${CMAKE_CURRENT_BINARY_DIR}/live-shard-codegen-gate-work")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_test(
          NAME live_overlay_linux_loader_test
          COMMAND "${Python3_EXECUTABLE}"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_overlay_linux_loader_test.py"
                  --cc "${CMAKE_C_COMPILER}"
                  --runner-test "$<TARGET_FILE:live_overlay_preflight_test>"
                  --work "${CMAKE_CURRENT_BINARY_DIR}/live-overlay-linux-loader-work")
      add_test(
          NAME live_overlay_linux_process_test
          COMMAND "$<TARGET_FILE:live_overlay_preflight_test>"
                  --spawn-command
                  "${CMAKE_CURRENT_BINARY_DIR}/live-overlay-linux-process-work")
    endif()
    add_test(
        NAME m7_collect_two_instance_evidence_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_collect_two_instance_evidence.py")
    # beads-yjp.55: the coverage ingest could only ever promote the TARGET of
    # an interpreted transfer, which the finder had already discovered. The
    # code still being interpreted lives in the holes between compiled
    # functions and is recorded only in the root map. Promoting one seed per
    # interpreted span is what reaches it -- and it must stay exactly ONE, per
    # span and per mode, or the finder chops each body at every extra seed.
    add_test(
        NAME coverage_span_promotion_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_coverage_span_promotion.py")
    add_test(
        NAME coverage_generation_identity_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_coverage_generation_identity.py")
    add_test(
        NAME fw_extract_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/test_fw_extract.py")
    add_test(
        NAME live_compile_owner_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_compile_owner_test.py")
  endif()
