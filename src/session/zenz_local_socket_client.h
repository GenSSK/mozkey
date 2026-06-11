#ifndef MOZC_SESSION_ZENZ_LOCAL_SOCKET_CLIENT_H_
#define MOZC_SESSION_ZENZ_LOCAL_SOCKET_CLIENT_H_

#include "session/zenz_live_corrector.h"

namespace mozc {
namespace session {

// POSIX (macOS / Linux) ZenzClient. Talks to mozc_zenz_scorer over an AF_UNIX
// stream socket using the same on-wire framing as the Windows named-pipe
// client. On Windows this is a no-op stub (the named-pipe client is used
// instead).
class ZenzLocalSocketClient final : public ZenzClient {
 public:
  ZenzLocalSocketClient() = default;
  ~ZenzLocalSocketClient() override = default;

  bool IsAvailable() const override;
  ZenzLiveResponse Convert(const ZenzLiveRequest& request) override;
};

}  // namespace session
}  // namespace mozc

#endif  // MOZC_SESSION_ZENZ_LOCAL_SOCKET_CLIENT_H_
