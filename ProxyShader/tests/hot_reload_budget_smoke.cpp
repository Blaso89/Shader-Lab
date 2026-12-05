#include "hot_reload_budget.h"

#include <atomic>
#include <thread>
#include <vector>

int main() {
    HotReloadFrameBudget budget(4);
    std::atomic<bool> start{false};
    std::atomic<uint32_t> reserved{0};
    std::vector<std::thread> contenders;

    for (uint32_t i = 0; i < 16; ++i) {
        contenders.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            if (budget.TryReserve()) reserved.fetch_add(1, std::memory_order_relaxed);
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& contender : contenders) contender.join();

    if (reserved.load(std::memory_order_relaxed) != 4) return 1;
    if (budget.TryReserve()) return 2;

    budget.Reset();
    for (uint32_t i = 0; i < 4; ++i) {
        if (!budget.TryReserve()) return 3;
    }
    if (budget.TryReserve()) return 4;
    return 0;
}
