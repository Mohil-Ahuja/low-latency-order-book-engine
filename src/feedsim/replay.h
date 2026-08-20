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
// Why bother, when synthetic data already validates the engine: a real session
// has a message mix, a symbol distribution and above all a burst structure that
// no Poisson generator reproduces. The open and the close are where tail
// latency actually lives, and they are the part a synthetic feed cannot fake.
//
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "lob/itch.h"

namespace lob::feedsim {

class ItchFileReader {
 public:
  // Loads up to `byte_limit` of the file into memory.
  //
  // A full trading day is tens of gigabytes expanded, so replaying one whole
  // is not the goal -- and streaming it during the send loop would put disk
  // I/O on the timed path, repeating the mistake that made the synthetic
  // generator the thing being measured. A bounded prefix, loaded before the
  // clock starts, keeps the measurement honest.
  bool load(const std::string& path, std::size_t byte_limit, std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
      error = "cannot open " + path;
      return false;
    }
    buffer_.resize(byte_limit);
    const std::size_t got = std::fread(buffer_.data(), 1, byte_limit, f);
    const bool truncated_by_limit = (got == byte_limit);
    std::fclose(f);
    buffer_.resize(got);

    if (got == 0) {
      error = path + " is empty";
      return false;
    }
    truncated_ = truncated_by_limit;
    index();
    if (messages_.empty()) {
      error = path + " contains no parseable ITCH messages -- is it really a "
                     "BinaryFILE capture, and fully decompressed?";
      return false;
    }
    return true;
  }

  struct Message {
    std::uint32_t offset;
    std::uint16_t length;
  };

  const std::vector<Message>& messages() const noexcept { return messages_; }
  const std::uint8_t* at(const Message& m) const noexcept {
    return buffer_.data() + m.offset;
  }
  bool truncated() const noexcept { return truncated_; }

  // Counts of each message type seen, indexed by the type character. Reported
  // so the replayed mix can be compared against the synthetic one -- if the
  // engine has only ever seen the synthetic proportions, a real session is the
  // first time its branch predictor sees the truth.
  const std::uint64_t* type_counts() const noexcept { return type_counts_; }

  std::uint64_t unparseable_tail_bytes() const noexcept { return tail_bytes_; }

 private:
  void index() {
    std::size_t p = 0;
    const std::size_t n = buffer_.size();
    while (p + 2 <= n) {
      const std::uint16_t len = itch::be16(buffer_.data() + p);
      // A zero length would loop forever; an oversized one means we have lost
      // framing. Either way the remainder is unusable, which is expected when
      // the file is a truncated prefix of a larger capture.
      if (len == 0 || len > 1024 || p + 2 + len > n) break;
      messages_.push_back(Message{static_cast<std::uint32_t>(p + 2), len});
      ++type_counts_[buffer_[p + 2]];
      p += 2 + len;
    }
    tail_bytes_ = static_cast<std::uint64_t>(n - p);
  }

  std::vector<std::uint8_t> buffer_;
  std::vector<Message> messages_;
  std::uint64_t type_counts_[256] = {};
  std::uint64_t tail_bytes_ = 0;
  bool truncated_ = false;
};

}  // namespace lob::feedsim
