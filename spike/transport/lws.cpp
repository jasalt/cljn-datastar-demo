#include "held.hpp"
#include <libwebsockets.h>
#include <cstring>

namespace probe {
// lws_cancel_service() is the documented thread-safe wakeup: it surfaces as
// LWS_CALLBACK_EVENT_WAIT_CANCELLED on the loop thread, which asks for a
// writable callback on each queued stream. Writes only happen in
// LWS_CALLBACK_HTTP_WRITEABLE.
struct lws_server : listener {
  lws_context *context = nullptr;
  struct session { Stream *s; }; // lws zero-fills per-session memory

  static void drop(session *ses) { delete std::exchange(ses->s, nullptr); }

  static int callback(lws *wsi, lws_callback_reasons reason, void *user, void *in, size_t) {
    auto *self = static_cast<lws_server *>(lws_context_user(lws_get_context(wsi)));
    auto *ses = static_cast<session *>(user);
    switch (reason) {
    case LWS_CALLBACK_HTTP: {
      reply r;
      auto s = self->dispatch(in ? static_cast<char const *>(in) : "", r);
      s->conn = wsi;
      ses->s = new Stream(s);
      unsigned char buf[LWS_PRE + 512], *p = buf + LWS_PRE, *end = buf + sizeof buf - 1;
      if (lws_add_http_common_headers(wsi, r.status, "text/event-stream",
                                      LWS_ILLEGAL_HTTP_CONTENT_LEN, &p, end) ||
          lws_finalize_write_http_header(wsi, buf + LWS_PRE, &p, end))
        return 1;
      lws_set_timeout(wsi, NO_PENDING_TIMEOUT, 0); // a held stream may be silent for hours
      lws_callback_on_writable(wsi);
      return 0;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE: {
      if (!ses->s) return 0;
      auto &s = *ses->s;
      if (lws_partial_buffered(wsi)) { lws_callback_on_writable(wsi); return 0; }
      auto bytes = s->take(16384);
      std::string frame(LWS_PRE, '\0');
      frame += bytes;
      bool last = bytes.empty() && s->finished();
      if (!bytes.empty() || last) {
        auto flag = last ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP;
        if (lws_write(wsi, reinterpret_cast<unsigned char *>(frame.data()) + LWS_PRE,
                      bytes.size(), flag) < 0)
          return -1;
      }
      if (last) {
        self->ended(s);
        drop(ses);
        return lws_http_transaction_completed(wsi) ? -1 : 0;
      }
      if (s->queued_bytes() || s->finished()) lws_callback_on_writable(wsi);
      return 0;
    }
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
      for (auto &s : self->take_ready())
        if (s->conn) lws_callback_on_writable(static_cast<lws *>(s->conn));
      return 0;
    case LWS_CALLBACK_CLOSED_HTTP:
      if (ses && ses->s) { self->ended(*ses->s); drop(ses); }
      return 0;
    default:
      return lws_callback_http_dummy(wsi, reason, user, in, 0);
    }
  }

  explicit lws_server(int port) {
    static lws_protocols protocols[] = {
      {"http", callback, sizeof(session), 0, 0, nullptr, 0},
      LWS_PROTOCOL_LIST_TERM};
    lws_set_log_level(0, nullptr);
    lws_context_creation_info info{};
    info.port = port;
    info.iface = "127.0.0.1";
    info.protocols = protocols;
    info.user = this;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;
    context = lws_create_context(&info);
  }
  void wake() override { lws_cancel_service(context); }
  void poll() override { lws_service(context, 50); }
  ~lws_server() override {
    // Close every held stream through the writable callback so each gets its
    // final chunk, then let lws tear the sockets down.
    for (auto &s : all()) { std::lock_guard lock(s->m); s->closing = true; }
    for (auto &s : all()) if (s->conn) lws_callback_on_writable(static_cast<lws *>(s->conn));
    for (int i = 0; i < 20 && !all().empty(); ++i) lws_service(context, 10);
    lws_context_destroy(context);
  }
};
listener *listen(int port) {
  auto *server = new lws_server(port);
  if (server->context) return server;
  delete server;
  return nullptr;
}
}
