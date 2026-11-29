# -----------------------------------------------------------------------------
# CMakeLists.txt - RISE Blender native bridge (Windows / MSVC)
#
# Builds `rise_blender_bridge.dll` linked against the pre-built RISE static
# library (`bin/RISE.lib` for Release/RelWithDebInfo, `dbin/RISE.lib` for Debug)
# produced by `build/VS2022/RISE.sln` (Library.vcxproj).
#
# Prerequisites:
#   1. Build Library.vcxproj in Release (or Debug) x64 via build/VS2022/RISE.sln.
#   2. OIDN in extlib/oidn/install (override with -DOIDN_DIR=<path>).
#   3. OpenPGL in C:/Dev/openpgl-install or extlib/openpgl/install
#      (override with -DOPENPGL_DIR=<path>).
#   4. Optional: OpenVDB + TBB (override with -DOPENVDB_DIR=<path>).
#
# Usage:
#   cmake -S src/Blender/native -B src/Blender/native/_out -G "Visual Studio 17 2022" -A x64
#   cmake --build src/Blender/native/_out --config Release
#
# Output:
#   src/Blender/native/rise_blender_bridge.dll (plus staged runtime DLLs)
# -----------------------------------------------------------------------------

cmake_minimum_required(VERSION 3.20)
project(rise_blender_bridge CXX)

if(NOT MSVC)
    message(FATAL_ERROR
        "This CMakeLists.txt targets Windows/MSVC. On macOS/Linux use: "
        "make -C src/Blender/native")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

