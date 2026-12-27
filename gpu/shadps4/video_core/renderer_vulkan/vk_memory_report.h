// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: who holds the graphics memory. A run of 2026-12-24 took 2.1 MiB more per frame until
// the card was full; this names the owner. A line every 10 seconds, or when more than 256 MiB
// were added since the last one. UC_MEMORY_REPORT=1: also what the driver allocated, by object
// type and size (VK_EXT_device_memory_report): everything, the port's own memory or not.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <vk_mem_alloc.h>
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan::MemoryReport {

inline bool Detailed() {
    static const bool on = [] {
        const char* env = std::getenv("UC_MEMORY_REPORT");
        return env && env[0] == '1';
    }();
    return on;
}

struct Ledger {
    struct Sum {
        s64 bytes = 0, count = 0;
    };
    std::mutex mutex;
    std::map<std::pair<u32, u64>, Sum> held;              ///< by object type and size
    std::map<std::pair<u32, u64>, Sum> last;              ///< at the report before
    std::unordered_map<u64, std::pair<u32, u64>> objects; ///< memory object -> its key
};
inline Ledger ledger;

/// Any thread, inside driver calls: no Vulkan calls here.
inline VKAPI_ATTR void VKAPI_CALL OnMemory(const VkDeviceMemoryReportCallbackDataEXT* data, void*) {
    std::scoped_lock lock{ledger.mutex};
    if (data->type == VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_ALLOCATE_EXT) {
        const std::pair key{u32(data->objectType), u64(data->size)};
        ledger.objects[data->memoryObjectId] = key;
        auto& sum = ledger.held[key];
        sum.bytes += s64(data->size);
        ++sum.count;
    } else if (data->type == VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_FREE_EXT) {
        if (const auto it = ledger.objects.find(data->memoryObjectId); it != ledger.objects.end()) {
            auto& sum = ledger.held[it->second];
            sum.bytes -= s64(it->second.second);
            --sum.count;
            ledger.objects.erase(it);
        }
    }
}

/// Once per frame (GPU command thread).
inline void Tick(const Instance& instance, size_t waiting_frees) {
    static auto last_time = std::chrono::steady_clock::time_point{};
    static u64 last_used = 0, first_used = 0;
    const auto now = std::chrono::steady_clock::now();
    const auto since = now - last_time;
    if (since < std::chrono::seconds(1)) {
        return;
    }
    const u64 used = instance.GetDeviceMemoryUsage() >> 20;
    if (since < std::chrono::seconds(10) && used < last_used + 256) {
        return;
    }
    first_used = first_used ? first_used : used;
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(instance.GetAllocator(), budgets);
    u64 port = 0, blocks = 0, count = 0;
    for (const auto& b : budgets) {
        port += b.statistics.allocationBytes;
        blocks += b.statistics.blockBytes;
        count += b.statistics.allocationCount;
    }
    std::printf("Graphics memory: %llu MiB used (%+lld), port %llu MiB in %llu pieces (%llu MiB "
                "reserved, with its share of main memory), %zu frees waiting\n",
                (unsigned long long)used, (long long)(used - last_used),
                (unsigned long long)(port >> 20), (unsigned long long)count,
                (unsigned long long)(blocks >> 20), waiting_frees);
    last_used = used;
    last_time = now;
    if (!Detailed()) {
        return;
    }
    // The object types and sizes that grew most since the last report.
    std::vector<std::pair<s64, std::pair<u32, u64>>> grown;
    std::string line;
    {
        std::scoped_lock lock{ledger.mutex};
        for (const auto& [key, sum] : ledger.held) {
            const auto before = ledger.last.find(key);
            const s64 more = sum.bytes - (before == ledger.last.end() ? 0 : before->second.bytes);
            if (more > (1 << 20)) {
                grown.emplace_back(more, key);
            }
        }
        std::ranges::sort(grown, std::greater{});
        for (size_t i = 0; i < std::min<size_t>(grown.size(), 6); ++i) {
            const auto& [more, key] = grown[i];
            char text[160];
            std::snprintf(text, sizeof(text), "%s%s %llu KiB: +%.1f MiB (%lld held)", i ? "; " : "",
                          vk::to_string(vk::ObjectType(key.first)).c_str(),
                          (unsigned long long)(key.second >> 10), double(more) / 1048576.0,
                          (long long)ledger.held[key].count);
            line += text;
        }
        ledger.last = ledger.held;
    }
    if (!line.empty()) {
        std::printf("  grew most: %s\n", line.c_str());
    }
}

} // namespace Vulkan::MemoryReport
