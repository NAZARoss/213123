#pragma once
#include <atomic>
#include <vector>
#include <cstring>
#include <algorithm>

// Lock-free Single-Producer Single-Consumer ring buffer
// Used to bridge USB isochronous transfers and WASAPI audio streams
template<size_t CAPACITY>
class RingBuffer {
public:
    RingBuffer() : read_pos_(0), write_pos_(0), data_(CAPACITY) {}

    // Write up to `len` bytes. Returns bytes actually written.
    size_t write(const uint8_t* src, size_t len) {
        const size_t wp = write_pos_.load(std::memory_order_relaxed);
        const size_t rp = read_pos_.load(std::memory_order_acquire);
        const size_t free_space = CAPACITY - (wp - rp);
        len = std::min(len, free_space);
        if (len == 0) return 0;

        const size_t first_pos = wp % CAPACITY;
        const size_t first_len = std::min(len, CAPACITY - first_pos);
        std::memcpy(data_.data() + first_pos, src, first_len);
        if (first_len < len)
            std::memcpy(data_.data(), src + first_len, len - first_len);

        write_pos_.store(wp + len, std::memory_order_release);
        return len;
    }

    // Read up to `len` bytes. Returns bytes actually read.
    size_t read(uint8_t* dst, size_t len) {
        const size_t rp = read_pos_.load(std::memory_order_relaxed);
        const size_t wp = write_pos_.load(std::memory_order_acquire);
        const size_t avail = wp - rp;
        len = std::min(len, avail);
        if (len == 0) return 0;

        const size_t first_pos = rp % CAPACITY;
        const size_t first_len = std::min(len, CAPACITY - first_pos);
        std::memcpy(dst, data_.data() + first_pos, first_len);
        if (first_len < len)
            std::memcpy(dst + first_len, data_.data(), len - first_len);

        read_pos_.store(rp + len, std::memory_order_release);
        return len;
    }

    size_t available() const {
        return write_pos_.load(std::memory_order_acquire)
             - read_pos_.load(std::memory_order_relaxed);
    }

    void clear() {
        read_pos_.store(write_pos_.load(std::memory_order_acquire),
                        std::memory_order_release);
    }

private:
    std::atomic<size_t> read_pos_;
    std::atomic<size_t> write_pos_;
    std::vector<uint8_t> data_;
};
