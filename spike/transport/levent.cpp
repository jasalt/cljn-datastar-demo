#include "held.hpp"
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/http.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace probe {
// The demo's design in miniature: workers queue the stream and write an eventfd;
// libevent's close callback reports a client that leaves.
struct event_server : listener {
  event_base *base = event_base_new();
  evhttp *http = evhttp_new(base);
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  event *notice = nullptr;
  bool bound = false;
  std::unordered_map<evhttp_connection *, Stream> conns;
  static void request(evhttp_request *req, void *ctx) {
    auto &self = *static_cast<event_server *>(ctx);
    reply r;
    auto s = self.dispatch(evhttp_request_get_uri(req), r);
    s->conn = req;
    evhttp_add_header(evhttp_request_get_output_headers(req), "Content-Type", "text/event-stream");
    evhttp_send_reply_start(req, r.status, nullptr);
    auto *c = evhttp_request_get_connection(req);
    self.conns[c] = s;
    evhttp_connection_set_closecb(c, [](evhttp_connection *c, void *arg) {
      auto &self = *static_cast<event_server *>(arg);
      auto it = self.conns.find(c);
      if (it == self.conns.end()) return;
      auto s = it->second;
      self.conns.erase(it);
      // libevent detaches an unfinished request on EOF, or still owns it on a local free.
      auto *req = static_cast<evhttp_request *>(s->conn);
      if (req && !evhttp_request_get_connection(req)) evhttp_request_free(req);
      self.ended(s);
    }, &self);
    self.drain(s);
  }
  void drain(Stream const &s) {
    auto *req = static_cast<evhttp_request *>(s->conn);
    if (!req) return;
    auto bytes = s->take();
    if (!bytes.empty()) {
      auto *out = evbuffer_new();
      evbuffer_add(out, bytes.data(), bytes.size());
      evhttp_send_reply_chunk_with_cb(req, out, flushed, s.get());
      evbuffer_free(out);
    }
    // push() counts what libevent still holds against the stream's budget.
    auto *c = evhttp_request_get_connection(req);
    auto held = evbuffer_get_length(bufferevent_get_output(evhttp_connection_get_bufferevent(c)));
    { std::lock_guard lock(s->m); s->held = held; }
    if (s->finished()) {
      evhttp_connection_set_closecb(c, nullptr, nullptr);
      conns.erase(c);
      s->conn = nullptr;
      evhttp_send_reply_end(req);
      ended(s);
    }
  }
  // libevent drained the connection's output buffer. The pointer stays valid:
  // send_reply_end replaces this callback, and a close frees the connection.
  static void flushed(evhttp_connection *, void *arg) {
    auto *s = static_cast<stream *>(arg);
    std::lock_guard lock(s->m);
    s->held = 0;
  }
  static void woken(evutil_socket_t, short, void *arg) {
    auto &self = *static_cast<event_server *>(arg);
    uint64_t n;
    (void)!::read(self.fd, &n, sizeof n);
    for (auto &s : self.take_ready()) self.drain(s);
  }
  explicit event_server(int port) {
    bound = evhttp_bind_socket(http, "127.0.0.1", port) == 0;
    evhttp_set_gencb(http, request, this);
    notice = event_new(base, fd, EV_READ | EV_PERSIST, woken, this);
    event_add(notice, nullptr);
  }
  void wake() override { uint64_t one = 1; (void)!::write(fd, &one, sizeof one); }
  void poll() override {
    timeval timeout{0, 50000};
    event_base_loopexit(base, &timeout);
    event_base_dispatch(base);
  }
  ~event_server() override {
    for (auto &s : all()) { std::lock_guard lock(s->m); s->closing = true; }
    for (auto &s : all()) drain(s);
    timeval timeout{0, 20000};
    event_base_loopexit(base, &timeout);
    event_base_dispatch(base);
    event_free(notice);
    evhttp_free(http);
    event_base_free(base);
    ::close(fd);
  }
};
listener *listen(int port) {
  auto *server = new event_server(port);
  if (server->bound) return server;
  delete server;
  return nullptr;
}
}
