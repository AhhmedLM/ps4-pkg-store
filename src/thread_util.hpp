#pragma once

#include <functional>
#include <pthread.h>

namespace thread_util {

constexpr size_t kLargeStackSize = 2 * 1024 * 1024; // 2 MB stack (safe for mbedTLS + libcurl + BGFT on PS4)

inline void* pthread_trampoline(void* arg) {
    auto* fn = static_cast<std::function<void()>*>(arg);
    if (fn) {
        (*fn)();
        delete fn;
    }
    return nullptr;
}

inline bool spawn_detached(std::function<void()> fn, size_t stack_size = kLargeStackSize) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, stack_size);

    auto* heap_fn = new std::function<void()>(std::move(fn));
    pthread_t tid{};
    int rc = pthread_create(&tid, &attr, pthread_trampoline, heap_fn);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete heap_fn;
        return false;
    }
    return true;
}

class JoinableThread {
public:
    JoinableThread() = default;
    ~JoinableThread() { join(); }

    JoinableThread(const JoinableThread&) = delete;
    JoinableThread& operator=(const JoinableThread&) = delete;

    bool start(std::function<void()> fn, size_t stack_size = kLargeStackSize) {
        join();
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, stack_size);

        auto* heap_fn = new std::function<void()>(std::move(fn));
        int rc = pthread_create(&tid_, &attr, pthread_trampoline, heap_fn);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            delete heap_fn;
            return false;
        }
        active_ = true;
        return true;
    }

    bool joinable() const { return active_; }

    void join() {
        if (active_) {
            pthread_join(tid_, nullptr);
            active_ = false;
        }
    }

private:
    pthread_t tid_{};
    bool active_ = false;
};

} // namespace thread_util
