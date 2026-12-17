#pragma once
// A file one process writes through a mapping and others read through theirs (the status files
// under /dev/shm). The writer never truncates or resizes a file somebody may have mapped: a reader
// that touches a page past the new end is killed with SIGBUS. It puts a new file in the path's
// place instead; a reader keeps the old one, whole, until it notices.
#include <sys/types.h>

#include <cstddef>
#include <string>

namespace fastmm::detail {

// Which file a reader has mapped.
struct FileId {
  dev_t dev = 0;
  ino_t ino = 0;
  off_t size = 0;
};

// Maps a new zeroed file of `bytes` for writing and renames it over `path`; nullptr fills `error`.
[[nodiscard]] void* map_new_file(const std::string& path, std::size_t bytes, std::string* error);

// The file open at `fd`.
[[nodiscard]] FileId file_id(int fd) noexcept;
// Another file is at `path` than `id`, or it has another size (an older build truncates in place).
// False when there is none: the reader keeps what it has.
[[nodiscard]] bool replaced(const std::string& path, const FileId& id) noexcept;

}  // namespace fastmm::detail
