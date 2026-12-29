cmake_minimum_required(VERSION 3.20)
project(gst-pahoe VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)

# --- GStreamer dependencies ---
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
    gstreamer-1.0>=1.24
    gstreamer-base-1.0>=1.24
    gstreamer-video-1.0>=1.24
    gstreamer-allocators-1.0>=1.24
)

# --- Locate pahoehoe C/C++20 SDK (installed CMake package or sibling checkout) ---
find_package(pahoe CONFIG QUIET)
set(GST_PAHOE_EXTRA_RPATHS "")

if(TARGET pahoe::pahoe_cpp AND TARGET pahoe::pahoe_slang)
    message(STATUS "Found installed pahoehoe CMake package: ${pahoe_DIR}")
    set(GST_PAHOE_LINK_LIBS pahoe::pahoe_cpp pahoe::pahoe_slang)
else()
    set(PAHOE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../pahoehoe" CACHE PATH "Path to pahoehoe checkout")
    find_path(PAHOE_INCLUDE_DIR
        NAMES pahoe/pahoe.hpp
        HINTS "${PAHOE_ROOT}/csrc/include" /usr/include /usr/local/include
    )
    find_path(PAHOE_RAW_INCLUDE_DIR
        NAMES pahoe_runtime.h
        HINTS "${PAHOE_ROOT}/csrc" "${PAHOE_INCLUDE_DIR}/pahoe"
    )
    find_library(PAHOE_LIBRARY
        NAMES pahoe
        HINTS "${PAHOE_ROOT}/build" "${PAHOE_ROOT}/build-c-sdk" /usr/lib /usr/local/lib
    )
    find_library(PAHOE_SLANG_LIBRARY
        NAMES pahoe_slang
        HINTS "${PAHOE_ROOT}/build" "${PAHOE_ROOT}/build-c-sdk" /usr/lib /usr/local/lib
    )
    if(NOT PAHOE_INCLUDE_DIR OR NOT PAHOE_LIBRARY OR NOT PAHOE_SLANG_LIBRARY)
        message(FATAL_ERROR
            "Could not find pahoehoe C++20 SDK (pahoe.hpp, libpahoe.so, libpahoe_slang.so). "
            "Install pahoehoe C SDK or pass -DPAHOE_ROOT=/path/to/pahoehoe.")
    endif()
    message(STATUS "Using pahoehoe checkout headers: ${PAHOE_INCLUDE_DIR}")
    message(STATUS "Using libpahoe: ${PAHOE_LIBRARY}")
    message(STATUS "Using libpahoe_slang: ${PAHOE_SLANG_LIBRARY}")

    get_filename_component(_pahoe_lib_dir "${PAHOE_LIBRARY}" DIRECTORY)
    list(APPEND GST_PAHOE_EXTRA_RPATHS "${_pahoe_lib_dir}")
    if(EXISTS "${PAHOE_ROOT}/.pixi/envs/default/lib")
        list(APPEND GST_PAHOE_EXTRA_RPATHS "${PAHOE_ROOT}/.pixi/envs/default/lib")
    endif()

    add_library(gstpahoe_pahoe_fallback INTERFACE)
    target_include_directories(gstpahoe_pahoe_fallback INTERFACE
        "${PAHOE_INCLUDE_DIR}"
        "${PAHOE_RAW_INCLUDE_DIR}"
    )
    target_link_libraries(gstpahoe_pahoe_fallback INTERFACE
        "${PAHOE_LIBRARY}"
        "${PAHOE_SLANG_LIBRARY}"
    )
    set(GST_PAHOE_LINK_LIBS gstpahoe_pahoe_fallback)
endif()

# --- GStreamer plugin: libgstpahoe.so ---
add_library(gstpahoe MODULE
    src/gstpahoe_plugin.cpp
    src/gstpahoefilter.cpp
)
target_include_directories(gstpahoe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
# Treat GStreamer headers as SYSTEM so our own C++20 code stays clean under -Wall -Wextra
target_include_directories(gstpahoe SYSTEM PRIVATE
    ${GST_INCLUDE_DIRS}
)
target_link_libraries(gstpahoe PRIVATE
    PkgConfig::GST
    ${GST_PAHOE_LINK_LIBS}
)
target_compile_definitions(gstpahoe PRIVATE
    PACKAGE="gst-pahoe"
    PACKAGE_VERSION="${PROJECT_VERSION}"
    GST_PAHOE_LICENSE="MIT/X11"
    GST_PAHOE_ORIGIN="https://github.com/billyblackburn/gst-pahoe"
)
set_target_properties(gstpahoe PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "gstpahoe"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    BUILD_RPATH "${GST_PAHOE_EXTRA_RPATHS}"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(gstpahoe PRIVATE -Wall -Wextra)
endif()

install(TARGETS gstpahoe
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/gstreamer-1.0"
)
install(DIRECTORY shaders/
    DESTINATION "${CMAKE_INSTALL_DATADIR}/gst-pahoe/shaders"
    FILES_MATCHING PATTERN "*.slang"
)

# --- Tests ---
option(GST_PAHOE_BUILD_TESTS "Build gst-pahoe GStreamer pipeline tests" ON)
if(GST_PAHOE_BUILD_TESTS)
    enable_testing()
    pkg_check_modules(GST_APP REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.24)
    add_executable(test_pahoefilter tests/test_pahoefilter.cpp)
    target_include_directories(test_pahoefilter SYSTEM PRIVATE
        ${GST_INCLUDE_DIRS}
        ${GST_APP_INCLUDE_DIRS}
    )
    target_link_libraries(test_pahoefilter PRIVATE
        PkgConfig::GST
        PkgConfig::GST_APP
    )
    target_compile_definitions(test_pahoefilter PRIVATE
        GST_PAHOE_PLUGIN_DIR="${CMAKE_CURRENT_BINARY_DIR}"
        GST_PAHOE_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders"
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_pahoefilter PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME test_pahoefilter COMMAND test_pahoefilter)
    set_tests_properties(test_pahoefilter PROPERTIES
        ENVIRONMENT "GST_PLUGIN_PATH=${CMAKE_CURRENT_BINARY_DIR}"
    )
endif()
