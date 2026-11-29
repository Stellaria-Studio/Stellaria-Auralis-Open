#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Stellaria::SOF::Audio {

// Mono PCM SPSC access over caller-owned storage and counters. An owning
// process maps and validates the storage before its audio callback can use it.
class SpscAudioRingView {
public:
    SpscAudioRingView(float* samples, uint32_t capacity,
                      std::atomic<uint64_t>& write,
                      std::atomic<uint64_t>& read,
                      std::atomic<uint64_t>& xruns) noexcept
        : m_samples(samples), m_capacity(capacity), m_write(write),
          m_read(read), m_xruns(xruns) {}

    size_t Push(const float* source, size_t frames) const noexcept {
        if (!m_samples || !m_capacity || !source) return 0;
        const uint64_t write = m_write.load(std::memory_order_relaxed);
        const uint64_t used = write - m_read.load(std::memory_order_acquire);
        const size_t count = std::min<uint64_t>(
            frames, used <= m_capacity ? m_capacity - used : 0);
        const size_t index = write % m_capacity;
        const size_t first = std::min(count, m_capacity - index);
        std::copy_n(source, first, m_samples + index);
        std::copy_n(source + first, count - first, m_samples);
        m_write.store(write + count, std::memory_order_release);
        if (count != frames) m_xruns.fetch_add(1, std::memory_order_relaxed);
        return count;
    }

    size_t Pop(float* destination, size_t frames) const noexcept {
        if (!m_samples || !m_capacity || !destination) return 0;
        const uint64_t read = m_read.load(std::memory_order_relaxed);
        const uint64_t available = m_write.load(std::memory_order_acquire) - read;
        const size_t count = std::min<uint64_t>(
            frames, available <= m_capacity ? available : 0);
        const size_t index = read % m_capacity;
        const size_t first = std::min(count, m_capacity - index);
        std::copy_n(m_samples + index, first, destination);
        std::copy_n(m_samples, count - first, destination + first);
        m_read.store(read + count, std::memory_order_release);
        if (count != frames) m_xruns.fetch_add(1, std::memory_order_relaxed);
        return count;
    }

private:
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    float* m_samples;
    uint32_t m_capacity;
    std::atomic<uint64_t>& m_write;
    std::atomic<uint64_t>& m_read;
    std::atomic<uint64_t>& m_xruns;
};

} // namespace Stellaria::SOF::Audio
