#include "parallel.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace isp {
namespace {
unsigned setting(const char* key, unsigned fallback, unsigned limit) {
    const char* s=std::getenv(key);
    if (!s) return fallback;
    char* end=nullptr;
    long n=std::strtol(s,&end,10);
    return *end || n<=0 ? fallback : std::min<long>(limit,n);
}
}

// One handle admits one frame at a time. Each dispatch completes before
// the stage's captures or its input buffers can go out of scope.
struct ThreadPool::Impl {
    using Task=std::function<void(std::size_t,std::size_t)>;
    std::vector<std::thread> workers;
    std::mutex mutex;
    std::condition_variable start, done;
    bool stopping=false;
    unsigned epoch=0, pending=0;
    const unsigned tasks_per_thread=setting("ISP_TASKS_PER_THREAD",4,64);
    std::atomic<std::size_t> next{0};
    std::size_t count=0, grain=0, scale=0;
    const Task* task=nullptr;
    std::exception_ptr failure;

    Impl() {
        unsigned n=setting("OMP_NUM_THREADS",std::max(1u,std::thread::hardware_concurrency()),256);
        try {
            for (unsigned i=1; i<n; ++i) workers.emplace_back([this] { worker(); });
        } catch (...) {
            shutdown();
            throw;
        }
    }
    ~Impl() { shutdown(); }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping=true;
        }
        start.notify_all();
        for (auto& t:workers) t.join();
    }
    void consume() {
        try {
            for (;;) {
                const auto i=next.fetch_add(grain,std::memory_order_relaxed);
                if (i>=count) break;
                (*task)(i*scale,std::min(i+grain,count)*scale);
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!failure) failure=std::current_exception();
        }
    }
    void worker() {
        unsigned seen=0;
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            start.wait(lock,[&]{ return stopping || seen!=epoch; });
            if (stopping) return;
            seen=epoch;
            lock.unlock();
            consume();
            lock.lock();
            if (--pending==0) done.notify_one();
        }
    }
    void run(std::size_t n, std::size_t align, const Task& fn) {
        if (workers.empty() || n<2) return fn(0,n*align);
        std::unique_lock<std::mutex> lock(mutex);
        const auto chunks=(workers.size()+1)*tasks_per_thread;
        grain=(n+chunks-1)/chunks;
        count=n;
        scale=align;
        task=&fn;
        failure=nullptr;
        next=0;
        pending=workers.size();
        ++epoch;
        lock.unlock();
        start.notify_all();
        consume();
        lock.lock();
        done.wait(lock,[&]{return pending==0;});
        task=nullptr;
        if (failure) std::rethrow_exception(failure);
    }
};

ThreadPool::ThreadPool() : impl(std::make_unique<Impl>()) {}
ThreadPool::~ThreadPool()=default;
void ThreadPool::run(std::size_t count, std::size_t scale, const Impl::Task& task) {
    impl->run(count,scale,task);
}
}
