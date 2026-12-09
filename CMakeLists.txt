cmake_minimum_required(VERSION 3.16)
project(openisp_cpp LANGUAGES CXX)
add_library(openisp STATIC
    src/config.cpp src/pipeline.cpp src/layer/bayer.cpp src/layer/color.cpp src/layer/yuv.cpp)
target_include_directories(openisp PUBLIC include PRIVATE src)
target_compile_features(openisp PUBLIC cxx_std_17)
target_compile_options(openisp PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
add_executable(isp_cli tools/isp_cli.cpp)
target_link_libraries(isp_cli PRIVATE openisp)
target_compile_options(isp_cli PRIVATE -Wall -Wextra -Wpedantic)
# Keep frame pointers for Android simpleperf call chains.
option(ISP_FRAME_POINTERS "Keep frame pointers for profiling" ON)
if(ISP_FRAME_POINTERS)
    target_compile_options(openisp PRIVATE -fno-omit-frame-pointer)
    target_compile_options(isp_cli PRIVATE -fno-omit-frame-pointer)
endif()

# ── 多线程开关 ────────────────────────────────────────────────────────────
# ON  : 各层按行/按元素切分到多线程（线程数 = OMP_NUM_THREADS 或
#       hardware_concurrency）。默认开启。
# OFF : 完全串行，与引入并行之前的实现逐字节一致，用于基准对照与
#       单核/低功耗目标。
#
# 用法:
#   cmake -S . -B build/x86 -DISP_MULTITHREAD=OFF   # 串行基准
#   cmake -S . -B build/x86 -DISP_MULTITHREAD=ON    # 默认
#
# 运行时可用环境变量限制线程数（无需重编译）:
#   OMP_NUM_THREADS=4 ./isp_cli benchmark ...
# ── NLM 开关 ──────────────────────────────────────────────────────────────
# OFF (默认): 停用非局部均值，CSC 的 Y 通道直通给 BNF。
#             实测 NLM 占单帧 81.9%（1183 ms / 1445 ms），是绝对瓶颈；
#             停用后降噪由下游 BNF（双边滤波）承担。
# ON         : 保留原 NLM 实现（搜索窗 6x6、patch 3x3、每像素 35 次 exp）。
#             用于 A/B 对照或需要最高画质的场景。
#
# 注意：切到 OFF 会改变输出图像（降噪变弱），Python 参考侧需同步停用，
#       否则 03_accuracy.py 的逐阶段比对必然不一致。
option(ISP_ENABLE_NLM "Enable Non-Local Means denoising (off = passthrough)" OFF)
if(ISP_ENABLE_NLM)
    target_compile_definitions(openisp PRIVATE ISP_ENABLE_NLM=1)
    message(STATUS "openisp: NLM ENABLED")
else()
    message(STATUS "openisp: NLM DISABLED (CSC luma passes through)")
endif()

option(ISP_MULTITHREAD "Enable multi-threaded layer execution" ON)
if(ISP_MULTITHREAD)
    find_package(Threads REQUIRED)
    # PUBLIC: 定义要传播到 isp_cli 及任何链接 openisp 的调用方，
    # 否则 parallel.h 里的分支在调用方编译单元中会被裁掉。
    target_compile_definitions(openisp PUBLIC ISP_MULTITHREAD=1)
    target_link_libraries(openisp PUBLIC Threads::Threads)
    message(STATUS "openisp: multi-threading ENABLED")
else()
    message(STATUS "openisp: multi-threading DISABLED (serial baseline)")
endif()
