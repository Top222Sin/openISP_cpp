# The generator runs on the build machine, even for ARM and Android builds.
set(HALIDE_BUILD_DIR "" CACHE PATH "Path to host Halide build directory containing include/Halide.h and src/libHalide.so")
if(NOT HALIDE_BUILD_DIR AND DEFINED ENV{HALIDE_BUILD_DIR})
    set(HALIDE_BUILD_DIR "$ENV{HALIDE_BUILD_DIR}")
endif()
set(ISP_HOST_CXX "c++" CACHE STRING "Native compiler for the Halide generator")
set(ISP_AUTOSCHEDULER "Adams2019" CACHE STRING "Adams2019 or Mullapudi2016")
set_property(CACHE ISP_AUTOSCHEDULER PROPERTY STRINGS Adams2019 Mullapudi2016)
set(host_lib "${HALIDE_BUILD_DIR}/src")
set(host_inc "${HALIDE_BUILD_DIR}/include")
if(NOT EXISTS "${host_inc}/Halide.h" OR NOT EXISTS "${host_lib}/libHalide.so")
    message(FATAL_ERROR "Set HALIDE_BUILD_DIR to a host build containing include/Halide.h and src/libHalide.so")
endif()

if(ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a")
    set(aaf_target arm-64-android)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(aaf_target arm-64-linux)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(aaf_target x86-64-linux)
else()
    message(FATAL_ERROR "Unsupported AAF target: ${CMAKE_SYSTEM_PROCESSOR}")
endif()

set(schedule manual)
if(ISP_STAGE7_AUTOSCHEDULE)
    set(schedule "${ISP_AUTOSCHEDULER}")
    if(NOT schedule MATCHES "^(Adams2019|Mullapudi2016)$")
        message(FATAL_ERROR "Unknown ISP_AUTOSCHEDULER: ${schedule}")
    endif()
    string(TOLOWER "${schedule}" plugin_name)
    set(plugin "${host_lib}/autoschedulers/${plugin_name}/libautoschedule_${plugin_name}.so")
    if(NOT EXISTS "${plugin}")
        message(FATAL_ERROR "Missing host Halide plugin: ${plugin}")
    endif()
endif()

set(generator "${CMAKE_CURRENT_BINARY_DIR}/generate_aaf")
set(gen_src "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_aaf.cpp")
set(gen_dir "${CMAKE_CURRENT_BINARY_DIR}/aaf-${aaf_target}-${schedule}")
set(prefix "${gen_dir}/isp_aaf")
add_custom_command(OUTPUT "${generator}"
    COMMAND "${ISP_HOST_CXX}" -std=c++17 "${gen_src}" "-I${host_inc}" "-L${host_lib}"
        "-Wl,-rpath,${host_lib}" -lHalide -o "${generator}"
    DEPENDS "${gen_src}" "${host_inc}/Halide.h" "${host_lib}/libHalide.so"
    VERBATIM)
add_custom_command(OUTPUT "${prefix}.o" "${prefix}.h" "${prefix}.stmt" "${prefix}.schedule.txt"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${gen_dir}"
    COMMAND "${generator}" "${prefix}" "${aaf_target}" "${schedule}" ${plugin}
    DEPENDS "${generator}" ${plugin} VERBATIM)
target_sources(openisp PRIVATE "${prefix}.o" "${prefix}.h" src/layer/halide_aaf.cpp)
target_include_directories(openisp SYSTEM PRIVATE "${gen_dir}")
target_link_libraries(openisp PUBLIC ${CMAKE_DL_LIBS})
if(ANDROID)
    target_link_libraries(openisp PUBLIC log)
endif()
