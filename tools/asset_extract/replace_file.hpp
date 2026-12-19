#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace wowee {
namespace tools {

/// Has `write` fill "<target>.tmp", then puts that file in place of the target.
/// An extracted tree may share its files with another by hard links, and
/// opening such a file for writing would change it in both. Renaming over it
/// moves only this tree's name, and no reader ever sees half a file.
/// `write` takes the temporary path and returns false if it failed.
template <typename Write>
bool replaceFile(const std::filesystem::path& target, Write&& write) {
    std::filesystem::path tmp = target;
    tmp += ".tmp";
    std::error_code ec;
    // A leftover of an interrupted run is never written into either.
    std::filesystem::remove(tmp, ec);
    if (write(tmp)) {
        std::filesystem::rename(tmp, target, ec);
        if (!ec) return true;
    }
    std::filesystem::remove(tmp, ec);
    return false;
}

} // namespace tools
} // namespace wowee
