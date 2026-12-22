#pragma once
// What every held-stream spike shares. A transport subclasses `listener`, runs
// its own loop inside poll(), and implements wake(), which must be safe to call
// from any thread. Workers call push()/close(); only the loop touches sockets.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <vector>

namespace probe {
constexpr size_t limit = 1 << 20; // queued + transport-held bytes per stream

struct stream : std::enable_shared_from_this<stream> {
  int64_t id = 0;
  std::mutex m;
  std::string pending;
  size_t held = 0;               // handed to the transport, not yet written. Push-style
                                 // adapters (levent, soup, h2o) maintain it; MHD and lws
                                 // pull at most one block per writable socket, so it stays 0.
  bool closing = false, overflow = false, ended = false;
  bool queued = false;           // guarded by listener::m
  bool held_open = false;        // the handler asked to keep it open
  void *conn = nullptr;          // transport handle, loop thread only
  void *aux = nullptr;           // transport-owned, loop thread only
  bool parked = false;           // transport is waiting for data, loop thread only
  std::string take(size_t max = SIZE_MAX) {
    std::lock_guard lock(m);
    auto out = pending.substr(0, max);
    pending.erase(0, out.size());
    return out;
  }
  bool finished() { std::lock_guard lock(m); return closing && pending.empty(); }
  bool overflowed() { std::lock_guard lock(m); return overflow; }
  size_t queued_bytes() { std::lock_guard lock(m); return pending.size(); }
};
using Stream = std::shared_ptr<stream>;

struct reply {
  int status = 500;
  std::vector<std::string> chunks;
  bool hold = false;             // keep the response open after the handler returns
  int64_t id = 0;
  int closed = 0;                // streams ended so far, for the check harness
};

struct listener {
  void *ctx{};
  void (*handle)(void *, std::string, reply &){};
  std::atomic<int> closed_count{0};
  std::mutex m;
  std::unordered_map<int64_t, Stream> streams;
  std::vector<Stream> ready;
  int64_t next = 0;

  virtual void poll() = 0;       // run the loop for at most ~50 ms
  virtual void wake() {}         // any thread: make poll() return soon
  // Any thread: this stream has new bytes or is closing. Default: queue it and wake.
  virtual void kick(Stream const &s) {
    { std::lock_guard lock(m); if (!std::exchange(s->queued, true)) ready.push_back(s); }
    wake();
  }
  virtual ~listener() = default;

  // Loop thread: run the handler. Every response is a stream; a plain one is
  // already closing, so each transport has a single path to drain and finish.
  Stream dispatch(std::string uri, reply &r) {
    auto s = std::make_shared<stream>();
    { std::lock_guard lock(m); r.id = s->id = ++next; streams[s->id] = s; }
    r.closed = closed_count;
    handle(ctx, std::move(uri), r);
    {
      // on-open may already have started a producer: keep the handler's chunks first.
      std::string head;
      for (auto &c : r.chunks) head += c;
      std::lock_guard lock(s->m);
      s->pending.insert(0, head);
      s->held_open = r.hold;
      if (!r.hold) s->closing = true;
    }
    return s;
  }
  // Loop thread: the transport is done with this stream.
  void ended(Stream const &s) {
    {
      std::lock_guard lock(s->m);
      if (s->ended) return;
      s->ended = s->closing = true;
      s->conn = nullptr;
    }
    { std::lock_guard lock(m); streams.erase(s->id); }
    if (s->held_open) ++closed_count; // plain responses don't count
  }
  std::vector<Stream> take_ready() {
    std::lock_guard lock(m);
    for (auto &s : ready) s->queued = false;
    return std::exchange(ready, {});
  }
  std::vector<Stream> all() {
    std::lock_guard lock(m);
    std::vector<Stream> out;
    for (auto &[_, s] : streams) out.push_back(s);
    return out;
  }
  Stream find(int64_t id) {
    std::lock_guard lock(m);
    auto it = streams.find(id);
    return it == streams.end() ? nullptr : it->second;
  }
  bool push(int64_t id, std::string bytes) {
    auto s = find(id);
    if (!s) return false;
    bool ok;
    {
      std::lock_guard lock(s->m);
      if (s->closing) return false;
      ok = s->pending.size() + s->held + bytes.size() <= limit;
      if (ok) s->pending += bytes; else s->closing = s->overflow = true;
    }
    kick(s);
    return ok;
  }
  bool close(int64_t id) {
    auto s = find(id);
    if (!s) return false;
    bool was;
    { std::lock_guard lock(s->m); was = !std::exchange(s->closing, true); }
    kick(s);
    return was;
  }
};

listener *listen(int port);
inline void destroy(listener *server) { delete server; }

#ifndef BUILD_LISTENER
// Only the jank side sees runtime types.
inline void tick(listener *server, jank::runtime::object_ref f) {
  server->ctx = &f;
  server->handle = [](void *ctx, std::string uri, reply &out) {
    try {
      static_cast<jank::runtime::object_ref *>(ctx)->call(
        jank::runtime::make_box(uri),
        jank::runtime::make_box<jank::runtime::obj::opaque_box>(&out, "probe::reply*"));
    } catch (...) { out.status = 500; out.chunks.clear(); out.hold = false; }
  };
  server->poll();
  server->ctx = nullptr;
}
inline jank::runtime::object_ref box(listener *l) {
  return jank::runtime::make_box<jank::runtime::obj::opaque_box>(l, "probe::listener*");
}
inline void status(reply *r, int n) { r->status = n; }
inline void append(reply *r, std::string chunk) { r->chunks.push_back(std::move(chunk)); }
inline void hold(reply *r) { r->hold = true; }
inline int64_t stream_id(reply *r) { return r->id; }
inline int closed_of(reply *r) { return r->closed; }
inline bool push_to(listener *l, int64_t id, std::string bytes) { return l->push(id, std::move(bytes)); }
inline bool close_stream(listener *l, int64_t id) { return l->close(id); }
// steady_clock is CLOCK_MONOTONIC here, the clock Python's time.monotonic reads.
inline int64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif
}
