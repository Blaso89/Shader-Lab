#pragma once

#include <cstdint>
#include <mutex>

class HotReloadFrameBudget {
public:
    explicit HotReloadFrameBudget(uint32_t limit) : limit_(limit) {}

    bool TryReserve() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (checks_ >= limit_) return false;
        ++checks_;
        return true;
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        checks_ = 0;
    }

private:
    const uint32_t limit_;
    std::mutex mutex_;
    uint32_t checks_ = 0;
};
