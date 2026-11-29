#pragma once

#include <cstddef>

#if defined(__linux__)
#include <iosfwd>
#endif

namespace magpie::detail {

[[nodiscard]] std::size_t automatic_worker_count();

#if defined(__linux__)
[[nodiscard]] std::size_t apply_cpu_quota(std::size_t limit, std::istream& membership,
                                         std::istream& mounts);
#endif

}  // namespace magpie::detail
