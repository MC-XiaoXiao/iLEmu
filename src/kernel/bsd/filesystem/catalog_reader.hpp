// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <string>
#include <vector>

namespace ilemu::bsd {

// The immutable HFSX catalog enumerates siblings by name. Its ordinal cookies
// must be shared by getdirentries64 and the directory attribute calls. Keep
// native cookies for mutable directories, where insertion can shift ordinals.
class CatalogReader {
public:
    CatalogReader(DIR* directory, long position, bool sorted)
        : directory_(directory), position_(position), sorted_(sorted)
    {
        if (!sorted) {
            ::seekdir(directory, position);
            return;
        }
        for (;;) {
            errno = 0;
            const auto* entry = ::readdir(directory);
            if (!entry) {
                error_ = errno;
                break;
            }
            entries_.push_back({entry->d_name, entry->d_type});
        }
        std::ranges::sort(entries_, {}, &Entry::name);
    }

    struct Entry {
        std::string name;
        unsigned char type;
    };

    const Entry* next()
    {
        errno = error_;
        if (sorted_)
            return !error_ && static_cast<std::size_t>(position_) < entries_.size()
                ? &entries_[static_cast<std::size_t>(position_++)] : nullptr;
        const auto* entry = ::readdir(directory_);
        if (!entry)
            return nullptr;
        current_ = {entry->d_name, entry->d_type};
        position_ = ::telldir(directory_);
        return position_ < 0 ? nullptr : &current_;
    }

    long position() const { return position_; }

private:
    DIR* directory_;
    long position_;
    bool sorted_;
    int error_ = 0;
    std::vector<Entry> entries_;
    Entry current_;
};

} // namespace ilemu::bsd
