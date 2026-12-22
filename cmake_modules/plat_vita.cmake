macro(plat_initialize)
    message(STATUS "Targeting PlayStation Vita (sceGxm)")

    option(VITA_MOTS_BUILD "Build Mysteries of the Sith VPK instead of Dark Forces II" OFF)

    if(VITA_MOTS_BUILD)
        set(BIN_NAME "openjkmots")
        set(VITA_TITLE_ID "JKMOTS001")
        set(VITA_APP_NAME "JK: Mysteries of the Sith")
        set(VPK_NAME "openjkmots_vita.vpk")
        add_definitions(-DVITA_MOTS_BUILD)
    else()
        set(BIN_NAME "openjkdf2")
        set(VITA_TITLE_ID "JKDF20001")
        set(VITA_APP_NAME "Jedi Knight: DF2")
        set(VPK_NAME "openjkdf2_vita.vpk")
    endif()

    if(DEFINED ENV{VITA_AUTOBOOT_MAP})
        add_compile_definitions(VITA_AUTOBOOT_MAP="$ENV{VITA_AUTOBOOT_MAP}")
        message(STATUS "Vita autoboot map: $ENV{VITA_AUTOBOOT_MAP}")
    endif()

    # Locate VitaSDK CMake helper (vita_create_self / vita_create_vpk)
    if(DEFINED ENV{VITASDK})
        include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
    else()
        message(FATAL_ERROR "VITASDK environment variable is not set!")
    endif()

    # Locate psp2cgc for offline .cg -> .gxp shader compilation
    find_program(PSP2CGC_BIN NAMES psp2cgc psp2cgc.exe
        HINTS
            "$ENV{SCE_PSP2_SDK_DIR}/host_tools/bin"
            "$ENV{VITASDK}/bin"
    )
    if(NOT PSP2CGC_BIN)
        message(FATAL_ERROR "psp2cgc not found! Set SCE_PSP2_SDK_DIR or put psp2cgc in PATH.")
    endif()
    message(STATUS "Found psp2cgc: ${PSP2CGC_BIN}")

    add_definitions(-DPLAT_MISSING_WIN32)
    add_definitions(-DTARGET_VITA)
    add_definitions(-D_XOPEN_SOURCE=500)
    add_definitions(-D_DEFAULT_SOURCE)
    add_definitions(-DSMK_FAST)

    # Feature flags: full PC-quality DF2/MotS engine, native sceGxm + sceAudio, no SDL2/GL/OpenAL
    set(TARGET_USE_PHYSFS FALSE)
    set(TARGET_USE_GAMENETWORKINGSOCKETS FALSE)
    set(TARGET_USE_LIBSMACKER TRUE)
    set(TARGET_USE_LIBSMUSHER TRUE)
    set(TARGET_USE_SDL2 FALSE)
    set(TARGET_USE_OPENGL FALSE)
    set(TARGET_USE_OPENGL11 FALSE)
    set(TARGET_USE_OPENAL FALSE)
    set(TARGET_POSIX TRUE)
    set(TARGET_NO_BLOBS TRUE)
    set(TARGET_CAN_JKGM FALSE)
    set(OPENJKDF2_NO_ASAN TRUE)
    set(TARGET_USE_CURL FALSE)
    set(TARGET_FIND_OPENAL FALSE)
    set(TARGET_NO_MULTIPLAYER_MENUS TRUE)
    set(TARGET_CAN_DROIDWORKS FALSE)
    set(TARGET_BUILD_TESTS FALSE)
    set(SDL2_COMMON_LIBS "")

    set(TARGET_VITA TRUE)

    # ARM Cortex-A9 + NEON + hard-float. Keep FP math deterministic (-fno-fast-math /
    # -ffp-contract=off) so physics raycasts and move-and-slide collisions are exact.
    add_compile_options(
        -O3
        -mcpu=cortex-a9
        -mfpu=neon
        -mfloat-abi=hard
        -fno-fast-math
        -fno-unsafe-math-optimizations
        -ffp-contract=off
        -fomit-frame-pointer
        -ffunction-sections
        -fdata-sections
        -Wall
        -Wno-unused-variable
        -Wno-parentheses
        -Wno-missing-braces
        -Wno-unknown-pragmas
        -Wno-unused-value
    )
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-error=implicit-function-declaration -Wno-error=incompatible-pointer-types -Wno-error=int-conversion -Wno-implicit-function-declaration")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti -ffp-contract=off")
    add_link_options(-Wl,--gc-sections)

    # Include directory for generated shader header (vita_shaders_gxp.h)
    include_directories(${CMAKE_CURRENT_BINARY_DIR}/generated)
endmacro()

