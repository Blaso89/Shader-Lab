#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

namespace d3d12on11 {

struct ShaderUseKey {
    bool compute = false;
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    uint64_t gsHash = 0;
    uint64_t hsHash = 0;
    uint64_t dsHash = 0;
    uint64_t csHash = 0;
    uint32_t missingStageMask = 0;
    bool hasGraphicsPipeline = false;
    bool skipped = false;
    bool backbuffer = false;

    bool operator<(const ShaderUseKey& other) const {
        return std::tie(compute, vsHash, psHash, gsHash, hsHash, dsHash, csHash,
                   missingStageMask, hasGraphicsPipeline, skipped, backbuffer) <
            std::tie(other.compute, other.vsHash, other.psHash, other.gsHash,
                other.hsHash, other.dsHash, other.csHash, other.missingStageMask,
                other.hasGraphicsPipeline, other.skipped, other.backbuffer);
    }
};

struct ShaderUseEvent {
    uint64_t ordinal = 0;
    uint64_t presentCall = 0;
    uint64_t executionCount = 0;
    ShaderUseKey key;
};

class ShaderUseEventRing {
public:
    static constexpr size_t Capacity = 64;

    void Record(const ShaderUseKey& key, uint64_t presentCall,
        uint64_t executionCount) {
        std::lock_guard<std::mutex> lock(mutex_);
        ShaderUseEvent event{};
        event.ordinal = ++ordinal_;
        event.presentCall = presentCall;
        event.executionCount = executionCount;
        event.key = key;
        buffer_[head_] = event;
        head_ = (head_ + 1) % Capacity;
        if (count_ < Capacity) ++count_;
    }

    std::vector<ShaderUseEvent> Tail(size_t maxEntries) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t count = std::min(count_, maxEntries);
        std::vector<ShaderUseEvent> events;
        events.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const size_t index = (head_ + Capacity - count + i) % Capacity;
            events.push_back(buffer_[index]);
        }
        return events;
    }

private:
    mutable std::mutex mutex_;
    std::array<ShaderUseEvent, Capacity> buffer_{};
    size_t head_ = 0;
    size_t count_ = 0;
    uint64_t ordinal_ = 0;
};

struct ShaderUseCount {
    uint64_t executions = 0;
    uint64_t firstPresentCall = 0;
    uint64_t lastPresentCall = 0;
};

struct ShaderUseSnapshot {
    struct Entry {
        ShaderUseKey key;
        ShaderUseCount count;
    };

    std::vector<Entry> entries;
    uint64_t totalDraws = 0;
    uint64_t totalDispatches = 0;
    uint64_t overflowDraws = 0;
    uint64_t overflowDispatches = 0;
    uint64_t omittedGroups = 0;
    uint64_t omittedDraws = 0;
    uint64_t omittedDispatches = 0;
};

class ShaderUseLedger {
public:
    static constexpr size_t MaxTrackedGroups = 512;

    void Record(const ShaderUseKey& key, uint64_t presentCall,
        uint64_t executionCount = 1) {
        events_.Record(key, presentCall, executionCount);
        std::lock_guard<std::mutex> lock(mutex_);
        if (key.compute)
            totalDispatches_ += executionCount;
        else
            totalDraws_ += executionCount;

        auto found = groups_.find(key);
        if (found == groups_.end()) {
            if (groups_.size() >= MaxTrackedGroups) {
                if (key.compute)
                    overflowDispatches_ += executionCount;
                else
                    overflowDraws_ += executionCount;
                return;
            }
            found = groups_.emplace(key, ShaderUseCount{}).first;
            found->second.firstPresentCall = presentCall;
        }
        found->second.executions += executionCount;
        found->second.lastPresentCall = presentCall;
    }

    std::vector<ShaderUseEvent> RecentEvents(size_t maxEntries) const {
        return events_.Tail(maxEntries);
    }

    ShaderUseSnapshot TakeSnapshot(size_t maxEntries) {
        std::lock_guard<std::mutex> lock(mutex_);
        ShaderUseSnapshot snapshot;
        snapshot.totalDraws = totalDraws_;
        snapshot.totalDispatches = totalDispatches_;
        snapshot.overflowDraws = overflowDraws_;
        snapshot.overflowDispatches = overflowDispatches_;
        snapshot.entries.reserve(groups_.size());
        for (const auto& group : groups_)
            snapshot.entries.push_back({group.first, group.second});

        auto anomalyPriority = [](const ShaderUseSnapshot::Entry& e) {
            if (e.key.skipped || e.key.missingStageMask != 0)
                return 2;
            if (!e.key.compute && !e.key.hasGraphicsPipeline)
                return 1;
            return 0;
        };

        if (snapshot.entries.size() > maxEntries) {
            // Skip/stadi mancanti precedono i draw senza PSO graphics.
            std::sort(snapshot.entries.begin(), snapshot.entries.end(),
                [&](const auto& left, const auto& right) {
                    const int leftPriority = anomalyPriority(left);
                    const int rightPriority = anomalyPriority(right);
                    if (leftPriority != rightPriority)
                        return leftPriority > rightPriority;
                    if (left.count.executions != right.count.executions)
                        return left.count.executions > right.count.executions;
                    return left.key < right.key;
                });

            snapshot.omittedGroups = snapshot.entries.size() - maxEntries;
            for (size_t i = maxEntries; i < snapshot.entries.size(); ++i) {
                const auto& entry = snapshot.entries[i];
                if (entry.key.compute)
                    snapshot.omittedDispatches += entry.count.executions;
                else
                    snapshot.omittedDraws += entry.count.executions;
            }
            snapshot.entries.resize(maxEntries);
        }

        // Ordine finale di visualizzazione: per conteggio di esecuzioni
        // decrescente, indipendentemente dal flag di anomalia.
        std::sort(snapshot.entries.begin(), snapshot.entries.end(),
            [](const auto& left, const auto& right) {
                if (left.count.executions != right.count.executions)
                    return left.count.executions > right.count.executions;
                return left.key < right.key;
            });

        groups_.clear();
        totalDraws_ = 0;
        totalDispatches_ = 0;
        overflowDraws_ = 0;
        overflowDispatches_ = 0;
        return snapshot;
    }

private:
    std::mutex mutex_;
    std::map<ShaderUseKey, ShaderUseCount> groups_;
    ShaderUseEventRing events_;
    uint64_t totalDraws_ = 0;
    uint64_t totalDispatches_ = 0;
    uint64_t overflowDraws_ = 0;
    uint64_t overflowDispatches_ = 0;
};

} // namespace d3d12on11
