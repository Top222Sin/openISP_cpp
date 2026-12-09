#pragma once
// 并行执行基础设施。
//
// 设计取舍:
//   - 只用 C++17 标准库（std::thread），不引入 TBB/OpenMP 依赖，
//     这样保持既有 CMake 的零第三方依赖特性，交叉编译到 ARM 也不受影响。
//   - 线程按「每次并行调用创建一次」的简单模型。ISP 每帧 15 个阶段，
//     逐阶段创建线程（每阶段几十微秒）相对单帧耗时（串行 1.4s）可忽略；
//     换来实现简单、无全局状态、无锁。若实测线程创建成为瓶颈，再换常驻池。
//   - 关闭宏时 run_rows/run_elements 直接串行调用，零开销、零依赖，
//     保证 -DISP_MULTITHREAD=OFF 与引入并行前逐字节等价，可作基准对照。
//
// 线程数来源优先级:
//   OMP_NUM_THREADS > hardware_concurrency() > 1

#include <cstddef>
#include <cstdlib>
#include <thread>
#include <vector>

namespace isp {

/// 实际用于并行的线程数；1 表示串行。
inline int isp_thread_count() {
#ifdef ISP_MULTITHREAD
    if (const char* env = std::getenv("OMP_NUM_THREADS")) {
        const int n = std::atoi(env);
        if (n > 0) return n;
    }
    const unsigned hw = std::thread::hardware_concurrency();
    return hw ? static_cast<int>(hw) : 1;
#else
    return 1;
#endif
}

/// 按行并行：把 [0,height) 切给 N 个线程，每线程调一次 f(begin,end)。
/// 要求 f 之间只写各自的输出行、只读输入，无跨行依赖。
///
/// 行数 < 2*threads 时不并行：每线程创建约 20-40us，会盖过切分收益。
template <typename F>
inline void run_rows(int height, F&& f) {
#ifdef ISP_MULTITHREAD
    const int threads = isp_thread_count();
    if (threads > 1 && height >= threads * 2) {
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(threads - 1));
        const int chunk = height / threads;
        // t=1..threads-1 各起一个线程；[0,chunk) 留给主线程，
        // 最后一块吸收 height % threads 的余数，保证覆盖完整且不重叠。
        for (int t = 1; t < threads; ++t) {
            const int b = t * chunk;
            const int e = (t == threads - 1) ? height : b + chunk;
            // 异常不能跨线程传播；ISP 各层均无异常路径（分配都在循环前完成）。
            pool.emplace_back(f, b, e);
        }
        f(0, chunk);  // 主线程分担第一块
        for (auto& th : pool) th.join();
        return;
    }
#endif
    f(0, height);
}

/// 按元素区间并行：用于逐元素的扁平循环（3x3 矩阵、查表）。
/// align = 一个不可分割单元含多少元素（3 通道像素 = 3），
/// 保证不会把像素从中间切开。
template <typename F>
inline void run_elements(std::size_t total, std::size_t align, F&& f) {
#ifdef ISP_MULTITHREAD
    const int threads = isp_thread_count();
    if (threads > 1 && total >= align * 64 * static_cast<std::size_t>(threads)) {
        const std::size_t units = total / align;
        const std::size_t per = units / static_cast<std::size_t>(threads);
        std::vector<std::thread> pool;
        pool.reserve(static_cast<std::size_t>(threads - 1));
        for (int t = 1; t < threads; ++t) {
            const std::size_t b = static_cast<std::size_t>(t) * per * align;
            const std::size_t e = (t == threads - 1) ? total : b + per * align;
            pool.emplace_back([&f, b, e] { f(b, e); });
        }
        f(0, per * align);
        for (auto& th : pool) th.join();
        return;
    }
#endif
    f(0, total);
}

}  // namespace isp
