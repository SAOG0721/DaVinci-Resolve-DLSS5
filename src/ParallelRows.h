// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace resolve_dlss5 {
namespace row_detail {
// A bounded private pool is shared by all effect instances. The caller also
// works; small images and nested work stay serial. Never allocate a host-sized
// set of threads for every frame or block the default Windows thread pool.
// Destructor intentionally skips CloseThreadpool so DLL_PROCESS_DETACH never
// deadlocks under the Windows loader lock; call shutdownParallelRowsPool() from
// OfxActionUnload instead.
class Pool {
   public:
    SRWLOCK lock = SRWLOCK_INIT;
    PTP_POOL handle = nullptr;
    TP_CALLBACK_ENVIRON environment{};
    unsigned workers = 0;
    bool initAttempted = false;

    Pool() noexcept = default;
    ~Pool() = default;
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void initLocked() noexcept {
        if (initAttempted) return;
        initAttempted = true;
        const auto processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        workers = processors > 1 ? std::min(processors - 1, 7UL) : 0;
        if (!workers) return;
        handle = CreateThreadpool(nullptr);
        if (!handle) {
            workers = 0;
            return;
        }
        SetThreadpoolThreadMaximum(handle, workers);
        InitializeThreadpoolEnvironment(&environment);
        SetThreadpoolCallbackPool(&environment, handle);
    }

    void shutdown() noexcept {
        AcquireSRWLockExclusive(&lock);
        if (handle) {
            DestroyThreadpoolEnvironment(&environment);
            CloseThreadpool(handle);
            handle = nullptr;
            workers = 0;
        }
        initAttempted = false;
        ReleaseSRWLockExclusive(&lock);
    }
};
inline thread_local bool active = false;
inline Pool& sharedPool() noexcept {
    static Pool pool;
    return pool;
}
}  // namespace row_detail

inline void shutdownParallelRowsPool() noexcept { row_detail::sharedPool().shutdown(); }

template <class F>
void parallelRows(int height, std::size_t pixels, F&& operation) {
    static_assert(noexcept(operation(0)), "Row callbacks must not throw");
    if (pixels < 65536 || height < 2 || row_detail::active) {
        for (int y = 0; y < height; ++y) operation(y);
        return;
    }
    auto& pool = row_detail::sharedPool();
    AcquireSRWLockShared(&pool.lock);
    if (!pool.initAttempted) {
        ReleaseSRWLockShared(&pool.lock);
        AcquireSRWLockExclusive(&pool.lock);
        pool.initLocked();
        ReleaseSRWLockExclusive(&pool.lock);
        AcquireSRWLockShared(&pool.lock);
    }
    if (!pool.handle || !pool.workers) {
        ReleaseSRWLockShared(&pool.lock);
        for (int y = 0; y < height; ++y) operation(y);
        return;
    }
    struct Context {
        int height;
        std::atomic<int> next{0};
        std::remove_reference_t<F>& operation;
        void run() noexcept {
            const bool previous = row_detail::active;
            row_detail::active = true;
            for (;;) {
                const int begin = next.fetch_add(8, std::memory_order_relaxed);
                if (begin >= height) break;
                for (int y = begin; y < std::min(begin + 8, height); ++y) operation(y);
            }
            row_detail::active = previous;
        }
    } context{height, {}, operation};
    auto callback = [](PTP_CALLBACK_INSTANCE, void* argument, PTP_WORK) noexcept {
        static_cast<Context*>(argument)->run();
    };
    PTP_WORK work = CreateThreadpoolWork(callback, &context, &pool.environment);
    if (!work) {
        ReleaseSRWLockShared(&pool.lock);
        context.run();
        return;
    }
    for (unsigned i = 0; i < pool.workers; ++i) SubmitThreadpoolWork(work);
    context.run();
    WaitForThreadpoolWorkCallbacks(work, FALSE);
    CloseThreadpoolWork(work);
    ReleaseSRWLockShared(&pool.lock);
}
}  // namespace resolve_dlss5