macro(plat_specific_deps)
    set(SDL2_COMMON_LIBS "")

    # Compile offline Cg shaders -> .gxp -> generated/vita_shaders_gxp.h
    set(VITA_SHADER_DIR "${PROJECT_SOURCE_DIR}/src/Platform/Vita/shaders")
    set(VITA_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/shaders")
    file(MAKE_DIRECTORY "${VITA_SHADER_OUT_DIR}")

    set(VITA_VP_SHADERS world_v menu_v)
    set(VITA_FP_SHADERS world_opaque_f world_alphatest_f world_solid_f menu_f)
    set(VITA_GXP_FILES "")

    foreach(_sh ${VITA_VP_SHADERS})
        set(_src "${VITA_SHADER_DIR}/${_sh}.cg")
        set(_out "${VITA_SHADER_OUT_DIR}/${_sh}.gxp")
        add_custom_command(
            OUTPUT "${_out}"
            COMMAND "${PSP2CGC_BIN}" -profile sce_vp_psp2 -fastprecision -O4 "${_src}" -o "${_out}"
            DEPENDS "${_src}"
            COMMENT "Compiling Vita vertex shader ${_sh}.cg"
            VERBATIM
        )
        list(APPEND VITA_GXP_FILES "${_out}")
    endforeach()

    foreach(_sh ${VITA_FP_SHADERS})
        set(_src "${VITA_SHADER_DIR}/${_sh}.cg")
        set(_out "${VITA_SHADER_OUT_DIR}/${_sh}.gxp")
        add_custom_command(
            OUTPUT "${_out}"
            COMMAND "${PSP2CGC_BIN}" -profile sce_fp_psp2 -fastprecision -O4 "${_src}" -o "${_out}"
            DEPENDS "${_src}"
            COMMENT "Compiling Vita fragment shader ${_sh}.cg"
            VERBATIM
        )
        list(APPEND VITA_GXP_FILES "${_out}")
    endforeach()

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(VITA_SHADERS_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/vita_shaders_gxp.h")
    add_custom_command(
        OUTPUT "${VITA_SHADERS_HEADER}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/gxp_to_c.py" "${VITA_SHADERS_HEADER}" ${VITA_GXP_FILES}
        DEPENDS ${VITA_GXP_FILES} "${PROJECT_SOURCE_DIR}/scripts/gxp_to_c.py"
        COMMENT "Embedding Vita .gxp shaders into vita_shaders_gxp.h"
        VERBATIM
    )
    add_custom_target(vita_generate_shaders DEPENDS "${VITA_SHADERS_HEADER}")
    add_dependencies(sith_engine vita_generate_shaders)
endmacro()

macro(plat_link_and_package)
    target_link_libraries(sith_engine PRIVATE nlohmann_json::nlohmann_json)
    target_link_libraries(${BIN_NAME} PRIVATE
        vorbisfile
        vorbis
        ogg
        png16
        z
        m
        SceGxm_stub
        SceDisplay_stub
        SceCtrl_stub
        SceTouch_stub
        SceAudio_stub
        SceAvPlayer_stub
        ScePower_stub
        SceSysmodule_stub
        SceAppMgr_stub
        SceCommonDialog_stub
        SceKernelThreadMgr_stub
    )

    set(VITA_VERSION "01.00")
    set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

    if(VITA_MOTS_BUILD)
        set(VITA_LIVEAREA_DIR "${PROJECT_SOURCE_DIR}/livearea/MOTS")
    else()
        set(VITA_LIVEAREA_DIR "${PROJECT_SOURCE_DIR}/livearea/DF2")
    endif()

    set(VITA_VPK_EXTRA_FILES "")
    if(EXISTS "${VITA_LIVEAREA_DIR}/sce_sys")
        file(GLOB_RECURSE _vita_sce_sys_files RELATIVE "${VITA_LIVEAREA_DIR}" "${VITA_LIVEAREA_DIR}/sce_sys/*")
        foreach(_rel ${_vita_sce_sys_files})
            if(NOT "${_rel}" STREQUAL "sce_sys/param.sfo")
                list(APPEND VITA_VPK_EXTRA_FILES FILE "${VITA_LIVEAREA_DIR}/${_rel}" "${_rel}")
            endif()
        endforeach()
    endif()

    vita_create_self("${BIN_NAME}.self" ${BIN_NAME})
    vita_create_vpk("${VPK_NAME}" "${VITA_TITLE_ID}" "${BIN_NAME}.self"
        VERSION "${VITA_VERSION}"
        NAME "${VITA_APP_NAME}"
        ${VITA_VPK_EXTRA_FILES}
    )
endmacro()

macro(plat_extra_deps)
endmacro()
