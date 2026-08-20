//
// The ITCH BinaryFILE reader.
//
// Deliberately does not depend on a downloaded capture. A test that only runs
// when a 4 GB file happens to be present is a test that does not run, and the
// framing logic here is exactly the sort of length-prefix arithmetic that
// fails silently: a wrong offset produces plausible-looking garbage rather
// than a crash.
//
// The file this builds is byte-identical in structure to NASDAQ's published
// format -- a bare sequence of messages, each preceded by a two-byte
// big-endian length -- so passing here means the reader will frame a real
// capture correctly too.
//
#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "lob/itch_encode.h"
#include "src/feedsim/replay.h"

namespace {

using lob::feedsim::ItchFileReader;

// A self-deleting temporary file, so a failing assertion cannot leave debris
// behind in the working directory.
class TempFile {
 public:
  explicit TempFile(const std::vector<std::uint8_t>& bytes) {
    // mkstemp rather than tmpnam: tmpnam returns a name that another process
    // can claim before this one opens it, and the linker warns about it, which
    // check_all.sh treats as a build failure.
    char tmpl[] = "/tmp/lob_replay_XXXXXX";
    const int fd = ::mkstemp(tmpl);
    path_ = tmpl;
    if (fd >= 0) {
      if (!bytes.empty()) {
        const ssize_t written = ::write(fd, bytes.data(), bytes.size());
        (void)written;
      }
      ::close(fd);
    }
  }
  ~TempFile() { std::remove(path_.c_str()); }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

// Appends one length-prefixed message, as the file format requires.
void append(std::vector<std::uint8_t>& out, const std::uint8_t* msg, std::size_t len) {
  std::uint8_t prefix[2];
  lob::itch::put16(prefix, static_cast<std::uint16_t>(len));
  out.insert(out.end(), prefix, prefix + 2);
  out.insert(out.end(), msg, msg + len);
}

// Builds a capture with a realistic mix of message types.
std::vector<std::uint8_t> build_capture(int adds, int deletes, int executes) {
  std::vector<std::uint8_t> out;
  std::uint8_t msg[64];
  lob::itch::OrderRef ref = 1;

  for (int i = 0; i < adds; ++i) {
    const std::size_t n = lob::itch::encode_add_order(
        msg, static_cast<std::uint16_t>(i % 100), 1'000'000ull + i, ref++,
        (i & 1) ? lob::itch::Side::kBuy : lob::itch::Side::kSell, 100,
        "TEST", 100'0000 + static_cast<lob::itch::Price>(i % 50) * 100);
    append(out, msg, n);
  }
  for (int i = 0; i < deletes; ++i) {
    const std::size_t n = lob::itch::encode_order_delete(
        msg, static_cast<std::uint16_t>(i % 100), 2'000'000ull + i,
        static_cast<lob::itch::OrderRef>(i + 1));
    append(out, msg, n);
  }
  for (int i = 0; i < executes; ++i) {
    const std::size_t n = lob::itch::encode_order_executed(
        msg, static_cast<std::uint16_t>(i % 100), 3'000'000ull + i,
        static_cast<lob::itch::OrderRef>(i + 1), 50, static_cast<std::uint64_t>(i));
    append(out, msg, n);
  }
  return out;
}

}  // namespace

TEST(ItchReplay, FramesEveryMessage) {
  const auto bytes = build_capture(500, 300, 200);
  TempFile file(bytes);

  ItchFileReader reader;
  std::string error;
  ASSERT_TRUE(reader.load(file.path(), 1 << 30, error)) << error;

  EXPECT_EQ(reader.messages().size(), 1000u);
  EXPECT_EQ(reader.unparseable_tail_bytes(), 0u)
      << "a complete file must leave no trailing bytes";
  EXPECT_FALSE(reader.truncated());

  EXPECT_EQ(reader.type_counts()[static_cast<unsigned char>('A')], 500u);
  EXPECT_EQ(reader.type_counts()[static_cast<unsigned char>('D')], 300u);
  EXPECT_EQ(reader.type_counts()[static_cast<unsigned char>('E')], 200u);
}

TEST(ItchReplay, MessageBodiesSurviveFraming) {
  // The framing must hand back the message itself, not the length prefix and
  // not an off-by-two view of it -- which would still decode into something
  // that looks like a valid message of a different type.
  const auto bytes = build_capture(10, 0, 0);
  TempFile file(bytes);

  ItchFileReader reader;
  std::string error;
  ASSERT_TRUE(reader.load(file.path(), 1 << 30, error)) << error;
  ASSERT_EQ(reader.messages().size(), 10u);

  for (std::size_t i = 0; i < reader.messages().size(); ++i) {
    const auto& m = reader.messages()[i];
    const std::uint8_t* p = reader.at(m);
    EXPECT_EQ(p[0], static_cast<std::uint8_t>('A'));
    EXPECT_EQ(m.length, lob::itch::size_of(lob::itch::MsgType::kAddOrder));
    // Order references were assigned 1..10 in order.
    EXPECT_EQ(lob::itch::be64(p + 11), static_cast<std::uint64_t>(i + 1));
  }
}

TEST(ItchReplay, TruncatedTailIsReportedNotParsed) {
  // The published captures are gigabytes; this project reads a prefix, so the
  // final message is routinely cut mid-body. That must be reported and
  // skipped, never parsed out of the buffer's end.
  auto bytes = build_capture(50, 0, 0);
  const std::size_t whole = bytes.size();
  bytes.resize(whole - 10);  // chop the last message in half
  TempFile file(bytes);

  ItchFileReader reader;
  std::string error;
  ASSERT_TRUE(reader.load(file.path(), 1 << 30, error)) << error;

  EXPECT_EQ(reader.messages().size(), 49u) << "the half message must not be framed";
  EXPECT_GT(reader.unparseable_tail_bytes(), 0u);
}

TEST(ItchReplay, ByteLimitStopsAtAMessageBoundary) {
  const auto bytes = build_capture(200, 0, 0);
  TempFile file(bytes);

  // Read a prefix that lands mid-message.
  const std::size_t limit = 38 * 20 + 7;
  ItchFileReader reader;
  std::string error;
  ASSERT_TRUE(reader.load(file.path(), limit, error)) << error;

  EXPECT_TRUE(reader.truncated());
  EXPECT_GT(reader.messages().size(), 0u);
  // Whatever it framed must be entirely inside the bytes actually read.
  for (const auto& m : reader.messages()) {
    EXPECT_LE(m.offset + m.length, limit);
  }
}

TEST(ItchReplay, RejectsAFileThatIsNotACapture) {
  // Text, not ITCH. The reader must say so rather than emit garbage messages:
  // a length prefix read out of ASCII is a large number, and the guard on
  // implausible lengths is what stops it walking off the buffer.
  std::vector<std::uint8_t> junk;
  const char* text = "this is not a binary ITCH capture, it is a sentence.\n";
  junk.assign(reinterpret_cast<const std::uint8_t*>(text),
              reinterpret_cast<const std::uint8_t*>(text) + std::strlen(text));
  TempFile file(junk);

  ItchFileReader reader;
  std::string error;
  EXPECT_FALSE(reader.load(file.path(), 1 << 30, error));
  EXPECT_FALSE(error.empty());
}

TEST(ItchReplay, MissingFileIsAnError) {
  ItchFileReader reader;
  std::string error;
  EXPECT_FALSE(reader.load("/nonexistent/path/to/nothing.itch", 1 << 20, error));
  EXPECT_NE(error.find("cannot open"), std::string::npos);
}
