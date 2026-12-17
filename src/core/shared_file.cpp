#include "shared_file.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace fastmm::detail {

void* map_new_file(const std::string& path, std::size_t bytes, std::string* error) {
  const auto fail = [&](const char* what) -> void* {
    if (error != nullptr) *error = std::string(what) + ": " + std::strerror(errno);
    return nullptr;
  };
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
    if (error != nullptr) *error = "exists and is not a regular file";
    return nullptr;
  }
  const std::string tmp = path + ".new";
  static_cast<void>(::unlink(tmp.c_str()));  // left by a process that died here
  const int fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) return fail("open");
  void* p = MAP_FAILED;
  const char* step = "ftruncate";
  if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
    step = "mmap";
    p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  }
  if (p != MAP_FAILED) {
    step = "rename";
    if (::rename(tmp.c_str(), path.c_str()) == 0) {
      ::close(fd);
      return p;
    }
  }
  static_cast<void>(fail(step));
  if (p != MAP_FAILED) ::munmap(p, bytes);
  ::close(fd);
  static_cast<void>(::unlink(tmp.c_str()));
  return nullptr;
}

FileId file_id(int fd) noexcept {
  struct stat st {};
  if (::fstat(fd, &st) != 0) return {};
  return {st.st_dev, st.st_ino, st.st_size};
}

bool replaced(const std::string& path, const FileId& id) noexcept {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return false;
  return st.st_dev != id.dev || st.st_ino != id.ino || st.st_size != id.size;
}

}  // namespace fastmm::detail
