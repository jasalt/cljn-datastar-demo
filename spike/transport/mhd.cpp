#include "held.hpp"
#include <microhttpd.h>
#include <arpa/inet.h>
#include <cstring>

namespace probe {
// External polling: MHD_run_wait runs on the jank future's thread, so handlers
// need no foreign-thread registration. An empty stream suspends its connection
// and any thread resumes it; MHD's own pipe wakes the loop. MHD does not watch
// a suspended socket, so a client that leaves goes unnoticed until the resume.
struct mhd_server : listener {
  MHD_Daemon *daemon = nullptr;
  static void resume(Stream const &s) { // call with s->m held
    if (std::exchange(s->parked, false)) MHD_resume_connection(static_cast<MHD_Connection *>(s->conn));
  }
  static ssize_t read(void *cls, uint64_t, char *buf, size_t max) {
    auto &s = **static_cast<Stream *>(cls);
    std::lock_guard lock(s.m);
    if (!s.pending.empty()) {
      auto n = std::min(max, s.pending.size());
      std::memcpy(buf, s.pending.data(), n);
      s.pending.erase(0, n);
      return n;
    }
    if (s.closing) return MHD_CONTENT_READER_END_OF_STREAM;
    s.parked = true;
    MHD_suspend_connection(static_cast<MHD_Connection *>(s.conn));
    return 0;
  }
  static MHD_Result access(void *cls, MHD_Connection *c, const char *url, const char *,
                           const char *, const char *, size_t *, void **con_cls) {
    auto &self = *static_cast<mhd_server *>(cls);
    if (*con_cls) return MHD_YES;
    reply r;
    auto s = self.dispatch(url, r);
    s->conn = c;
    auto *keep = new Stream(s);
    *con_cls = keep;
    auto *res = MHD_create_response_from_callback(MHD_SIZE_UNKNOWN, 4096, read, keep, nullptr);
    MHD_add_response_header(res, "Content-Type", "text/event-stream");
    auto rc = MHD_queue_response(c, r.status, res);
    MHD_destroy_response(res);
    return rc;
  }
  static void completed(void *cls, MHD_Connection *, void **con_cls, MHD_RequestTerminationCode) {
    auto *keep = static_cast<Stream *>(*con_cls);
    if (!keep) return;
    static_cast<mhd_server *>(cls)->ended(*keep);
    delete keep;
    *con_cls = nullptr;
  }
  explicit mhd_server(int port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    daemon = MHD_start_daemon(MHD_USE_AUTO | MHD_ALLOW_SUSPEND_RESUME, 0, nullptr, nullptr,
                              access, this,
                              MHD_OPTION_SOCK_ADDR, &addr,
                              MHD_OPTION_NOTIFY_COMPLETED, completed, this,
                              MHD_OPTION_CONNECTION_LIMIT, 4096u,
                              MHD_OPTION_END);
  }
  void kick(Stream const &s) override {
    std::lock_guard lock(s->m);
    resume(s);
  }
  void poll() override { MHD_run_wait(daemon, 50); }
  ~mhd_server() override {
    // It is an API violation to stop with suspended connections: close and resume all.
    for (int i = 0; i < 200 && !all().empty(); ++i) {
      for (auto &s : all()) { std::lock_guard lock(s->m); s->closing = true; resume(s); }
      MHD_run_wait(daemon, 10);
    }
    MHD_stop_daemon(daemon);
  }
};
listener *listen(int port) {
  auto *server = new mhd_server(port);
  if (server->daemon) return server;
  delete server;
  return nullptr;
}
}
