#pragma once

#include <functional>
#include <memory>
#include <utility>

#if defined(__PS4__) || defined(__ORBIS__)
#include <orbis/libkernel.h>
#else
#include <thread>
#endif

namespace thread_util {

// On PS4 OpenOrbis, default pthread stack size is tiny (64 KB), which causes instant
// stack-overflow crashes (CE-34878-0) inside libcurl/mbedTLS/libarchive/liblzma/BGFT.
// Using native Orbis scePthreadAttrInit + scePthreadAttrSetstacksize(1 MB) + scePthreadCreate
// (exact pattern proven in PS4-Games-Installer) avoids musl pthread_attr_t ABI issues AND
// gives every worker thread a safe 1 MB stack.
constexpr size_t kWorkerStackSize = 1024 * 1024; // 1 MB

#if defined(__PS4__) || defined(__ORBIS__)
inline void* orbis_thread_trampoline(void* arg) {
    std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(arg));
    try {
        if (fn && *fn) (*fn)();
    } catch (...) {}
    return nullptr;
}
#endif

inline bool spawn_detached(std::function<void()> fn, const char* name = "pkgstore-det") {
#if defined(__PS4__) || defined(__ORBIS__)
    auto owned = std::make_unique<std::function<void()>>(std::move(fn));
    OrbisPthreadAttr attr{};
    if (scePthreadAttrInit(&attr) != 0) return false;
    scePthreadAttrSetstacksize(&attr, kWorkerStackSize);
    OrbisPthread handle{};
    int rc = scePthreadCreate(&handle, &attr, orbis_thread_trampoline, owned.get(), name ? name : "pkgstore-det");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) return false;
    owned.release();
    scePthreadDetach(handle);
    return true;
#else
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
#endif
}

class JoinableThread {
public:
    JoinableThread() = default;
    ~JoinableThread() { join(); }

    JoinableThread(const JoinableThread&) = delete;
    JoinableThread& operator=(const JoinableThread&) = delete;

    bool start(std::function<void()> fn, const char* name = "pkgstore-wrk") {
        join();
#if defined(__PS4__) || defined(__ORBIS__)
        auto owned = std::make_unique<std::function<void()>>(std::move(fn));
        OrbisPthreadAttr attr{};
        if (scePthreadAttrInit(&attr) != 0) return false;
        scePthreadAttrSetstacksize(&attr, kWorkerStackSize);
        int rc = scePthreadCreate(&handle_, &attr, orbis_thread_trampoline, owned.get(), name ? name : "pkgstore-wrk");
        scePthreadAttrDestroy(&attr);
        if (rc != 0) return false;
        owned.release();
        active_ = true;
        return true;
#else
        (void)name;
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
#endif
    }

    bool joinable() const {
#if defined(__PS4__) || defined(__ORBIS__)
        return active_;
#else
        return th_.joinable();
#endif
    }

    void join() {
#if defined(__PS4__) || defined(__ORBIS__)
        if (active_) {
            scePthreadJoin(handle_, nullptr);
            active_ = false;
        }
#else
        if (th_.joinable()) {
            th_.join();
        }
#endif
    }

private:
#if defined(__PS4__) || defined(__ORBIS__)
    OrbisPthread handle_{};
    bool active_ = false;
#else
    std::thread th_;
#endif
};

} // namespace thread_util
