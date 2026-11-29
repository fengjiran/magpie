#include "worker_budget.hpp"

#include <algorithm>
#include <thread>

#if defined(__linux__)
#include <sched.h>

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#endif

namespace magpie::detail {

#if defined(__linux__)
namespace {

std::size_t affinity_count() noexcept {
    cpu_set_t fixed;
    if (sched_getaffinity(0, sizeof(fixed), &fixed) == 0) {
        return static_cast<std::size_t>(CPU_COUNT(&fixed));
    }
    if (errno != EINVAL) {
        return 0;
    }
    for (int count = CPU_SETSIZE; count <= std::numeric_limits<int>::max() / 2;) {
        count *= 2;
        const auto release = [](cpu_set_t* mask) noexcept { CPU_FREE(mask); };
        const std::unique_ptr<cpu_set_t, decltype(release)> mask(CPU_ALLOC(count), release);
        if (!mask) {
            break;
        }
        const auto bytes = CPU_ALLOC_SIZE(count);
        if (sched_getaffinity(0, bytes, mask.get()) == 0) {
            return static_cast<std::size_t>(CPU_COUNT_S(bytes, mask.get()));
        }
        if (errno != EINVAL) {
            break;
        }
    }
    return 0;
}

std::string mount_path(std::string_view encoded) {
    std::string path;
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '\\' && i + 3 < encoded.size() &&
            encoded[i + 1] >= '0' && encoded[i + 1] <= '3' &&
            encoded[i + 2] >= '0' && encoded[i + 2] <= '7' &&
            encoded[i + 3] >= '0' && encoded[i + 3] <= '7') {
            path += static_cast<char>((encoded[i + 1] - '0') * 64 +
                                      (encoded[i + 2] - '0') * 8 + encoded[i + 3] - '0');
            i += 3;
        } else {
            path += encoded[i];
        }
    }
    return path;
}

bool read_positive(std::string_view text, std::uint64_t& value) noexcept {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value != 0;
}

std::size_t bound_by_cpu_max(std::size_t limit, const std::filesystem::path& group) {
    std::ifstream input(group / "cpu.max");
    std::string quota_field, period_field;
    std::uint64_t quota = 0, period = 0;
    if (!(input >> quota_field >> period_field) || !read_positive(quota_field, quota) ||
        !read_positive(period_field, period)) {
        return limit;
    }
    const auto rounded = quota / period + (quota % period != 0);
    return rounded < limit ? static_cast<std::size_t>(rounded) : limit;
}

}  // namespace

std::size_t apply_cpu_quota(std::size_t limit, std::istream& membership, std::istream& mounts) {
    namespace fs = std::filesystem;
    fs::path group;
    for (std::string line; std::getline(membership, line);) {
        if (line.starts_with("0::")) {
            group = line.substr(3);
            break;
        }
    }
    if (!group.is_absolute() || std::find(group.begin(), group.end(), "..") != group.end()) {
        return limit;
    }
    for (std::string line; std::getline(mounts, line);) {
        const auto separator = line.find(" - cgroup2 ");
        if (separator == std::string::npos) {
            continue;
        }
        std::istringstream fields(line.substr(0, separator));
        std::string ignored, root, mount;
        if (!(fields >> ignored >> ignored >> ignored >> root >> mount)) {
            continue;
        }
        const auto relative = group.lexically_relative(fs::path(mount_path(root)));
        if (relative.empty() || *relative.begin() == "..") {
            continue;
        }
        const fs::path mount_point(mount_path(mount));
        if (!mount_point.is_absolute()) {
            continue;
        }
        // A visible ancestor can impose a tighter bandwidth limit than the leaf.
        for (auto subpath = relative;; subpath = subpath.parent_path()) {
            limit = bound_by_cpu_max(limit, mount_point / subpath);
            if (subpath.empty() || subpath == "." || limit == 1) {
                break;
            }
        }
    }
    return limit;
}
#endif

std::size_t automatic_worker_count() {
    const std::size_t hardware = std::thread::hardware_concurrency();
#if defined(__linux__)
    const auto affinity = affinity_count();
    auto limit = affinity != 0 ? affinity : std::max<std::size_t>(1, hardware);
    std::ifstream membership("/proc/thread-self/cgroup");
    std::ifstream mounts("/proc/thread-self/mountinfo");
    return apply_cpu_quota(limit, membership, mounts);
#else
    return std::max<std::size_t>(1, hardware);
#endif
}

}  // namespace magpie::detail
