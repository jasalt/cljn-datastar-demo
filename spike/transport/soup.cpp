#include "held.hpp"
#include <libsoup/soup.h>

namespace probe {
// A private GMainContext is iterated by the jank future, so every callback runs
// on the loop thread. Workers queue the stream and g_main_context_wakeup().
// A stream with nothing to write pauses its message; new bytes unpause it.
struct soup_listener : listener {
  GMainContext *context = g_main_context_new();
  SoupServer *server = nullptr;

  // Loop thread: move queued bytes into the message body and resume writing.
  void drain(Stream const &s) {
    auto *msg = static_cast<SoupServerMessage *>(s->conn);
    if (!msg) return;
    auto *body = soup_server_message_get_response_body(msg);
    auto bytes = s->take();
    if (!bytes.empty())
      soup_message_body_append(body, SOUP_MEMORY_COPY, bytes.data(), bytes.size());
    if (s->finished()) soup_message_body_complete(body);
    if (std::exchange(s->parked, false)) soup_server_message_unpause(msg);
  }
  // Loop thread, once: the message finished or its client went away.
  void finish(Stream const &s) {
    auto *msg = static_cast<SoupServerMessage *>(s->conn);
    if (!msg) return;
    s->conn = nullptr;
    g_signal_handlers_disconnect_by_data(msg, s->aux);
    delete static_cast<std::pair<soup_listener *, Stream> *>(std::exchange(s->aux, nullptr));
    g_object_unref(msg);
    ended(s);
  }
  static void wrote_chunk(SoupServerMessage *, gpointer data) {
    auto &[self, s] = *static_cast<std::pair<soup_listener *, Stream> *>(data);
    if (s->queued_bytes() || s->finished()) { self->drain(s); return; }
    s->parked = true;
    soup_server_message_pause(static_cast<SoupServerMessage *>(s->conn));
  }
  static void gone(SoupServerMessage *, gpointer data) {
    auto [self, s] = *static_cast<std::pair<soup_listener *, Stream> *>(data);
    self->finish(s);
  }
  static void handle_request(SoupServer *, SoupServerMessage *msg, const char *path,
                             GHashTable *, gpointer data) {
    auto &self = *static_cast<soup_listener *>(data);
    reply r;
    auto s = self.dispatch(path, r);
    s->conn = g_object_ref(msg);
    soup_server_message_set_status(msg, r.status, nullptr);
    soup_message_headers_append(soup_server_message_get_response_headers(msg),
                                "Content-Type", "text/event-stream");
    soup_message_headers_set_encoding(soup_server_message_get_response_headers(msg),
                                      SOUP_ENCODING_CHUNKED);
    auto *ctx = new std::pair<soup_listener *, Stream>(&self, s);
    s->aux = ctx;
    g_signal_connect(msg, "wrote-chunk", G_CALLBACK(wrote_chunk), ctx);
    g_signal_connect(msg, "finished", G_CALLBACK(gone), ctx);
    g_signal_connect(msg, "disconnected", G_CALLBACK(gone), ctx);
    auto *body = soup_server_message_get_response_body(msg);
    soup_message_body_set_accumulate(body, FALSE);
    auto bytes = s->take();
    if (bytes.empty()) bytes = ":\n\n"; // chunked streams need a first chunk to start
    soup_message_body_append(body, SOUP_MEMORY_COPY, bytes.data(), bytes.size());
    if (s->finished()) soup_message_body_complete(body);
  }
  explicit soup_listener(int port) {
    g_main_context_push_thread_default(context); // soup_server_new binds to the default context
    server = soup_server_new("server-header", nullptr, nullptr);
    GError *error = nullptr;
    auto *addr = g_inet_socket_address_new_from_string("127.0.0.1", port);
    if (!soup_server_listen(server, addr, static_cast<SoupServerListenOptions>(0), &error)) {
      g_clear_error(&error);
      g_object_unref(server);
      server = nullptr;
    } else {
      soup_server_add_handler(server, nullptr, handle_request, this, nullptr);
    }
    g_object_unref(addr);
  }
  // Block for at most `ms`: one blocking iteration, bounded by a no-op timer.
  void spin(unsigned ms) {
    auto *timeout = g_timeout_source_new(ms);
    g_source_set_callback(timeout, [](gpointer) { return G_SOURCE_REMOVE; }, nullptr, nullptr);
    g_source_attach(timeout, context);
    g_main_context_iteration(context, TRUE);
    g_source_destroy(timeout);
    g_source_unref(timeout);
  }
  void wake() override { g_main_context_wakeup(context); }
  void poll() override {
    spin(50);
    while (g_main_context_iteration(context, FALSE)) {}
    for (auto &s : take_ready()) drain(s);
  }
  ~soup_listener() override {
    if (!server) { g_main_context_unref(context); return; }
    for (auto &s : all()) { std::lock_guard lock(s->m); s->closing = true; }
    for (auto &s : all()) drain(s);
    for (int i = 0; i < 20 && !all().empty(); ++i) {
      spin(10);
    }
    for (auto &s : all()) finish(s);
    soup_server_disconnect(server);
    while (g_main_context_iteration(context, FALSE)) {}
    g_object_unref(server);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
  }
};
listener *listen(int port) {
  auto *l = new soup_listener(port);
  if (l->server) return l;
  delete l;
  return nullptr;
}
}
