// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "gfx/async_upload_queue.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Upload payloads own heap storage (AsyncUploadOp::data / texData), so moving one into the
// pending vector can fail. Push must report that as an ordinary "not queued" result: every
// caller owns a private reference to the payload's owner and balances it only when Push
// says the operation was rejected.
struct ThrowingOp {
    static std::atomic<bool> armThrow;

    int value = 0;

    ThrowingOp() = default;
    explicit ThrowingOp(int v) : value(v) {}
    ThrowingOp(ThrowingOp &&other) : value(other.value)
    {
        if (armThrow.load(std::memory_order_relaxed))
            throw std::runtime_error("upload payload move failed");
    }
    ThrowingOp &operator=(ThrowingOp &&other)
    {
        value = other.value;
        return *this;
    }
    ThrowingOp(const ThrowingOp &) = delete;
    ThrowingOp &operator=(const ThrowingOp &) = delete;
};

std::atomic<bool> ThrowingOp::armThrow{ false };

struct PushAttempt {
    bool queued = false;
    bool threw  = false;
};

// Arms the throw, pushes once, and reports whether the failure propagated as an exception.
PushAttempt PushWithFailingPayload(mc::gfx::AsyncUploadQueue<ThrowingOp> &queue, int value, size_t textureBytes)
{
    PushAttempt result;
    ThrowingOp::armThrow.store(true, std::memory_order_relaxed);
    try {
        result.queued = queue.Push(ThrowingOp{ value }, textureBytes);
    } catch (...) {
        result.threw = true;
    }
    ThrowingOp::armThrow.store(false, std::memory_order_relaxed);
    return result;
}

// Drains from a worker thread so a leaked producer lock shows up as a timeout instead of
// hanging the test binary. Returns false when the queue never answers.
bool DrainFromWorker(mc::gfx::AsyncUploadQueue<ThrowingOp> &queue, int value, std::vector<int> &observed)
{
    std::atomic<bool> finished{ false };
    std::thread worker([&] {
        queue.Push(ThrowingOp{ value });
        // A pinned retry batch drains first, then the arrivals behind it.
        auto pinnedBatch = queue.Take();
        for (auto &op : pinnedBatch) observed.push_back(op.value);
        auto freshBatch = queue.Take();
        for (auto &op : freshBatch) observed.push_back(op.value);
        finished.store(true, std::memory_order_release);
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline && !finished.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

    if (!finished.load(std::memory_order_acquire)) {
        worker.detach(); // still blocked on an unreleased lock; never join it
        return false;
    }
    worker.join();
    return true;
}

} // namespace

int main()
{
    int failures = 0;
    const auto check = [&](bool ok, const char *label) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", label); }
    };

    // A failing payload move on an idle queue.
    {
        mc::gfx::AsyncUploadQueue<ThrowingOp> queue;
        const PushAttempt attempt = PushWithFailingPayload(queue, 1, 4096u);
        check(!attempt.threw, "push reports a failing payload move instead of throwing");
        check(!attempt.queued, "push rejects the operation it could not buffer");
        check(!queue.HasPending(), "rejected push enqueues nothing");
        std::vector<int> observed;
        const bool answered = DrainFromWorker(queue, 7, observed);
        check(answered, "queue stays usable after a failing payload move");
        check(!answered || (observed.size() == 1u && observed[0] == 7),
              "post-failure push keeps the batch exact (no phantom operation)");
    }

    // A failing payload move while a batch is pinned for retry, i.e. with the mid-frame
    // upload budget active on the producer side.
    {
        mc::gfx::AsyncUploadQueue<ThrowingOp> queue;
        queue.Push(ThrowingOp{ 2 });
        auto pinned = queue.Take();
        const bool baseline = pinned.size() == 1u && pinned.front().value == 2;
        check(baseline, "baseline batch drains before the retry scenario");
        queue.Retry(pinned);
        const PushAttempt attempt = PushWithFailingPayload(queue, 3, 2048u);
        check(!attempt.threw, "push reports a failing payload move during retry");
        check(!attempt.queued, "push rejects the unbufferable operation during retry");
        std::vector<int> observed;
        const bool answered = DrainFromWorker(queue, 9, observed);
        check(answered, "queue stays usable after a failing payload move during retry");
        check(!answered || (observed.size() == 2u && observed[0] == 2 && observed[1] == 9),
              "pinned batch plus new arrival drain in FIFO order");
    }

    return failures != 0;
}
