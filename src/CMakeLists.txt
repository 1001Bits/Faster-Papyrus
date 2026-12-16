# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

macro(find_commonlib_path)
    if(CommonLibName AND NOT ${CommonLibName} STREQUAL "")
        find_path(CommonLibPath
            include/REL/Relocation.h
            PATHS
                "${ROOT_DIR}/external/${CommonLibName}/${CommonLibName}/"
                "C:/Development/Buffout4/external/${CommonLibName}/${CommonLibName}/")
        if("${CommonLibPath}" STREQUAL "CommonLibPath-NOTFOUND")
            set_from_environment(${CommonLibName}Path)
            set(CommonLibPath "${${CommonLibName}Path}")
        endif()
    endif()
endmacro()

set(CommonLibName "CommonLibF4")
set_root_directory()
find_commonlib_path()
message(STATUS "Building ${PROJECT_NAME} ${PROJECT_VERSION} with ${CommonLibName} at ${CommonLibPath}.")

set(SOURCE_DIR "${ROOT_DIR}/src")
set(SOURCE_FILES
    "${SOURCE_DIR}/PCH.cpp"
    "${SOURCE_DIR}/PCH.h"
    "${SOURCE_DIR}/Config.h"
    "${SOURCE_DIR}/Runtime.h"
    "${SOURCE_DIR}/main.cpp"
    "${ROOT_DIR}/include/OpenPapyrusF4/SchedulerAPI.h"
    "${SOURCE_DIR}/api/SchedulerRegistry.cpp"
    "${SOURCE_DIR}/api/SchedulerRegistry.h"
    "${SOURCE_DIR}/engine/Addresses.h"
    "${SOURCE_DIR}/engine/BSScriptUtil.cpp"
    "${SOURCE_DIR}/engine/BSScriptUtil.h"
    "${SOURCE_DIR}/engine/OpenPapyrusVM.cpp"
    "${SOURCE_DIR}/engine/OpenPapyrusVM.h"
    "${SOURCE_DIR}/engine/VMLayout.h"
    "${SOURCE_DIR}/engine/Stack/Memory/SlabMemoryPagePolicy.cpp"
    "${SOURCE_DIR}/engine/Stack/Memory/SlabMemoryPagePolicy.h"
    "${SOURCE_DIR}/engine/Stack/Suspension/SuspendedStackManager.cpp"
    "${SOURCE_DIR}/engine/Stack/Suspension/SuspendedStackManager.h"
    "${SOURCE_DIR}/engine/Tasklet/TaskletManager.cpp"
    "${SOURCE_DIR}/engine/Tasklet/TaskletManager.h"
    "${SOURCE_DIR}/engine/Tasklet/TaskletUpdateWindow.h"
    "${SOURCE_DIR}/hook/Hooks.cpp"
    "${SOURCE_DIR}/hook/Hooks.h"
    "${SOURCE_DIR}/script/PapyrusAPI.cpp"
    "${SOURCE_DIR}/script/PapyrusAPI.h"
)

source_group(TREE "${ROOT_DIR}" FILES ${SOURCE_FILES})

set(VERSION_HEADER "${CMAKE_CURRENT_BINARY_DIR}/src/Plugin.h")
configure_file("${ROOT_DIR}/cmake/Plugin.h.in" "${VERSION_HEADER}" @ONLY)
source_group("src" FILES "${VERSION_HEADER}")

configure_file("${ROOT_DIR}/cmake/version.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/version.rc" @ONLY)

add_library(
    "${PROJECT_NAME}"
    SHARED
    ${SOURCE_FILES}
    "${VERSION_HEADER}"
    "${CMAKE_CURRENT_BINARY_DIR}/version.rc"
)

target_compile_features("${PROJECT_NAME}" PRIVATE cxx_std_23)

if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
    target_compile_options("${PROJECT_NAME}" PRIVATE
        "/EHa" "/sdl" "/utf-8" "/Zi"
        "/permissive-" "/Zc:preprocessor"
        "/wd4324"
        "$<$<CONFIG:DEBUG>:>"
        "$<$<CONFIG:RELEASE>:/Zc:inline;/JMC-;/Ob3>"
    )
    target_link_options("${PROJECT_NAME}" PRIVATE
        "$<$<CONFIG:DEBUG>:/INCREMENTAL;/OPT:NOREF;/OPT:NOICF>"
        "$<$<CONFIG:RELEASE>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF;/DEBUG:FULL>"
    )
endif()

target_include_directories("${PROJECT_NAME}" PRIVATE
    "${ROOT_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/src"
    "${SOURCE_DIR}"
)

if(DEFINED CommonLibPath AND NOT "${CommonLibPath}" STREQUAL "" AND IS_DIRECTORY "${CommonLibPath}")
    add_subdirectory("${CommonLibPath}" "${CommonLibName}")
    include("${ROOT_DIR}/cmake/CommonLibAE.cmake")
else()
    message(FATAL_ERROR "Variable ${CommonLibName}Path is not set or in external/.")
endif()

find_package(fmt REQUIRED CONFIG)
find_package(spdlog REQUIRED CONFIG)
find_package(mmio REQUIRED CONFIG)
find_package(xbyak REQUIRED CONFIG)

add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
add_compile_definitions(_SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING)

target_link_libraries("${PROJECT_NAME}" PRIVATE
    CommonLibF4::CommonLibF4
    fmt::fmt
    mmio::mmio
    spdlog::spdlog
    xbyak::xbyak
)

target_compile_definitions("${PROJECT_NAME}" PRIVATE F4SE_SUPPORT_XBYAK)
target_compile_definitions(CommonLibF4 PUBLIC F4SE_SUPPORT_XBYAK _SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING)

target_precompile_headers("${PROJECT_NAME}" PRIVATE "${SOURCE_DIR}/PCH.h")

set(ZIP_DIR "${CMAKE_CURRENT_BINARY_DIR}/zip")
add_custom_target(build-time-make-directory ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ZIP_DIR}" "${ZIP_DIR}/F4SE/Plugins/" "${ZIP_DIR}/Scripts/Source/User/")

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${ZIP_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ZIP_DIR}/F4SE/Plugins/" "${ZIP_DIR}/Scripts/Source/User/"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}> "${ZIP_DIR}/F4SE/Plugins/"
    COMMAND ${CMAKE_COMMAND} -E copy "${ROOT_DIR}/data/Data/F4SE/Plugins/OpenPapyrusF4.ini" "${ZIP_DIR}/F4SE/Plugins/"
    COMMAND ${CMAKE_COMMAND} -E copy "${ROOT_DIR}/data/Data/Scripts/Source/User/PapyrusVM.psc" "${ZIP_DIR}/Scripts/Source/User/"
)

if(EXISTS "${ROOT_DIR}/data/Data/Scripts/PapyrusVM.pex")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy "${ROOT_DIR}/data/Data/Scripts/PapyrusVM.pex" "${ZIP_DIR}/Scripts/"
    )
endif()

set(TARGET_ZIP "${PROJECT_NAME}-${PROJECT_VERSION}.7z")
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E tar cf "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_ZIP}" --format=7zip -- .
    WORKING_DIRECTORY "${ZIP_DIR}"
)
