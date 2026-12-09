#include "source/common/coroutine/http_client.h"

namespace Envoy {
namespace Http {
namespace Coro {

class StreamState : public AsyncClient::StreamCallbacks {
public:
  ~StreamState() override;
  // TODO
};

} // namespace Coro
} // namespace Http
} // namespace Envoy
