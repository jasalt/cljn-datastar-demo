#include "held.hpp"
#include <h2o.h>
#include <arpa/inet.h>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace probe {
// H2O's evloop runs on the jank future's thread. h2o_multithread_send_message is
// its thread-safe wakeup; h2o_send waits for the generator's proceed callback.
// Only a static libh2o-evloop.a is packaged, so this is a compiled adapter.
struct h2o_server : listener {
  struct handler : h2o_handler_t { h2o_server *self; };
  struct generator : h2o_generator_t {
    h2o_server *self;
    h2o_req_t *req;
    Stream s;
    std::string inflight;  // h2o_send borrows this until proceed or stop
    bool waiting = false;  // proceed was called and nothing has been sent since
  };
  h2o_globalconf_t config;
  h2o_context_t ctx;
  h2o_accept_ctx_t accept_ctx{};
  h2o_evloop_t *loop = nullptr;
  h2o_socket_t *socket = nullptr;
  h2o_multithread_queue_t *queue = nullptr;
  h2o_multithread_receiver_t receiver{};
  bool up = false;

  void send(generator *g, std::string bytes, bool final) {
    g->inflight = std::move(bytes);
    g->waiting = false;
    { std::lock_guard lock(g->s->m); g->s->held = g->inflight.size(); } // until proceed
    h2o_iovec_t buf = h2o_iovec_init(g->inflight.data(), g->inflight.size());
    auto state = final ? H2O_SEND_STATE_FINAL : H2O_SEND_STATE_IN_PROGRESS;
    auto s = g->s;
    auto *req = g->req;
    if (final) { s->aux = nullptr; ended(s); }
    auto *bufs = g->inflight.empty() ? nullptr : &buf;
    h2o_send(req, bufs, bufs ? 1 : 0, state);
    // After FINAL the generator frees itself; h2o_send has queued its bytes by now.
    if (final) delete g;
  }
  void drain(Stream const &s) {
    auto *g = static_cast<generator *>(s->aux);
    if (!g || !g->waiting) return;
    auto bytes = s->take(16384);
    bool final = bytes.empty() && s->finished();
    if (bytes.empty() && !final) return;
    send(g, std::move(bytes), final);
  }
  static void proceed(h2o_generator_t *self, h2o_req_t *) {
    auto *g = static_cast<generator *>(self);
    g->waiting = true;
    { std::lock_guard lock(g->s->m); g->s->held = 0; }
    g->self->drain(g->s);
  }
  static void stop(h2o_generator_t *self, h2o_req_t *) {
    auto *g = static_cast<generator *>(self);
    g->s->aux = nullptr;
    g->self->ended(g->s);
    delete g;
  }
  static int on_req(h2o_handler_t *h, h2o_req_t *req) {
    auto &self = *static_cast<handler *>(h)->self;
    reply r;
    auto s = self.dispatch(std::string(req->path_normalized.base, req->path_normalized.len), r);
    auto *g = new generator;
    g->proceed = proceed;
    g->stop = stop;
    g->self = &self;
    g->req = req;
    g->s = s;
    s->aux = g;
    req->res.status = r.status;
    req->res.content_length = SIZE_MAX; // chunked
    h2o_add_header(&req->pool, &req->res.headers, H2O_TOKEN_CONTENT_TYPE, nullptr,
                   H2O_STRLIT("text/event-stream"));
    h2o_start_response(req, g);
    auto bytes = s->take(16384);
    bool final = bytes.empty() && s->finished();
    self.send(g, std::move(bytes), final); // headers go out with the first send, even if empty
    return 0;
  }
  static void on_accept(h2o_socket_t *listener, const char *err) {
    if (err) return;
    auto &self = *static_cast<h2o_server *>(listener->data);
    while (auto *sock = h2o_evloop_socket_accept(listener)) h2o_accept(&self.accept_ctx, sock);
  }
  static void on_message(h2o_multithread_receiver_t *r, h2o_linklist_t *messages) {
    auto &self = *H2O_STRUCT_FROM_MEMBER(h2o_server, receiver, r);
    while (!h2o_linklist_is_empty(messages)) {
      auto *node = messages->next;
      h2o_linklist_unlink(node);
      delete reinterpret_cast<h2o_multithread_message_t *>(node);
    }
    for (auto &s : self.take_ready()) self.drain(s);
  }
  explicit h2o_server(int port) {
    // h2o writes with plain write(): a peer that left kills the process unless SIGPIPE
    // is ignored. That is process-wide state, which a library hosted in a REPL shouldn't own.
    signal(SIGPIPE, SIG_IGN);
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) || ::listen(fd, 1024)) {
      ::close(fd);
      return;
    }
    h2o_config_init(&config);
    auto *host = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
    auto *path = h2o_config_register_path(host, "/", 0);
    auto *h = static_cast<handler *>(h2o_create_handler(path, sizeof(handler)));
    h->on_req = on_req;
    h->self = this;
    loop = h2o_evloop_create();
    h2o_context_init(&ctx, loop, &config);
    accept_ctx.ctx = &ctx;
    accept_ctx.hosts = config.hosts;
    queue = h2o_multithread_create_queue(loop);
    h2o_multithread_register_receiver(queue, &receiver, on_message);
    socket = h2o_evloop_socket_create(loop, fd, H2O_SOCKET_FLAG_DONT_READ);
    socket->data = this;
    h2o_socket_read_start(socket, on_accept);
    up = true;
  }
  bool quiet() {
    auto &n = ctx._conns.num_conns;
    return n.idle + n.active + n.shutdown == 0;
  }
  void wake() override { h2o_multithread_send_message(&receiver, new h2o_multithread_message_t{}); }
  void poll() override { h2o_evloop_run(loop, 50); }
  ~h2o_server() override {
    if (!up) return;
    for (auto &s : all()) { std::lock_guard lock(s->m); s->closing = true; }
    for (auto &s : all()) if (auto *g = static_cast<generator *>(s->aux)) { g->waiting = true; drain(s); }
    // Final chunks flush on the next turns; only then do connections turn idle
    // and closable. Close what is idle each turn until nothing is left.
    h2o_context_request_shutdown(&ctx);
    for (int i = 0; i < 300 && !quiet(); ++i) {
      h2o_context_close_idle_connections(&ctx, SIZE_MAX, 0);
      h2o_evloop_run(loop, 10);
    }
    h2o_socket_close(socket);
    h2o_evloop_run(loop, 0);
    h2o_multithread_unregister_receiver(queue, &receiver);
    h2o_multithread_destroy_queue(queue);
    h2o_context_dispose(&ctx);
    h2o_config_dispose(&config);
    h2o_evloop_destroy(loop);
  }
};
listener *listen(int port) {
  auto *server = new h2o_server(port);
  if (server->up) return server;
  delete server;
  return nullptr;
}
}
