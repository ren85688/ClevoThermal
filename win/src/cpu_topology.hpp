// Processor-group topology cache helper for the MSR core temperature scan.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <vector>

namespace cfc {

// Queries each active processor group once and records how many logical CPUs
// it contains, capped at 64 (the width of a GROUP_AFFINITY mask). Group queries
// are injected so the helper can be tested without the host's real topology.
template <class GroupCountFn, class GroupSizeFn>
std::vector<DWORD> query_cpu_group_counts(GroupCountFn group_count, GroupSizeFn group_size) {
    std::vector<DWORD> counts;
    const auto groups = static_cast<unsigned>(group_count());
    counts.reserve(groups);
    for (unsigned g = 0; g < groups; ++g) {
        counts.push_back(std::min<DWORD>(group_size(static_cast<WORD>(g)), 64));
    }
    return counts;
}

} // namespace cfc