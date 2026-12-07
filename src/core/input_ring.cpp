#include "fastmm/core/input_ring.hpp"

#include "fastmm/core/time.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace fastmm {

namespace {

constexpr std::int64_t kFollowNs = 1'000'000'000;

// An exclusive lock on the file, or -1 with `why` set.
int lock_file(const std::string& path, std::string& why) noexcept {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    why = "cannot open " + path + ": " + std::strerror(errno);
    return -1;
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    why = path + ": another writer holds it";
    ::close(fd);
    return -1;
  }
  return fd;
}

}  // namespace

std::uint64_t file_inode(const std::string& path) noexcept {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return 0;
  return static_cast<std::uint64_t>(st.st_ino);
}

// ---- InputWriter ----------------------------------------------------------------------------

Result<InputWriter, std::string> InputWriter::open(const std::string& path) {
  std::string why;
  const int fd = lock_file(path, why);
  if (fd < 0) return fail(std::move(why));
  auto ring = ShmRing::open(path);
  if (!ring) {
    ::close(fd);
    return fail(ring.error());
  }
  InputWriter w;
  w.path_ = path;
  w.ring_.emplace(std::move(*ring));
  w.lock_fd_ = fd;
  struct stat st {};
  if (::fstat(fd, &st) == 0) w.ino_ = static_cast<std::uint64_t>(st.st_ino);
  w.checked_ns_ = wall_now().ns;
  return w;
}

Result<InputWriter, std::string> InputWriter::create(const std::string& path,
                                                     std::size_t ring_bytes) {
  if (file_inode(path) != 0) {
    std::string why;
    const int fd = lock_file(path, why);
    if (fd < 0) return fail(std::move(why));
    ::close(fd);
    ::unlink(path.c_str());  // a new file: a session reading the old one moves to it
  }
  auto ring = ShmRing::create(path, ring_bytes);
  if (!ring) return fail(ring.error());
  return open(path);
}

InputWriter::InputWriter(InputWriter&& o) noexcept
    : path_(std::move(o.path_)),
      ring_(std::move(o.ring_)),
      lock_fd_(std::exchange(o.lock_fd_, -1)),
      ino_(o.ino_),
      checked_ns_(o.checked_ns_),
      seq_(o.seq_),
      dropped_(o.dropped_),
      reopened_(o.reopened_) {
  o.ring_.reset();
}

InputWriter& InputWriter::operator=(InputWriter&& o) noexcept {
  if (this != &o) {
    close();
    path_ = std::move(o.path_);
    ring_ = std::move(o.ring_);
    o.ring_.reset();
    lock_fd_ = std::exchange(o.lock_fd_, -1);
    ino_ = o.ino_;
    checked_ns_ = o.checked_ns_;
    seq_ = o.seq_;
    dropped_ = o.dropped_;
    reopened_ = o.reopened_;
  }
  return *this;
}

InputWriter::~InputWriter() {
  close();
}

void InputWriter::close() noexcept {
  ring_.reset();
  if (lock_fd_ >= 0) ::close(lock_fd_);
  lock_fd_ = -1;
}

void InputWriter::follow() noexcept {
  const std::uint64_t ino = file_inode(path_);
  if (ino == 0 || ino == ino_) return;
  std::string why;
  const int fd = lock_file(path_, why);
  if (fd < 0) return;
  auto ring = ShmRing::open(path_);
  if (!ring) {
    ::close(fd);
    return;  // being made: the next look takes it
  }
  close();
  ring_.emplace(std::move(*ring));
  lock_fd_ = fd;
  ino_ = ino;
  ++reopened_;
}

bool InputWriter::write(std::string_view key,
                        std::span<const std::byte> record,
                        std::int64_t sent_ns) {
  if (key.size() > kInputKeyLen || record.size() > kMaxInputBytes) return false;
  const std::int64_t now = wall_now().ns;
  if (now - checked_ns_ >= kFollowNs) {
    checked_ns_ = now;
    follow();
  }
  if (!ring_) return false;
  InputWire w;
  w.begin(record.size(), seq_ + 1, sent_ns < 0 ? now : sent_ns);
  static_cast<void>(w.set_key(key));
  if (!record.empty()) std::memcpy(w.data, record.data(), record.size());
  std::memset(w.data + record.size(), 0, w.len - offsetof(InputWire, data) - record.size());
  if (!ring_->try_push(&w, w.len)) {
    ++dropped_;
    return false;
  }
  ++seq_;
  return true;
}

// ---- OutputReader ---------------------------------------------------------------------------

Result<OutputReader, std::string> OutputReader::open(const std::string& path) {
  auto ring = ShmRing::open(path);
  if (!ring) return fail(ring.error());
  OutputReader r;
  r.path_ = path;
  r.ring_.emplace(std::move(*ring));
  r.ino_ = file_inode(path);
  r.checked_ns_ = wall_now().ns;
  return r;
}

const InputWire* OutputReader::read() noexcept {
  const std::int64_t now = wall_now().ns;
  if (now - checked_ns_ >= kFollowNs) {
    checked_ns_ = now;
    const std::uint64_t ino = file_inode(path_);
    if (ino != 0 && ino != ino_) {
      if (auto ring = ShmRing::open(path_); ring) {
        ring_.emplace(std::move(*ring));
        ino_ = ino;
        last_seq_ = 0;
      }
    }
  }
  if (!ring_) return nullptr;
  const std::byte* p = ring_->try_peek();
  if (p == nullptr) return nullptr;
  const auto* w = reinterpret_cast<const InputWire*>(p);
  const std::size_t n = w->len < sizeof(InputWire) ? w->len : sizeof(InputWire);
  std::memcpy(&rec_, p, n);
  if (n < sizeof(InputWire))
    std::memset(reinterpret_cast<std::byte*>(&rec_) + n, 0, sizeof(InputWire) - n);
  ring_->release();
  if (rec_.size > kMaxInputBytes) rec_.size = static_cast<std::uint16_t>(kMaxInputBytes);
  if (last_seq_ != 0 && rec_.seq > last_seq_ + 1) gaps_ += rec_.seq - last_seq_ - 1;
  last_seq_ = rec_.seq;
  return &rec_;
}

}  // namespace fastmm
