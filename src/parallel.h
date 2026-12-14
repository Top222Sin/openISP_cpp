#pragma once
#include "layer.h"
#include <cstddef>

#ifdef ISP_STAGE5_THREAD_POOL
#include <functional>
#include <memory>
namespace isp {
class ThreadPool {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    ThreadPool();
    ~ThreadPool();
    void run(std::size_t count, std::size_t scale,
             const std::function<void(std::size_t,std::size_t)>& task);
};
}
#endif

namespace isp {
// Keep the serial path independent of thread libraries and environment variables.
template<class F>
void run_rows(Workspace& ws, int height, const F& f) {
#ifdef ISP_STAGE5_THREAD_POOL
    if (ws.pool) return ws.pool->run(height,1,f);
#else
    (void)ws;
#endif
    f(0,height);
}

template<class F>
void run_elements(Workspace& ws, std::size_t total, std::size_t align, const F& f) {
#ifdef ISP_STAGE5_THREAD_POOL
    if (ws.pool) return ws.pool->run(total/align,align,f);
#else
    (void)ws;
    (void)align;
#endif
    f(0,total);
}
}
