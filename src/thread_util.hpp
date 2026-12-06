#pragma once

#include <functional>
#include <thread>
#include <utility>

namespace thread_util {

// NOTE: On PS4 OpenOrbis, musl's pthread_attr_t (56-byte struct) does NOT match
// PS4 libkernel's FreeBSD pthread_attr_t (pointer), so calling pthread_attr_init /
// pthread_attr_setstacksize / pthread_create(&tid, &attr, ...) crashes immediately.
// Using std::thread calls pthread_create(&tid, nullptr, ...), which safely uses
// PS4's native default stack and never triggers the pthread_attr_t ABI mismatch.
inline bool spawn_detached(std::function<void()> fn) {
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

    bool start(std::function<void()> fn) {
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

    bool joinable() const { return th_.joinable(); }

    void join() {
        if (th_.joinable()) {
            th_.join();
        }
    }

private:
    std::thread th_;
};

} // namespace thread_util
