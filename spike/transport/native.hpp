#pragma once
#include <string>
#include <vector>

namespace probe {
struct reply { int status = 500; std::vector<std::string> chunks; };
struct listener {
  void *ctx{};
  void (*handle)(void *, std::string, reply &){};
  virtual void poll() = 0;
  virtual ~listener() = default;
};
listener *listen(int port);
inline void destroy(listener *server) { delete server; }

#ifndef BUILD_LISTENER
// Only the jank side sees runtime types. The shared object owns Asio.
inline void tick(listener *server, jank::runtime::object_ref f) {
  server->ctx = &f;
  server->handle = [](void *ctx, std::string uri, reply &out) {
    try {
      static_cast<jank::runtime::object_ref *>(ctx)->call(
        jank::runtime::make_box(uri),
        jank::runtime::make_box<jank::runtime::obj::opaque_box>(&out, "probe::reply*"));
    } catch (...) { out = {}; }
  };
  server->poll();
  server->ctx = nullptr;
}
inline void status(reply *r, int n) { r->status = n; }
inline void append(reply *r, std::string chunk) { r->chunks.push_back(std::move(chunk)); }
#endif
}
