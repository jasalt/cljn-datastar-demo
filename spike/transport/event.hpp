#pragma once
#include <event2/event.h>
#include <event2/http.h>
#include <event2/buffer.h>

namespace probe {
// A C callback can't capture a jank closure. Keep it on the registered
// future's stack only while libevent can call back, never in the C heap.
inline void request(evhttp_request *req, void *ctx) noexcept {
  try {
    static_cast<jank::runtime::object_ref *>(ctx)->call(
      jank::runtime::make_box(std::string(evhttp_request_get_uri(req))),
      jank::runtime::make_box<jank::runtime::obj::opaque_box>(req, "evhttp_request*"));
  } catch (...) { evhttp_send_error(req, 500, nullptr); }
}
inline void tick(evhttp *http, event_base *base, jank::runtime::object_ref f) {
  evhttp_set_gencb(http, request, &f);
  timeval timeout{0, 10000};
  event_base_loopexit(base, &timeout);
  event_base_dispatch(base);
  evhttp_set_gencb(http, nullptr, nullptr);
}
}
