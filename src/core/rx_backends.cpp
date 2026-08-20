#include "lob/rx_backend.h"

#include <cstring>
#include <vector>

#if LOB_HAVE_IOURING
#include <liburing.h>
#endif

namespace lob::rx {
namespace {

constexpr std::size_t kBufferSize = 2048;
constexpr int kMaxBatch = 32;

// Shared socket setup. Every backend joins the group identically, so any
// measured difference between them is the receive mechanism and nothing else.
net::Error open_multicast_socket(net::MulticastReceiver& sock, const std::string& group,
                                 std::uint16_t port, const std::string& iface) {
  return sock.open(group, port, iface);
}

// Pulls the kernel receive timestamp out of a control buffer. Shared so that
// the three paths cannot drift into measuring subtly different instants.
std::uint64_t timestamp_from(msghdr& msg) {
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS) {
      timespec ts{};
      std::memcpy(&ts, CMSG_DATA(c), sizeof ts);
      return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
             static_cast<std::uint64_t>(ts.tv_nsec);
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// recv: one syscall per datagram
// ---------------------------------------------------------------------------

class RecvBackend final : public Backend {
 public:
  const char* name() const override { return "recv"; }

  net::Error open(const std::string& group, std::uint16_t port,
                  const std::string& iface) override {
    buffer_.resize(kBufferSize);
    if (auto e = open_multicast_socket(sock_, group, port, iface)) return e;
    return {};
  }

  int receive(RxPacket* out, int max, int timeout_ms) override {
    if (max <= 0) return 0;
    if (timeout_ms != last_timeout_) {
      sock_.set_recv_timeout(timeout_ms);
      last_timeout_ = timeout_ms;
    }
    std::uint64_t kernel_ns = 0;
    const ssize_t n = sock_.recv_one(buffer_.data(), buffer_.size(), kernel_ns);
    if (n <= 0) return n == 0 ? 0 : (errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1);

    out[0] = RxPacket{buffer_.data(), static_cast<std::uint32_t>(n), kernel_ns};
    return 1;
  }

  std::uint32_t kernel_drops() const override { return sock_.kernel_drops(); }

 private:
  net::MulticastReceiver sock_;
  std::vector<std::uint8_t> buffer_;
  int last_timeout_ = -1;
};

// ---------------------------------------------------------------------------
// recvmmsg: one syscall per batch
// ---------------------------------------------------------------------------

class RecvmmsgBackend final : public Backend {
 public:
  const char* name() const override { return "recvmmsg"; }

  net::Error open(const std::string& group, std::uint16_t port,
                  const std::string& iface) override {
    if (auto e = open_multicast_socket(sock_, group, port, iface)) return e;

    buffers_.resize(static_cast<std::size_t>(kMaxBatch) * kBufferSize);
    control_.resize(static_cast<std::size_t>(kMaxBatch) * kControlSize);
    msgs_.resize(kMaxBatch);
    iovecs_.resize(kMaxBatch);

    for (int i = 0; i < kMaxBatch; ++i) {
      iovecs_[static_cast<std::size_t>(i)].iov_base =
          buffers_.data() + static_cast<std::size_t>(i) * kBufferSize;
      iovecs_[static_cast<std::size_t>(i)].iov_len = kBufferSize;
    }
    return {};
  }

  int receive(RxPacket* out, int max, int timeout_ms) override {
    const int batch = max < kMaxBatch ? max : kMaxBatch;

    // recvmmsg's own timeout argument is not sufficient, and this is a real
    // trap rather than an oversight: Linux checks that timespec only *between*
    // received datagrams, never before the first one. On a silent feed the
    // call blocks forever no matter what timeout is passed. The engine hung
    // indefinitely at shutdown until SO_RCVTIMEO was set as well, which does
    // bound the initial wait.
    if (timeout_ms != last_timeout_) {
      sock_.set_recv_timeout(timeout_ms);
      last_timeout_ = timeout_ms;
    }

    // The headers must be reset every call: recvmmsg writes msg_controllen and
    // msg_flags back, and reusing a shrunken controllen silently loses the
    // timestamp on every subsequent batch.
    for (int i = 0; i < batch; ++i) {
      const auto u = static_cast<std::size_t>(i);
      std::memset(&msgs_[u], 0, sizeof(mmsghdr));
      msgs_[u].msg_hdr.msg_iov = &iovecs_[u];
      msgs_[u].msg_hdr.msg_iovlen = 1;
      msgs_[u].msg_hdr.msg_control = control_.data() + u * kControlSize;
      msgs_[u].msg_hdr.msg_controllen = kControlSize;
    }

    timespec ts{};
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1'000'000L;

    // MSG_WAITFORONE returns as soon as any datagram is available rather than
    // waiting for the batch to fill. Without it, a quiet feed would sit in the
    // kernel accumulating latency on the packets that did arrive -- turning a
    // throughput optimization into a latency regression.
    const int n = ::recvmmsg(sock_.fd(), msgs_.data(), static_cast<unsigned>(batch),
                             MSG_WAITFORONE, &ts);
    if (n <= 0) return (n == 0 || errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;

    for (int i = 0; i < n; ++i) {
      const auto u = static_cast<std::size_t>(i);
      out[i] = RxPacket{buffers_.data() + u * kBufferSize, msgs_[u].msg_len,
                        timestamp_from(msgs_[u].msg_hdr)};
    }
    return n;
  }

  std::uint32_t kernel_drops() const override { return sock_.kernel_drops(); }

 private:
  static constexpr std::size_t kControlSize = CMSG_SPACE(sizeof(timespec)) + 64;

  net::MulticastReceiver sock_;
  std::vector<std::uint8_t> buffers_;
  std::vector<std::uint8_t> control_;
  std::vector<mmsghdr> msgs_;
  std::vector<iovec> iovecs_;
  int last_timeout_ = -1;
};

// ---------------------------------------------------------------------------
// io_uring
// ---------------------------------------------------------------------------

#if LOB_HAVE_IOURING

class IoUringBackend final : public Backend {
 public:
  explicit IoUringBackend(bool sqpoll) : sqpoll_(sqpoll) {}

  ~IoUringBackend() override {
    if (ring_initialized_) io_uring_queue_exit(&ring_);
  }

  const char* name() const override { return sqpoll_ ? "iouring-sqpoll" : "iouring"; }

  net::Error open(const std::string& group, std::uint16_t port,
                  const std::string& iface) override {
    if (auto e = open_multicast_socket(sock_, group, port, iface)) return e;

    io_uring_params params{};
    if (sqpoll_) {
      // A kernel thread polls the submission queue, so submitting work costs
      // a store rather than a syscall. This is the closest a socket-based path
      // gets to the "no syscall in steady state" property that kernel bypass
      // is prized for.
      params.flags |= IORING_SETUP_SQPOLL;
      params.sq_thread_idle = 1000;  // ms before the poller sleeps
    }

    int rc = io_uring_queue_init_params(kDepth, &ring_, &params);
    if (rc < 0 && sqpoll_) {
      // SQPOLL needs privileges that are not always available. Falling back is
      // fine; pretending we did not is not, so the status string records it
      // and the results header will show it.
      status_ = "SQPOLL unavailable (" + std::string(std::strerror(-rc)) +
                "), fell back to ordinary submission";
      sqpoll_active_ = false;
      io_uring_params plain{};
      rc = io_uring_queue_init_params(kDepth, &ring_, &plain);
    } else if (rc >= 0 && sqpoll_) {
      sqpoll_active_ = true;
    }
    if (rc < 0) return net::Error{"io_uring_queue_init: " + std::string(std::strerror(-rc)), -rc};
    ring_initialized_ = true;

    slots_.resize(kDepth);
    for (std::size_t i = 0; i < kDepth; ++i) {
      slots_[i].buffer.resize(kBufferSize);
      slots_[i].control.resize(kControlSize);
      if (!arm(i)) to_rearm_.push_back(i);
    }
    io_uring_submit(&ring_);
    return {};
  }

  int receive(RxPacket* out, int max, int timeout_ms) override {
    // Re-arm the slots the caller finished with. Deferred to here because the
    // RxPacket handed out last call points straight into that kernel-filled
    // buffer; re-arming any earlier would let the kernel overwrite data the
    // consumer is still reading.
    drain_rearm_queue();

    __kernel_timespec ts{};
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = static_cast<long long>(timeout_ms % 1000) * 1'000'000LL;

    io_uring_cqe* cqe = nullptr;
    const int rc = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);
    if (rc == -ETIME || rc == -EAGAIN || rc == -EINTR) return 0;
    if (rc < 0) return -1;

    // Drain everything already complete, not just the one we waited for: the
    // whole point is to amortize the wait across a batch.
    int count = 0;
    unsigned head = 0;
    unsigned seen = 0;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      ++seen;
      const auto index = static_cast<std::size_t>(io_uring_cqe_get_data64(cqe));
      if (index < slots_.size()) {
        if (cqe->res > 0 && count < max) {
          Slot& s = slots_[index];
          out[count++] = RxPacket{s.buffer.data(), static_cast<std::uint32_t>(cqe->res),
                                  timestamp_from(s.msg)};
          to_rearm_.push_back(index);
        } else {
          // Errored or empty: queue the slot for re-arming rather than arming
          // it inline, so a full submission queue cannot lose it.
          //
          // Counted, because a completion that carries no packet is a packet
          // the engine will never see. If that is happening it shows up
          // downstream as a sequence gap with no kernel drops -- a
          // contradictory pair that is impossible to diagnose without knowing
          // the completions failed here.
          if (cqe->res < 0) {
            ++cqe_errors_;
            last_error_ = -cqe->res;
          } else if (cqe->res == 0) {
            ++empty_completions_;
          } else {
            ++overflow_discards_;  // res > 0 but the caller's batch was full
          }
          to_rearm_.push_back(index);
        }
      }
      if (count >= max) break;
    }
    io_uring_cq_advance(&ring_, seen);
    // Anything queued by an errored completion goes back out now; slots
    // holding data the caller is about to read wait until the next call.
    if (count == 0) drain_rearm_queue();
    return count;
  }

  std::uint32_t kernel_drops() const override { return sock_.kernel_drops(); }

  std::string status() const override {
    std::string base = status_.empty()
                           ? (sqpoll_ ? (sqpoll_active_ ? "SQPOLL active" : "SQPOLL requested")
                                      : "ok")
                           : status_;
    // A non-zero count here means the submission queue was full and receives
    // were briefly not posted. Recoverable now, but it is the shape of the bug
    // that previously caused silent packet loss, so it stays visible.
    if (arm_failures_ > 0)
      base += " [" + std::to_string(arm_failures_) + " deferred re-arms]";
    if (cqe_errors_ > 0)
      base += " [" + std::to_string(cqe_errors_) + " completion errors, last " +
              std::strerror(static_cast<int>(last_error_)) + "]";
    if (empty_completions_ > 0)
      base += " [" + std::to_string(empty_completions_) + " empty completions]";
    if (overflow_discards_ > 0)
      base += " [" + std::to_string(overflow_discards_) + " DISCARDED PACKETS]";
    return base;
  }

 private:
  static constexpr unsigned kDepth = 64;
  static constexpr std::size_t kControlSize = CMSG_SPACE(sizeof(timespec)) + 64;

  struct Slot {
    std::vector<std::uint8_t> buffer;
    std::vector<std::uint8_t> control;
    iovec iov{};
    msghdr msg{};
  };

  // Returns false when no submission slot was available. The caller MUST retry
  // such a slot rather than forget it.
  //
  // The first version returned void and simply gave up here. Every failure
  // permanently retired one of the 64 receive slots, so under load the backend
  // quietly starved itself of posted receives -- which showed up as a sequence
  // gap with zero kernel drops, a combination that makes no sense until you
  // realize the receives were never posted in the first place.
  [[nodiscard]] bool arm(std::size_t index) {
    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (sqe == nullptr) {
      ++arm_failures_;
      return false;
    }

    Slot& s = slots_[index];
    s.iov.iov_base = s.buffer.data();
    s.iov.iov_len = s.buffer.size();
    std::memset(&s.msg, 0, sizeof s.msg);
    s.msg.msg_iov = &s.iov;
    s.msg.msg_iovlen = 1;
    s.msg.msg_control = s.control.data();
    s.msg.msg_controllen = s.control.size();

    io_uring_prep_recvmsg(sqe, sock_.fd(), &s.msg, 0);
    io_uring_sqe_set_data64(sqe, index);
    return true;
  }

  // Re-posts every slot waiting to go back into flight, keeping any that could
  // not be posted this round.
  void drain_rearm_queue() {
    if (to_rearm_.empty()) return;
    std::size_t kept = 0;
    for (const std::size_t index : to_rearm_) {
      if (!arm(index)) to_rearm_[kept++] = index;
    }
    to_rearm_.resize(kept);
    io_uring_submit(&ring_);
  }

  net::MulticastReceiver sock_;
  io_uring ring_{};
  bool ring_initialized_ = false;
  bool sqpoll_ = false;
  bool sqpoll_active_ = false;
  std::string status_;
  std::vector<Slot> slots_;
  std::vector<std::size_t> to_rearm_;
  std::uint64_t arm_failures_ = 0;
  std::uint64_t cqe_errors_ = 0;
  std::uint64_t empty_completions_ = 0;
  std::uint64_t overflow_discards_ = 0;
  std::uint64_t last_error_ = 0;
};

#endif  // LOB_HAVE_IOURING

}  // namespace

std::unique_ptr<Backend> make_backend(const std::string& kind) {
  if (kind == "recv") return std::make_unique<RecvBackend>();
  if (kind == "recvmmsg") return std::make_unique<RecvmmsgBackend>();
#if LOB_HAVE_IOURING
  if (kind == "iouring") return std::make_unique<IoUringBackend>(false);
  if (kind == "iouring-sqpoll") return std::make_unique<IoUringBackend>(true);
#endif
  return nullptr;
}

std::string available_backends() {
#if LOB_HAVE_IOURING
  return "recv | recvmmsg | iouring | iouring-sqpoll";
#else
  return "recv | recvmmsg   (io_uring not compiled in: liburing was not found)";
#endif
}

}  // namespace lob::rx
