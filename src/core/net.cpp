#include "lob/net.h"

#include <fcntl.h>

#include <fstream>
#include <sstream>

namespace lob::net {

Error MulticastReceiver::set_nonblocking() noexcept {
  const int flags = ::fcntl(fd_, F_GETFL, 0);
  if (flags < 0) return make_error("F_GETFL");
  if (::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) return make_error("F_SETFL");
  return {};
}

// Datagrams the kernel discarded because our receive buffer was full.
//
// This number decides how to read every other number the engine reports. A gap
// in the sequence stream means one of two very different things: the simulator
// deliberately dropped a packet (the case gap recovery exists to handle), or
// we were too slow to drain the socket and the kernel dropped it for us. The
// second is a failure of the engine being measured, and reporting it as
// network loss would be flattering and false.
//
// /proc/net/udp exposes it per socket; the last column is the drop count.
// Parsing a proc file is far too slow for the hot path, which is why this is
// only ever called at startup and shutdown.
std::uint32_t MulticastReceiver::kernel_drops() const noexcept {
  if (port_ == 0) return 0;

  std::ifstream f("/proc/net/udp");
  if (!f) return 0;

  std::string line;
  std::getline(f, line);  // discard the header row

  while (std::getline(f, line)) {
    std::istringstream is(line);
    std::string slot, local, remote, state, queues, timer, retransmit, uid,
        timeout, inode, ref, pointer, drops;
    // Columns: sl local rem st tx:rx tr:when retrnsmt uid timeout inode ref
    //          pointer drops
    if (!(is >> slot >> local >> remote >> state >> queues >> timer >>
          retransmit >> uid >> timeout >> inode >> ref >> pointer >> drops))
      continue;

    // local is "ADDRESS:PORT" with both in uppercase hex.
    const auto colon = local.rfind(':');
    if (colon == std::string::npos) continue;

    unsigned parsed_port = 0;
    std::istringstream ps(local.substr(colon + 1));
    ps >> std::hex >> parsed_port;
    if (parsed_port != port_) continue;

    unsigned long parsed_drops = 0;
    std::istringstream ds(drops);
    ds >> parsed_drops;
    return static_cast<std::uint32_t>(parsed_drops);
  }
  return 0;
}

}  // namespace lob::net
