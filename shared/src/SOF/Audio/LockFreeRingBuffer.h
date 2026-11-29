// Audio routines contributed from Stellaria-Auralis acff15d. See SOF Audio provenance.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>

namespace Stellaria::SOF::Audio {

template <typename T>
class LockFreeRingBuffer {
public:
    explicit LockFreeRingBuffer(size_t capacity)
        : m_capacity(capacity + 1), m_storage(std::make_unique<T[]>(m_capacity)) {}

    size_t Push(const T* source, size_t count) noexcept {
        return PushImpl(source, count, false);
    }

    size_t Pop(T* destination, size_t count) noexcept {
        return PopImpl(destination, count, false);
    }

    bool PushExact(const T* source, size_t count) noexcept {
        return PushImpl(source, count, true) == count;
    }

    bool PopExact(T* destination, size_t count) noexcept {
        return PopImpl(destination, count, true) == count;
    }

    size_t Peek(T* destination,
                size_t count,
                size_t offset = 0u) const noexcept {
        if (!destination || count == 0u) return 0u;
        const size_t read = m_read.load(std::memory_order_relaxed);
        const size_t write = m_write.load(std::memory_order_acquire);
        const size_t available = (write + m_capacity - read) % m_capacity;
        if (offset >= available) return 0u;
        count = std::min(count, available - offset);
        for (size_t i = 0; i < count; ++i) {
            destination[i] =
                m_storage[(read + offset + i) % m_capacity];
        }
        return count;
    }

    size_t Discard(size_t count) noexcept {
        const size_t read = m_read.load(std::memory_order_relaxed);
        const size_t write = m_write.load(std::memory_order_acquire);
        const size_t available = (write + m_capacity - read) % m_capacity;
        count = std::min(count, available);
        m_read.store((read + count) % m_capacity, std::memory_order_release);
        return count;
    }

    size_t Available() const noexcept {
        const size_t read = m_read.load(std::memory_order_acquire);
        const size_t write = m_write.load(std::memory_order_acquire);
        return (write + m_capacity - read) % m_capacity;
    }

    size_t Capacity() const noexcept { return m_capacity - 1u; }

    void Clear() noexcept {
        const size_t write = m_write.load(std::memory_order_acquire);
        m_read.store(write, std::memory_order_release);
    }

private:
    size_t PushImpl(const T* source, size_t count, bool wholeBlock) noexcept {
        const size_t write = m_write.load(std::memory_order_relaxed);
        const size_t read = m_read.load(std::memory_order_acquire);
        const size_t free = (read + m_capacity - write - 1) % m_capacity;
        if (!source || (wholeBlock && count > free)) return 0;
        count = std::min(count, free);
        const size_t first = std::min(count, m_capacity - write);
        std::copy_n(source, first, m_storage.get() + write);
        std::copy_n(source + first, count - first, m_storage.get());
        m_write.store((write + count) % m_capacity, std::memory_order_release);
        return count;
    }

    size_t PopImpl(T* destination, size_t count, bool wholeBlock) noexcept {
        const size_t read = m_read.load(std::memory_order_relaxed);
        const size_t write = m_write.load(std::memory_order_acquire);
        const size_t available = (write + m_capacity - read) % m_capacity;
        if (!destination || (wholeBlock && count > available)) return 0;
        count = std::min(count, available);
        const size_t first = std::min(count, m_capacity - read);
        std::copy_n(m_storage.get() + read, first, destination);
        std::copy_n(m_storage.get(), count - first, destination + first);
        m_read.store((read + count) % m_capacity, std::memory_order_release);
        return count;
    }

    size_t m_capacity;
    std::unique_ptr<T[]> m_storage;
    alignas(64) std::atomic<size_t> m_read{0};
    alignas(64) std::atomic<size_t> m_write{0};
};

} // namespace Stellaria::SOF::Audio
