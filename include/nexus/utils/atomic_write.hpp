#pragma once

#include "nexus/utils/status.hpp"
#include <string>
#include <string_view>

namespace nexus::utils {

// Replaces the file at `path` with `contents` in one step: a write that fails (disk full) leaves the old file as it
// was. A symlink at `path` is followed, even a dangling one, so the real file is written and the link stays. The new
// file keeps the old one's permission bits; a file that did not exist yet gets the usual mode from the umask.
[[nodiscard]] Status write_file_atomically(const std::string& path, std::string_view contents);

}  // namespace nexus::utils
