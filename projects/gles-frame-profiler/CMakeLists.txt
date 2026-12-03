# gles-frame-profiler — in-app CPU + GPU frame profiling for GLES 3 / EGL apps on Linux.
# For now: the probe gles_probe, which reports what the driver offers for GPU timing.
#
# Host:    cmake --preset dev && cmake --build --preset dev && ctest --preset dev
# Target:  source the SDK's environment-setup-* script, then
#          cmake -B build/target -DCMAKE_BUILD_TYPE=Release && cmake --build build/target
cmake_minimum_required(VERSION 3.21)

project(gles_frame_profiler
    VERSION 0.0.1
    DESCRIPTION "In-app CPU + GPU frame profiling for GLES 3 / EGL on Linux"
    LANGUAGES CXX)

option(GFP_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})

find_package(PkgConfig REQUIRED)
pkg_check_modules(GFP_GL REQUIRED IMPORTED_TARGET egl glesv2)
find_package(Threads REQUIRED)

add_executable(gles_probe tools/gles_probe.cpp)
target_compile_features(gles_probe PRIVATE cxx_std_17)
set_target_properties(gles_probe PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(gles_probe PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(gles_probe PRIVATE PkgConfig::GFP_GL Threads::Threads)

if(GFP_BUILD_TESTS)
    enable_testing()
    # The probe runs through on whatever GPU the host's EGL picks (what the driver offers is the
    # report, not a pass criterion); skipped (exit 77) without a GLES 3 context.
    add_test(NAME gles_probe.default COMMAND gles_probe --no-lists --reps 3 --target-ms 1)
    set_tests_properties(gles_probe.default PROPERTIES SKIP_RETURN_CODE 77
        PASS_REGULAR_EXPRESSION "best GPU timing method")
    # The same through Mesa's software rasterizer, if glvnd and Mesa are installed: the TI
    # stack also runs its GLES driver behind a Mesa EGL front end.
    set(_mesa_vendor /usr/share/glvnd/egl_vendor.d/50_mesa.json)
    if(EXISTS ${_mesa_vendor})
        add_test(NAME gles_probe.mesa_software COMMAND gles_probe --no-lists --reps 3 --target-ms 1 --size 256 --tess-max-level 16)
        set_tests_properties(gles_probe.mesa_software PROPERTIES SKIP_RETURN_CODE 77
            PASS_REGULAR_EXPRESSION "best GPU timing method"
            ENVIRONMENT "__EGL_VENDOR_LIBRARY_FILENAMES=${_mesa_vendor};LIBGL_ALWAYS_SOFTWARE=1")
    endif()
endif()