set(RISE_ROOT        "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(RISE_VS2022_DIR  "${RISE_ROOT}/build/VS2022")
set(RISE_LIB_INCLUDE "${RISE_ROOT}/src/Library")

set(VCPKG_INSTALLED   "${RISE_VS2022_DIR}/vcpkg_installed/x64-windows/x64-windows")
set(VCPKG_INCLUDE     "${VCPKG_INSTALLED}/include")
set(VCPKG_LIB_RELEASE "${VCPKG_INSTALLED}/lib")
set(VCPKG_LIB_DEBUG   "${VCPKG_INSTALLED}/debug/lib")

# OIDN (matches build/VS2022/Library/Library.vcxproj & build/cmake/rise-tests)
if(NOT DEFINED OIDN_DIR)
    set(_oidn_extlib "${RISE_ROOT}/extlib/oidn/install")
    if(EXISTS "${_oidn_extlib}/lib/OpenImageDenoise.lib")
        set(OIDN_DIR "${_oidn_extlib}")
    endif()
endif()

# OpenPGL (matches build/VS2022/Library/Library.vcxproj & build/cmake/rise-tests)
if(NOT DEFINED OPENPGL_DIR)
    if(EXISTS "${RISE_ROOT}/extlib/openpgl/install/lib/openpgl.lib")
        set(OPENPGL_DIR "${RISE_ROOT}/extlib/openpgl/install")
    elseif(EXISTS "C:/Dev/openpgl-install/lib/openpgl.lib")
        set(OPENPGL_DIR "C:/Dev/openpgl-install")
    endif()
endif()

add_library(rise_blender_bridge SHARED
    rise_blender_bridge.cpp
    rise_blender_bridge.h
)

set_target_properties(rise_blender_bridge PROPERTIES
    PREFIX ""
    OUTPUT_NAME "rise_blender_bridge"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE        "${CMAKE_CURRENT_LIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_CURRENT_LIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL     "${CMAKE_CURRENT_LIST_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG          "${CMAKE_CURRENT_LIST_DIR}"
)

target_include_directories(rise_blender_bridge PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${RISE_LIB_INCLUDE}"
)
if(EXISTS "${VCPKG_INCLUDE}")
    target_include_directories(rise_blender_bridge PRIVATE
        "${VCPKG_INCLUDE}"
        "${VCPKG_INCLUDE}/OpenEXR"
        "${VCPKG_INCLUDE}/Imath"
    )
endif()

# Match Library.vcxproj ABI-critical compile definitions
target_compile_definitions(rise_blender_bridge PRIVATE
    WIN32
    _WINDOWS
    _USRDLL
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    COLORS_RGB
    MERSENNE53
    NO_TIFF_SUPPORT
    IMATH_HALF_NO_LOOKUP_TABLE
    $<$<NOT:$<CONFIG:Debug>>:RISE_ENABLE_PROFILING>
)

target_compile_options(rise_blender_bridge PRIVATE
    /W3
    /EHsc
    /bigobj
    /Zc:__cplusplus
    /permissive-
    /utf-8
    /wd4250
)

# Link against pre-built RISE.lib
target_link_libraries(rise_blender_bridge PRIVATE
    $<$<NOT:$<CONFIG:Debug>>:${RISE_ROOT}/bin/RISE.lib>
    $<$<CONFIG:Debug>:${RISE_ROOT}/dbin/RISE.lib>
)

# Link vcpkg static/import libs if present
if(EXISTS "${VCPKG_LIB_RELEASE}")
    file(GLOB _vcpkg_rel_libs "${VCPKG_LIB_RELEASE}/*.lib")
    target_link_libraries(rise_blender_bridge PRIVATE $<$<NOT:$<CONFIG:Debug>>:${_vcpkg_rel_libs}>)
endif()
if(EXISTS "${VCPKG_LIB_DEBUG}")
    file(GLOB _vcpkg_dbg_libs "${VCPKG_LIB_DEBUG}/*.lib")
    target_link_libraries(rise_blender_bridge PRIVATE $<$<CONFIG:Debug>:${_vcpkg_dbg_libs}>)
endif()

# OIDN (required when RISE.lib was built with RISE_ENABLE_OIDN)
if(DEFINED OIDN_DIR AND EXISTS "${OIDN_DIR}/lib/OpenImageDenoise.lib")
    target_compile_definitions(rise_blender_bridge PRIVATE RISE_ENABLE_OIDN)
    target_include_directories(rise_blender_bridge PRIVATE "${OIDN_DIR}/include")
    target_link_libraries(rise_blender_bridge PRIVATE "${OIDN_DIR}/lib/OpenImageDenoise.lib")
    if(EXISTS "${OIDN_DIR}/lib/OpenImageDenoise_core.lib")
        target_link_libraries(rise_blender_bridge PRIVATE "${OIDN_DIR}/lib/OpenImageDenoise_core.lib")
    endif()
endif()

# OpenPGL (required when RISE.lib was built with RISE_ENABLE_OPENPGL)
if(DEFINED OPENPGL_DIR AND EXISTS "${OPENPGL_DIR}/lib/openpgl.lib")
    target_compile_definitions(rise_blender_bridge PRIVATE RISE_ENABLE_OPENPGL)
    target_include_directories(rise_blender_bridge PRIVATE "${OPENPGL_DIR}/include")
    target_link_libraries(rise_blender_bridge PRIVATE "${OPENPGL_DIR}/lib/openpgl.lib")
endif()

# Optional OpenVDB
if(DEFINED OPENVDB_DIR AND EXISTS "${OPENVDB_DIR}/include/openvdb/openvdb.h")
    target_compile_definitions(rise_blender_bridge PRIVATE RISE_BLENDER_ENABLE_OPENVDB)
    target_include_directories(rise_blender_bridge SYSTEM PRIVATE "${OPENVDB_DIR}/include")
    file(GLOB _vdb_libs "${OPENVDB_DIR}/lib/*openvdb*.lib" "${OPENVDB_DIR}/lib/*tbb*.lib")
    target_link_libraries(rise_blender_bridge PRIVATE ${_vdb_libs})
endif()

# Windows system libraries required by RISE.lib (Win32 console/window, TLS, sockets)
target_link_libraries(rise_blender_bridge PRIVATE
    ws2_32
    user32
    gdi32
    bcrypt
    advapi32
    winhttp
)

# Stage runtime DLLs from bin/ (or dbin/) next to rise_blender_bridge.dll so
# Blender's Python ctypes.CDLL loads dependencies without extra PATH edits.
set(_rise_dll_src "$<IF:$<CONFIG:Debug>,${RISE_ROOT}/dbin,${RISE_ROOT}/bin>")
add_custom_command(TARGET rise_blender_bridge POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${_rise_dll_src}" "${CMAKE_CURRENT_LIST_DIR}/runtime_dlls"
    COMMENT "Staging RISE runtime DLLs for Windows Blender bridge"
)
