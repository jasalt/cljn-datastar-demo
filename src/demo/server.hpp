#pragma once
#include <httplib.h>
#include <gc/gc.h>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <iostream>
#include <mutex>
#include <unordered_map>

// Concurrency model (tag `blocking-httplib`)
//
// cpp-httplib 0.56 is thread-per-connection: a pool worker owns a socket from
// accept until close and blocks in reads, keep-alive waits and the chunked
// content-provider loop. It has no event loop and no way to hand a socket
// back, so this file works within that:
//
// - An open SSE response holds its worker. The worker waits on a condition
//   variable and drains the stream's queue; other threads only enqueue.
// - The pool is `threads` + `max_streams` workers, and streams beyond
//   `max_streams` get 503, so streams alone can't starve ordinary requests.
// - Known gap: idle keep-alive connections also hold a worker, for up to the
//   5 s keep-alive timeout. With `threads` + `max_streams` idle clients, the
//   next request waits up to that long (measured: 5.1 s with 5 workers).
// - A reverse proxy such as Caddy closes that gap: 20 idle clients behind it
//   added no delay, SSE was not buffered, and browsers can use HTTP/2. Open
//   streams still each hold a backend worker.
//
// Many concurrent streams need an event-driven server; jank only sees stream
// ids, so the queue design and the jank API carry over unchanged.

