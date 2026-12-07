#pragma once

#include <functional>
#include <thread>
#include <utility>

namespace thread_util {

// On PS4 (FreeBSD 64-bit libthr in libkernel.sprx), pthread_create with nullptr attr
// (used by std::thread and cy33hc/ps4-ezremote-client) allocates FreeBSD's 2 MB default
// 64-bit thread stack AND properly initializes libc/libc++ TLS without any musl pthread_attr_t ABI issues.
inline bool spawn_detached(std::function<void()> fn, const char* name = nullptr) {
    (void)name;
    try {
        std::thread([f = std::move(fn)]() {
            try {
                if (f) f();
            } catch (...) {}
        }).detach();
        return true;
    } catch (...) {
        return false;
    }
}

class JoinableThread {
public:
    JoinableThread() = default;
    ~JoinableThread() { join(); }

    JoinableThread(const JoinableThread&) = delete;
    JoinableThread& operator=(const JoinableThread&) = delete;

    bool start(std::function<void()> fn, const char* name = nullptr) {
        (void)name;
        join();
        try {
            th_ = std::thread([f = std::move(fn)]() {
                try {
                    if (f) f();
                } catch (...) {}
            });
            return true;
        } catch (...) {
            return false;
        }
    }

    bool joinable() const {
        return th_.joinable();
    }

    void join() {
        if (th_.joinable()) {
            th_.join();
        }
    }

private:
    std::thread th_;
};

} // namespace thread_util
