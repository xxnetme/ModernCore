// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <Windows.h>
#include <atomic>
#include <utility>
#include <vector>

namespace mc::gfx {

inline constexpr size_t kMidFrameUploadBytes = 32u * 1024u * 1024u;

// Upload payloads own heap storage, so buffering one can throw. Every lock in this queue is
// therefore held by a scope guard: an exception (or an early return) must never leave the
// producer lock behind, or the next Push/Take/Retry blocks forever.
class SrwExclusiveScope {
public:
	explicit SrwExclusiveScope(SRWLOCK &lock) : m_lock(&lock) { AcquireSRWLockExclusive(m_lock); }
	~SrwExclusiveScope() { ReleaseSRWLockExclusive(m_lock); }
	SrwExclusiveScope(const SrwExclusiveScope &) = delete;
	SrwExclusiveScope &operator=(const SrwExclusiveScope &) = delete;

private:
	SRWLOCK *m_lock;
};

template<class Op>
class AsyncUploadQueue {
public:
	bool HasPending() const { return m_hasPending.load(std::memory_order_relaxed); }

	// Returns false when the operation was not queued (mid-frame budget or allocation failure).
	// Never throws: every caller owns a private reference to the payload's owner and can only
	// balance it reliably if "not queued" is an ordinary return value.
	bool Push(Op &&op, size_t textureBytes = 0)
	{
		SrwExclusiveScope scope(m_lock);
		// When recording stalls, do not buffer more than one additional mid-frame flush.
		if (m_retryActive && textureBytes && (m_pendingBytes >= kMidFrameUploadBytes ||
		    textureBytes > kMidFrameUploadBytes - m_pendingBytes ||
		    sizeof(Op) > kMidFrameUploadBytes - m_pendingBytes - textureBytes)) {
			return false;
		}
		// Payloads own heap storage, so buffering one may throw std::bad_alloc (or anything the
		// payload's move constructor raises). The vector keeps its contents on failure, so the
		// queue stays consistent and the caller keeps the reference it took before calling.
		try {
			m_pending.push_back(std::move(op));
		} catch (...) {
			return false;
		}
		// Charge the budget only for an operation that actually landed in the queue.
		m_pendingBytes += sizeof(Op) + textureBytes;
		m_hasPending.store(true, std::memory_order_release);
		return true;
	}

	std::vector<Op> Take(bool *retried = nullptr, bool allowRetry = true)
	{
		std::vector<Op> batch;
		SrwExclusiveScope scope(m_lock);
		if (retried) *retried = !m_retry.empty();
		if (!m_retry.empty()) {
			if (allowRetry) {
				batch.swap(m_retry);
				m_hasPending.store(!m_pending.empty(), std::memory_order_release);
			}
		} else if (!m_pending.empty()) {
			batch.swap(m_pending);
			m_pending.swap(m_spare);
			m_pendingBytes = 0;
			m_hasPending.store(false, std::memory_order_release);
		}
		return batch;
	}

	// A failed consumer holds the entire suffix ahead of newer producer writes without allocating.
	void Retry(std::vector<Op> &batch)
	{
		SrwExclusiveScope scope(m_lock);
		batch.swap(m_retry);
		m_retryActive = true;
		m_hasPending.store(true, std::memory_order_release);
	}

	void Recycle(std::vector<Op> &batch, bool recovered = false)
	{
		// Destroy payloads outside the producer lock, and keep storage for the next handoff.
		batch.clear();
		SrwExclusiveScope scope(m_lock);
		if (recovered) m_retryActive = false;
		if (batch.capacity() > m_spare.capacity()) batch.swap(m_spare);
	}

private:
	SRWLOCK m_lock = SRWLOCK_INIT; // Leaf lock, shared by upload producers and batch consumers.
	std::atomic<bool> m_hasPending{false}; // [Atomic: Producer->Consumer]
	size_t m_pendingBytes = 0; // [Producer/Consumer: m_lock]
	bool m_retryActive = false; // [Producer/Consumer: m_lock] Includes a retry executing outside the lock.
	std::vector<Op> m_retry; // [Consumer: m_lock]
	std::vector<Op> m_pending; // [Producer/Consumer: m_lock]
	std::vector<Op> m_spare; // [Consumer: m_lock]
};

} // namespace mc::gfx
