#pragma once
//
// UDP multicast sockets.
//
// The engine and the simulator are separate processes exchanging real
// datagrams through the kernel, not two threads passing pointers. That costs
// latency and adds jitter -- which is the point. A feed handler that has never
// touched a socket has not been measured doing the thing it exists to do.
//
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>

namespace lob::net {

// Administratively scoped multicast (239/8), which routers will not forward
// off the local network. Appropriate for a simulator; also means a mistake
// cannot flood anything beyond this machine.
inline constexpr const char* kDefaultGroup = "239.192.0.1";
inline constexpr std::uint16_t kDefaultPort = 31337;

struct Error {
  std::string what;
  int err = 0;
  explicit operator bool() const noexcept { return !what.empty(); }
};

inline Error make_error(const char* op) {
  return Error{std::string(op) + ": " + std::strerror(errno), errno};
}

// ---------------------------------------------------------------------------
// Sender
// ---------------------------------------------------------------------------

class MulticastSender {
 public:
  ~MulticastSender() { close(); }

  MulticastSender() = default;
  MulticastSender(const MulticastSender&) = delete;
  MulticastSender& operator=(const MulticastSender&) = delete;

  Error open(const std::string& group, std::uint16_t port,
             const std::string& iface_addr = "127.0.0.1", int ttl = 1) {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) return make_error("socket");

    // TTL 1 keeps traffic on this host. Raising it would put a synthetic
    // exchange feed onto a real network, which is never what we want.
    if (::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) < 0)
      return make_error("IP_MULTICAST_TTL");

    // Loopback must be on: sender and receiver are on the same host.
    int loop = 1;
    if (::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) < 0)
      return make_error("IP_MULTICAST_LOOP");

    // Pin the outgoing interface explicitly. Left to the routing table,
    // multicast picks whatever the default route says, which under WSL2 is
    // eth0 rather than loopback -- and then the receiver bound to lo never
    // sees a packet, silently.
    in_addr ifaddr{};
    if (::inet_pton(AF_INET, iface_addr.c_str(), &ifaddr) != 1)
      return Error{"invalid interface address: " + iface_addr, EINVAL};
    if (::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr) < 0)
      return make_error("IP_MULTICAST_IF");

    // Enlarge the send buffer: a burst at open or close can otherwise be
    // dropped inside our own process, which would look like network loss and
    // corrupt the gap-recovery measurements.
    int sndbuf = 4 * 1024 * 1024;
    ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);

    std::memset(&dest_, 0, sizeof dest_);
    dest_.sin_family = AF_INET;
    dest_.sin_port = ::htons(port);
    if (::inet_pton(AF_INET, group.c_str(), &dest_.sin_addr) != 1)
      return Error{"invalid group address: " + group, EINVAL};

    return {};
  }

  // Returns bytes sent, or -1. EAGAIN is reported rather than retried: a full
  // socket buffer is information the caller needs, not something to hide.
  ssize_t send(const void* data, std::size_t len) noexcept {
    return ::sendto(fd_, data, len, 0, reinterpret_cast<const sockaddr*>(&dest_),
                    sizeof dest_);
  }

  int fd() const noexcept { return fd_; }

  void close() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
  sockaddr_in dest_{};
};

// ---------------------------------------------------------------------------
// Receiver
// ---------------------------------------------------------------------------

class MulticastReceiver {
 public:
  ~MulticastReceiver() { close(); }

  MulticastReceiver() = default;
  MulticastReceiver(const MulticastReceiver&) = delete;
  MulticastReceiver& operator=(const MulticastReceiver&) = delete;

  Error open(const std::string& group, std::uint16_t port,
             const std::string& iface_addr = "127.0.0.1") {
    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) return make_error("socket");

    int reuse = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0)
      return make_error("SO_REUSEADDR");

    // A large receive buffer is the difference between measuring our own
    // processing latency and measuring kernel drops. If the buffer overflows
    // the packet is gone before userspace sees it, and the loss appears in
    // the sequence tracker as a gap we did not cause.
    int rcvbuf = 16 * 1024 * 1024;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);

    // Kernel receive timestamps. This is the earliest moment we can attribute
    // to a packet, and the only honest starting point for "wire to book":
    // anything measured from the return of recv() has already excluded the
    // kernel's own queuing delay, which is precisely where jitter lives.
    int ts = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_TIMESTAMPNS, &ts, sizeof ts) < 0)
      return make_error("SO_TIMESTAMPNS");

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    // Bind to the group rather than INADDR_ANY so this socket receives only
    // this feed, even if other multicast traffic shares the port.
    if (::inet_pton(AF_INET, group.c_str(), &addr.sin_addr) != 1)
      return Error{"invalid group address: " + group, EINVAL};
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0)
      return make_error("bind");

    ip_mreq mreq{};
    if (::inet_pton(AF_INET, group.c_str(), &mreq.imr_multiaddr) != 1)
      return Error{"invalid group address: " + group, EINVAL};
    if (::inet_pton(AF_INET, iface_addr.c_str(), &mreq.imr_interface) != 1)
      return Error{"invalid interface address: " + iface_addr, EINVAL};
    if (::setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0)
      return make_error("IP_ADD_MEMBERSHIP");

    port_ = port;
    return {};
  }

  // One datagram. `kernel_ns` receives the SO_TIMESTAMPNS value if the kernel
  // supplied one, otherwise 0. Returns bytes read, 0 on timeout, -1 on error.
  ssize_t recv_one(void* buf, std::size_t len, std::uint64_t& kernel_ns) noexcept {
    iovec iov{buf, len};
    // Control buffer must be large enough for the timestamp cmsg; if it is
    // not, the kernel silently truncates and the timestamp disappears.
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(timespec))];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;

    const ssize_t n = ::recvmsg(fd_, &msg, 0);
    kernel_ns = 0;
    if (n <= 0) return n;

    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS) {
        timespec ts{};
        std::memcpy(&ts, CMSG_DATA(c), sizeof ts);
        kernel_ns = static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
                    static_cast<std::uint64_t>(ts.tv_nsec);
        break;
      }
    }
    return n;
  }

  // Blocks at most `ms` for a datagram to arrive. Used only for shutdown
  // responsiveness; the benchmark path busy-polls instead.
  Error set_recv_timeout(int ms) noexcept {
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) < 0)
      return make_error("SO_RCVTIMEO");
    return {};
  }

  Error set_nonblocking() noexcept;

  // Number of datagrams the kernel dropped for lack of receive buffer space.
  // Reported alongside results: drops we caused ourselves must never be
  // mistaken for the network loss the gap-recovery path is meant to handle.
  std::uint32_t kernel_drops() const noexcept;

  int fd() const noexcept { return fd_; }

  void close() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
  std::uint16_t port_ = 0;  // needed to locate this socket in /proc/net/udp
};

}  // namespace lob::net
