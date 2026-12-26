#ifndef HIRES_PLAYER_RING_BUFFER_H
#define HIRES_PLAYER_RING_BUFFER_H

#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace hires {

/// Single-producer / single-consumer lock-free ring buffer of floats.
/// `reset()` must only be called while neither producer nor consumer is running.
class FloatRingBuffer {
public:
    explicit FloatRingBuffer(size_t capacityPowerOfTwo)
        : data_(capacityPowerOfTwo, 0.0f), mask_(capacityPowerOfTwo - 1) {}

    void reset() {
        write_.store(0, std::memory_order_release);
        read_.store(0, std::memory_order_release);
    }

    size_t capacity() const { return data_.size(); }

    size_t available() const {
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire);
    }

    size_t freeSpace() const {
        return capacity() - available();
    }

    /// Producer only. Appends up to `count` floats, returns how many were written.
    size_t push(const float* src, size_t count) {
        const size_t write = write_.load(std::memory_order_relaxed);
        const size_t read = read_.load(std::memory_order_acquire);
        const size_t freeCount = capacity() - (write - read);
        const size_t n = count < freeCount ? count : freeCount;
        for (size_t i = 0; i < n; ++i) {
            data_[(write + i) & mask_] = src[i];
        }
        write_.store(write + n, std::memory_order_release);
        return n;
    }

    /// Consumer only. Copies up to `count` floats, returns how many were read.
    size_t pop(float* dst, size_t count) {
        const size_t read = read_.load(std::memory_order_relaxed);
        const size_t write = write_.load(std::memory_order_acquire);
        const size_t avail = write - read;
        const size_t n = count < avail ? count : avail;
        for (size_t i = 0; i < n; ++i) {
            dst[i] = data_[(read + i) & mask_];
        }
        read_.store(read + n, std::memory_order_release);
        return n;
    }

private:
    std::vector<float> data_;
    size_t mask_;
    std::atomic<size_t> write_{0};
    std::atomic<size_t> read_{0};
};

/// Single-producer / single-consumer lock-free ring buffer of int32 samples
/// (left-aligned PCM used for bit-exact 32-bit integer output).
class Int32RingBuffer {
public:
    explicit Int32RingBuffer(size_t capacityPowerOfTwo)
        : data_(capacityPowerOfTwo, 0), mask_(capacityPowerOfTwo - 1) {}

    void reset() {
        write_.store(0, std::memory_order_release);
        read_.store(0, std::memory_order_release);
    }

    size_t capacity() const { return data_.size(); }

    size_t available() const {
        return write_.load(std::memory_order_acquire) - read_.load(std::memory_order_acquire);
    }

    size_t freeSpace() const {
        return capacity() - available();
    }

    /// Producer only. Appends up to `count` int32 samples, returns how many were written.
    size_t push(const int32_t* src, size_t count) {
        const size_t write = write_.load(std::memory_order_relaxed);
        const size_t read = read_.load(std::memory_order_acquire);
        const size_t freeCount = capacity() - (write - read);
        const size_t n = count < freeCount ? count : freeCount;
        for (size_t i = 0; i < n; ++i) {
            data_[(write + i) & mask_] = src[i];
        }
        write_.store(write + n, std::memory_order_release);
        return n;
    }

    /// Consumer only. Copies up to `count` int32 samples, returns how many were read.
    size_t pop(int32_t* dst, size_t count) {
        const size_t read = read_.load(std::memory_order_relaxed);
        const size_t write = write_.load(std::memory_order_acquire);
        const size_t avail = write - read;
        const size_t n = count < avail ? count : avail;
        for (size_t i = 0; i < n; ++i) {
            dst[i] = data_[(read + i) & mask_];
        }
        read_.store(read + n, std::memory_order_release);
        return n;
    }

private:
    std::vector<int32_t> data_;
    size_t mask_;
    std::atomic<size_t> write_{0};
    std::atomic<size_t> read_{0};
};

} // namespace hires

#endif // HIRES_PLAYER_RING_BUFFER_H
