#include "quicksilver/commands/info.h"

#include <unistd.h>

#include <cstdio>

#include "quicksilver/ascii.h"

namespace quicksilver {

namespace {

// Physical memory of the whole process, or 0 if unavailable.
std::size_t resident_bytes() {
    std::size_t resident_pages = 0;
    if (std::FILE* statm = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(statm, "%*s %zu", &resident_pages) != 1) {
            resident_pages = 0;
        }
        std::fclose(statm);
    }
    return resident_pages * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
}

}  // namespace

std::string format_info(const StoreStats& stats, std::string_view section) {
    std::string text;
    const auto begin_section = [&](std::string_view title, std::string_view name) {
        if (!section.empty() && !equals_ignoring_case(section, name) &&
            !equals_ignoring_case(section, "all") && !equals_ignoring_case(section, "default") &&
            !equals_ignoring_case(section, "everything")) {
            return false;
        }
        text.append(text.empty() ? "# " : "\r\n# ").append(title).append("\r\n");
        return true;
    };
    const auto field = [&](std::string_view name, std::uint64_t value) {
        text.append(name).append(":").append(std::to_string(value)).append("\r\n");
    };

    if (begin_section("Memory", "memory")) {
        field("used_memory_dataset", stats.dataset_bytes);
        field("used_memory_index", stats.index_bytes);
        field("used_memory_rss", resident_bytes());
        field("maxmemory", stats.max_memory);
        text.append("maxmemory_policy:allkeys-lru\r\n");
    }
    if (begin_section("Stats", "stats")) {
        field("expired_keys", stats.expired);
        field("evicted_keys", stats.evicted);
        field("rejected_writes", stats.rejected_writes);
    }
    if (begin_section("Keyspace", "keyspace") && stats.keys > 0) {
        text.append("db0:keys=").append(std::to_string(stats.keys));
        text.append(",expires=").append(std::to_string(stats.expiring_keys)).append("\r\n");
    }
    return text;
}

}  // namespace quicksilver