namespace demo_http {
using jank::runtime::object_ref;
using jank::runtime::make_box;

// Native std::function storage isn't scanned by BDWGC.
inline auto root(object_ref value) {
  auto p = new (GC_malloc_uncollectable(sizeof(object_ref))) object_ref(value);
  return std::shared_ptr<object_ref>(p, [](object_ref *v) {
    v->~object_ref();
    GC_free(v);
  });
}

struct worker_scope {
  bool registered = false;
  worker_scope() {
    if (GC_thread_is_registered()) return;
    GC_stack_base base{};
    if (GC_get_stack_base(&base) != GC_SUCCESS || GC_register_my_thread(&base) != GC_SUCCESS)
      throw std::runtime_error("cannot register httplib worker");
    registered = true;
  }
  ~worker_scope() { if (registered) GC_unregister_my_thread(); }
};

// The handler runs synchronously; these point at the active httplib response.
inline thread_local httplib::Response *response = nullptr;
inline void status(int n) { response->status = n; }
inline void header(std::string key, std::string value) { response->set_header(key, value); }
inline void body(std::string text) { response->body = std::move(text); }

inline volatile std::sig_atomic_t stopping = 0;

// Errors go to stderr. The response never leaks details to the client.
inline void log_error(httplib::Request const &req, char const *phase) {
  std::string what = "unknown error";
  try { throw; }
  // ClojureNative errors are formatted by demo.http before reaching here.
  catch (jank::runtime::object_ref const &e) { what = jank::runtime::to_string(e); }
  catch (std::exception const &e) { what = e.what(); }
  catch (...) {}
  std::cerr << "[demo.http] " << phase << " failed for " << req.method << ' ' << req.target
            << ": " << what << std::endl;
}

// One open SSE response. The httplib worker that owns it writes directly;
// any other thread appends to `queue`, which the owner drains. jank code only
// ever sees the integer id, so no GC object refers to native state.
struct stream_state {
  std::mutex m;
  std::condition_variable cv;
  std::deque<std::string> queue;
  size_t queued_bytes = 0;
  bool closed = false;
  bool failed = false; // client gone or write failed: abort instead of ending cleanly
  std::thread::id owner = std::this_thread::get_id();
  httplib::DataSink *sink;
  explicit stream_state(httplib::DataSink &out) : sink(&out) {}
};

// Only the owner calls this, so writes stay ordered without holding m during
// a slow socket write.
inline bool drain(stream_state &s) {
  for (;;) {
    std::string bytes;
    {
      std::lock_guard lock(s.m);
      if (s.failed) return false;
      if (s.queue.empty()) return true;
      bytes = std::move(s.queue.front());
      s.queue.pop_front();
      s.queued_bytes -= bytes.size();
    }
    if (!s.sink->is_writable() || !s.sink->write(bytes.data(), bytes.size())) {
      std::lock_guard lock(s.m);
      s.closed = s.failed = true;
      s.queue.clear();
      s.queued_bytes = 0;
      return false;
    }
  }
}

inline std::mutex streams_mutex;
inline std::unordered_map<std::int64_t, std::shared_ptr<stream_state>> streams;
inline std::int64_t next_stream_id = 0;
inline size_t max_queued_bytes = 1 << 20;
// Streams hold a worker for their whole life. Capping them below the pool size
// keeps `threads` workers free for ordinary requests.
inline std::atomic<int> active_streams{0};
inline int max_streams = 32;

inline std::shared_ptr<stream_state> find_stream(std::int64_t id) {
  std::lock_guard lock(streams_mutex);
  auto it = streams.find(id);
  return it == streams.end() ? nullptr : it->second;
}

// False once the stream is closed, the client is gone, the server is
// stopping (within 200 ms) or a slow client has more than max_queued_bytes pending (which
// also closes it). From other threads, true means queued, not delivered.
inline bool send(std::int64_t id, std::string bytes) {
  auto s = find_stream(id);
  if (!s) return false;
  {
    std::lock_guard lock(s->m);
    if (s->closed || stopping) return false;
    if (s->queued_bytes + bytes.size() > max_queued_bytes) {
      s->closed = s->failed = true;
      s->cv.notify_one();
      return false;
    }
    s->queued_bytes += bytes.size();
    s->queue.push_back(std::move(bytes));
    s->cv.notify_one();
  }
  return std::this_thread::get_id() != s->owner || drain(*s);
}

// Ends the response after already queued events. True if it was open.
inline bool close(std::int64_t id) {
  auto s = find_stream(id);
  if (!s) return false;
  std::lock_guard lock(s->m);
  bool was_open = !s->closed;
  s->closed = true;
  s->cv.notify_one();
  return was_open;
}

inline bool is_open(std::int64_t id) {
  auto s = find_stream(id);
  if (!s) return false;
  std::lock_guard lock(s->m);
  return !s->closed && !stopping;
}

// Runs on the httplib worker for the whole response: on-open, then deliver
// queued events until close-sse!, disconnect or failure, then on-close.
// `run` is the jank callback from demo.http: (run id true) opens, (run id false) closes.
inline bool run_stream(object_ref run, httplib::Request const &req, httplib::DataSink &out) {
  using namespace std::chrono_literals;
  auto s = std::make_shared<stream_state>(out);
  std::int64_t id;
  {
    std::lock_guard lock(streams_mutex);
    id = ++next_stream_id;
    streams.emplace(id, s);
  }
  auto fail = [&] {
    std::lock_guard lock(s->m);
    s->closed = s->failed = true;
    s->queue.clear();
    s->queued_bytes = 0;
  };
  try { run.call(make_box(id), make_box(true)); }
  catch (...) { log_error(req, "stream"); fail(); }
  for (;;) {
    if (!drain(*s)) break;
    std::unique_lock lock(s->m);
    if (s->failed || (s->closed && s->queue.empty())) break;
    if (stopping) { s->closed = s->failed = true; break; }
    bool woke = s->cv.wait_for(lock, 200ms, [&] { return s->closed || !s->queue.empty(); });
    lock.unlock();
    // An idle stream only learns about a disconnect by checking.
    if (!woke && !out.is_writable()) fail();
  }
  bool ok;
  {
    std::lock_guard lock(s->m);
    s->closed = true;
    ok = !s->failed;
  }
  {
    std::lock_guard lock(streams_mutex);
    streams.erase(id);
  }
  try { run.call(make_box(id), make_box(false)); }
  catch (...) { log_error(req, "on-close"); }
  if (ok) out.done();
  return ok;
}

// Ordered [name value] pairs; demo.http builds Ring-shaped maps from them.
template<class Pairs>
inline object_ref pairs(Pairs const &items) {
  object_ref result = jank::runtime::obj::persistent_vector::empty();
  for (auto const &[k, v] : items)
    result = jank::runtime::conj(result, jank::runtime::conj(
      jank::runtime::conj(jank::runtime::obj::persistent_vector::empty(), make_box(k)), make_box(v)));
  return result;
}

// Decodes all pairs, including repeats httplib's Params would drop.
inline object_ref decode_form(std::string const &text) {
  std::vector<std::pair<std::string, std::string>> items;
  httplib::detail::split(text.data(), text.data() + text.size(), '&', [&](char const *b, char const *e) {
    std::string key, val;
    httplib::detail::divide_query_pair(b, e, key, val);
    if (!key.empty())
      items.emplace_back(httplib::decode_query_component(key), httplib::decode_query_component(val));
  });
  return pairs(items);
}

inline void dispatch(object_ref handler, httplib::Request const &req, httplib::Response &res) {
  try {
    thread_local worker_scope worker;
    auto const q = req.target.find('?');
    response = &res;
    auto const query = q == std::string::npos ? std::string{} : req.target.substr(q + 1);
    auto const form = req.is_multipart_form_data() ||
      httplib::detail::extract_media_type(req.get_header_value("Content-Type")) != "application/x-www-form-urlencoded"
      ? object_ref{ jank::runtime::jank_nil } : decode_form(req.body);
    // Fixed-arity jank fns take at most 7 args, so the request line is one vector.
    auto const line = jank::runtime::conj(jank::runtime::conj(jank::runtime::conj(
      jank::runtime::obj::persistent_vector::empty(), make_box(req.method)),
      make_box(req.path)), make_box(req.version));
    auto producer = handler.call(line, make_box(query), decode_form(query), form,
                                 pairs(req.headers), make_box(req.body));
    response = nullptr;
    if (producer.is_nil()) return;
    auto type = res.get_header_value("Content-Type");
    res.headers.erase("Content-Type");
    if (++active_streams > max_streams) {
      --active_streams;
      res.headers.clear();
      res.status = 503;
      res.set_header("Retry-After", "1");
      res.set_content("Too many open streams", "text/plain");
      return;
    }
    // The releaser also runs for HEAD, where the provider never does.
    res.set_chunked_content_provider(type,
      [run = root(producer), &req](size_t, httplib::DataSink &out) { return run_stream(*run, req, out); },
      [](bool) { --active_streams; });
  } catch (...) {
    response = nullptr;
    log_error(req, "handler");
    res.headers.clear();
    res.status = 500;
    res.set_content("Internal server error", "text/plain");
  }
}

inline void stop(int) { stopping = 1; }
inline bool serve(object_ref handler, int port, int threads, int streams_cap) {
  httplib::Server server;
  max_streams = streams_cap;
  server.new_task_queue = [=] {
    return new httplib::ThreadPool(threads, threads + streams_cap);
  };
  auto route = [f = root(handler)](auto const &req, auto &res) { dispatch(*f, req, res); };
  server.Get("/.*", route); // httplib also routes HEAD here and drops the body.
  server.Post("/.*", route);
  server.Put("/.*", route);
  server.Patch("/.*", route);
  server.Delete("/.*", route);
  server.Options("/.*", route);
  if (!server.bind_to_port("127.0.0.1", port)) return false;
  stopping = 0;
  auto prev_int = std::signal(SIGINT, stop);
  auto prev_term = std::signal(SIGTERM, stop);
  std::jthread monitor([&](std::stop_token token) {
    while (!token.stop_requested()) {
      if (stopping && server.is_running()) { server.stop(); break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  std::cout << "Listening at http://127.0.0.1:" << port << std::endl;
  bool ok = server.listen_after_bind();
  std::signal(SIGINT, prev_int);
  std::signal(SIGTERM, prev_term);
  return ok;
}
}
