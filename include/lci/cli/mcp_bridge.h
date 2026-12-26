#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <lci/server/client.h>

namespace lci {
namespace cli {

/// The MCP bridge's link to the index server.
///
/// The server does not live as long as an agent's session: it exits after
/// server.idle_timeout_sec without a request, a newer server evicts it past
/// server.max_instances, it exits over server.max_rss_mb, and `lci shutdown`
/// or an upgrade stops it. The bridge held one client for the whole session,
/// so from then on every tool call failed until the MCP client was restarted.
/// This link starts (or finds) a server again when a frame could not reach one.
///
/// Thread-safe: the bridge's two lanes share one link.
class BridgeLink {
  public:
    /// Returns a client for a server of this root, starting one if none runs.
    /// Returns nullptr and fills `error` when there is no server to talk to.
    using Reconnect = std::function<std::shared_ptr<Client>(std::string& error)>;

    BridgeLink(std::shared_ptr<Client> client, Reconnect reconnect);

    /// Client::mcp_dispatch, with its results. A frame no server received
    /// (Client::kMcpUnreachable) is sent once more after a reconnect. A frame
    /// lost after it was sent (Client::kMcpLost) is not: the server may have
    /// run it.
    int dispatch(const std::string& frame, std::string& response,
                 std::string& error);

    /// Sends a frame that nobody waits on. Never starts a server.
    void notify(const std::string& frame);

  private:
    /// The client a frame was sent with, and how many reconnects had ended
    /// by then.
    struct Seen {
        std::shared_ptr<Client> client;
        uint64_t attempts;
    };
    Seen current();
    std::shared_ptr<Client> replace(const Seen& failed, std::string& error);

    std::mutex reconnect_mu_;  // Held for a whole reconnect; taken first.
    std::string last_error_;   // Guarded by reconnect_mu_.
    std::mutex state_mu_;      // Guards the two members below.
    std::shared_ptr<Client> client_;
    uint64_t attempts_ = 0;
    Reconnect reconnect_;
};

}  // namespace cli
}  // namespace lci
