#pragma once
//
// Swappable packet receive paths.
//
// Four ways to get datagrams out of the kernel, from one syscall per packet
// down to none at all on the hot path:
//
//   recv      one recvmsg per datagram. The obvious implementation.
//   recvmmsg  one syscall for a batch. Same kernel work, amortized entry cost.
//   io_uring  submission and completion queues shared with the kernel.
//   io_uring+ the same, with SQPOLL: a kernel thread polls the submission
//             queue, so a steady-state receive costs no syscall whatsoever.
//
// The interface is batch-oriented deliberately. A virtual call per *packet*
// would be a real cost on a path this short and would contaminate exactly the
// comparison being made; a virtual call per batch of up to 32 is noise. That
// is the only indirection here, and every backend pays it equally.
//
// Buffers are owned by the backend. A RxPacket points into them and stays
// valid only until the next receive() call, which is what allows the io_uring
// path to hand back kernel-filled memory without copying it.
//
#include <cstdint>
#include <memory>
#include <string>

#include "lob/net.h"

namespace lob::rx {

struct RxPacket {
  const std::uint8_t* data;
  std::uint32_t len;
  std::uint64_t kernel_ns;  // SO_TIMESTAMPNS, 0 if the kernel supplied none
};

class Backend {
 public:
  virtual ~Backend() = default;

  virtual const char* name() const = 0;
  virtual net::Error open(const std::string& group, std::uint16_t port,
                          const std::string& iface) = 0;

  // Fills up to `max` packets. Returns the number received, 0 on timeout, or
  // -1 on error. Blocks at most `timeout_ms`.
  virtual int receive(RxPacket* out, int max, int timeout_ms) = 0;

  // Datagrams the kernel discarded for lack of receive buffer space. Ours, not
  // the network's, and reported separately for exactly that reason.
  virtual std::uint32_t kernel_drops() const = 0;

  // Whether this backend is doing what its name claims. SQPOLL in particular
  // requires privileges that are not always granted, and silently falling back
  // to ordinary submission while still reporting "io_uring+sqpoll" would make
  // the experiment a lie.
  virtual std::string status() const { return "ok"; }
};

// Returns nullptr if `kind` is unknown. Recognized: "recv", "recvmmsg",
// "iouring", "iouring-sqpoll".
std::unique_ptr<Backend> make_backend(const std::string& kind);

// Names of every backend that was compiled in, for --help and for the results
// header.
std::string available_backends();

}  // namespace lob::rx
