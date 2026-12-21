#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace cloudnav {

// Each candidate may need multiple lookups or finish at the first match.
// Measure completed candidates, never the number of remote requests.
struct ArchiveProgress {
    std::uint64_t done = 0, total = 0;
    std::array<double, 32> times{};
    std::size_t count = 0;
    double last = 0;

    void Complete(double now) {
        ++done;
        if (now - last >= 30) count = 0;
        times[count++ % times.size()] = last = now;
    }

    double Eta(double now) const {
        if (done >= total || count < 5 || now - last >= 30) return -1;
        const auto samples = (std::min)(count, times.size());
        const auto span = last - times[(count - samples) % times.size()];
        return span >= 10 ? span * static_cast<double>(total - done) / static_cast<double>(samples - 1) : -1;
    }
};

} // namespace cloudnav
