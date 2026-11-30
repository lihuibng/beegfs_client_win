#pragma once

#include <cstddef>
#include <string_view>

namespace beegfs::winfsp {

// Position just after `marker` in a cached directory snapshot, in the snapshot's order.
// 0 means the marker is absent, so the caller restarts from the first entry. WinFsp's
// marker contract asks for names greater than the marker; restarting may repeat entries
// but never skips them, which is the safe direction.
template <typename Container, typename NameOf>
std::size_t resume_index_after(std::string_view marker, const Container& entries,
                               NameOf name_of) {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (name_of(entries[i]) == marker) return i + 1;
    }
    return 0;
}

}  // namespace beegfs::winfsp
