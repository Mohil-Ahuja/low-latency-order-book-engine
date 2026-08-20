#pragma once
//
// Reads a real NASDAQ TotalView-ITCH 5.0 capture.
//
// The published sample files are in NASDAQ's "BinaryFILE" format: a bare
// sequence of messages, each preceded by a two-byte big-endian length. There is
// no MoldUDP64 framing in the file -- that is transport, and a capture is not a
// transport. The simulator re-frames the messages as it publishes them, which
// is also what makes replayed traffic exercise the same sequence-tracking and
// gap-detection paths as synthetic traffic.
//
// The file is mapped, not read.
//
// The first version loaded it into a std::vector, which meant a gigabyte of
// capture became a gigabyte of anonymous memory the kernel could not reclaim.
// On a WSL2 guest with 3.9 GB that was enough to get the differential
// validation OOM-killed part way through a run, taking an unrelated build with
// it. Mapped pages are file-backed: they are evictable under pressure and
// reload on demand, so the resident cost is whatever the working set happens to
// be rather than the size of the capture. That is the difference between
// validating against 229 MB of real data and validating against all of it.
//
// Iteration is a callback rather than an index. Building a std::vector of
// message offsets was itself 180 MB for a gigabyte of capture, to store
// information that is recomputed from the length prefix in a couple of
// instructions.
//
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "lob/itch.h"

namespace lob::feedsim {

class ItchFileReader {
 public:
  ItchFileReader() = default;
  ~ItchFileReader() { close(); }

  ItchFileReader(const ItchFileReader&) = delete;
  ItchFileReader& operator=(const ItchFileReader&) = delete;

  // Maps up to `byte_limit` bytes of the file.
  //
  // A full trading day is tens of gigabytes expanded, and replaying one whole
  // is not the goal. Whatever is mapped is available before the clock starts,
  // so no disk I/O ever lands on the timed path -- which is the mistake that
  // made the synthetic generator the thing being measured.
  bool map(const std::string& path, std::size_t byte_limit, std::string& error) {
    close();

    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) {
      error = "cannot open " + path;
      return false;
    }

    struct stat st {};
    if (::fstat(fd_, &st) != 0 || st.st_size <= 0) {
      error = path + " is empty or unreadable";
      close();
      return false;
    }

    const auto file_size = static_cast<std::size_t>(st.st_size);
    size_ = file_size < byte_limit ? file_size : byte_limit;
    truncated_ = size_ < file_size;

    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
    if (p == MAP_FAILED) {
      error = "cannot map " + path;
      close();
      return false;
    }
    data_ = static_cast<const std::uint8_t*>(p);

    // Sequential access, read once. Tells the kernel to read ahead
    // aggressively and to drop pages behind us rather than retaining them.
    ::madvise(const_cast<std::uint8_t*>(data_), size_, MADV_SEQUENTIAL);

    // A quick scan to validate framing and gather counts before anything
    // depends on the file being what it claims to be.
    scan();
    if (messages_ == 0) {
      error = path + " contains no parseable ITCH messages -- is it really a "
                     "BinaryFILE capture, and fully decompressed?";
      close();
      return false;
    }
    return true;
  }

  // Calls fn(const std::uint8_t* msg, std::uint16_t len) for every message, in
  // order. Framing is re-derived from the length prefixes each pass, which is
  // cheaper than storing it.
  template <typename Fn>
  void for_each(Fn&& fn) const {
    std::size_t p = 0;
    while (p + 2 <= size_) {
      const std::uint16_t len = itch::be16(data_ + p);
      if (len == 0 || len > 1024 || p + 2 + len > size_) break;
      fn(data_ + p + 2, len);
      p += 2 + len;
    }
  }

  std::uint64_t messages() const noexcept { return messages_; }
  bool truncated() const noexcept { return truncated_; }
  std::size_t size() const noexcept { return size_; }

  // Counts of each message type, indexed by type character. Reported so the
  // replayed mix can be compared against the synthetic one.
  const std::uint64_t* type_counts() const noexcept { return type_counts_; }

  // Bytes at the end that were not a complete message. Expected when the file
  // is a truncated prefix of a larger capture; on a complete file it would
  // mean the framing assumption is wrong.
  std::uint64_t unparseable_tail_bytes() const noexcept { return tail_bytes_; }

  void close() noexcept {
    if (data_ != nullptr) {
      ::munmap(const_cast<std::uint8_t*>(data_), size_);
      data_ = nullptr;
    }
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    size_ = 0;
    messages_ = 0;
    tail_bytes_ = 0;
  }

 private:
  void scan() {
    std::size_t p = 0;
    while (p + 2 <= size_) {
      const std::uint16_t len = itch::be16(data_ + p);
      // A zero length would loop forever; an implausible one means framing is
      // lost. Either way the remainder is unusable, which is expected when the
      // file is a truncated prefix.
      if (len == 0 || len > 1024 || p + 2 + len > size_) break;
      ++messages_;
      ++type_counts_[data_[p + 2]];
      p += 2 + len;
    }
    tail_bytes_ = static_cast<std::uint64_t>(size_ - p);
  }

  int fd_ = -1;
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
  std::uint64_t messages_ = 0;
  std::uint64_t type_counts_[256] = {};
  std::uint64_t tail_bytes_ = 0;
  bool truncated_ = false;
};

}  // namespace lob::feedsim
