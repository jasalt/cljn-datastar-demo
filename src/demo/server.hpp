#pragma once
#include <httplib.h>
#include <gc/gc.h>
#include <csignal>
#include <iostream>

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

// A handler and its producer run synchronously. No borrowed pointers cross
// the language boundary, and only the active callback can write.
inline thread_local httplib::Response *response = nullptr;
inline thread_local httplib::DataSink *sink = nullptr;
inline void status(int n) { response->status = n; }
inline void header(std::string key, std::string value) { response->set_header(key, value); }
inline void body(std::string text) { response->body = std::move(text); }
inline bool emit(std::string bytes) {
  return sink && sink->is_writable() && sink->write(bytes.data(), bytes.size());
}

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

template<class Pairs>
inline object_ref fields(Pairs const &pairs) {
  object_ref result = jank::runtime::obj::persistent_hash_map::empty();
  for (auto const &[k, v] : pairs)
    result = jank::runtime::assoc(result, make_box(k), make_box(v));
  return result;
}

inline void dispatch(object_ref handler, httplib::Request const &req, httplib::Response &res) {
  try {
    thread_local worker_scope worker;
    auto const q = req.target.find('?');
    response = &res;
    auto producer = handler.call(make_box(req.method), make_box(req.path), make_box(req.version),
                                 make_box(q == std::string::npos ? "" : req.target.substr(q + 1)),
                                 fields(req.params), fields(req.headers), make_box(req.body));
    response = nullptr;
    if (producer.is_nil()) return;
    auto type = res.get_header_value("Content-Type");
    res.headers.erase("Content-Type");
    res.set_chunked_content_provider(type,
      [run = root(producer), &req](size_t, httplib::DataSink &out) {
        try {
          sink = &out;
          auto result = run->call();
          sink = nullptr;
          if (!jank::runtime::truthy(result)) return false;
          out.done();
          return true;
        } catch (...) {
          sink = nullptr;
          log_error(req, "stream");
          return false;
        }
      });
  } catch (...) {
    response = nullptr;
    log_error(req, "handler");
    res.headers.clear();
    res.status = 500;
    res.set_content("Internal server error", "text/plain");
  }
}

inline volatile std::sig_atomic_t stopping = 0;
inline void stop(int) { stopping = 1; }
inline bool serve(object_ref handler, int port) {
  httplib::Server server;
  server.new_task_queue = [] { return new httplib::ThreadPool(8); };
  auto route = [f = root(handler)](auto const &req, auto &res) { dispatch(*f, req, res); };
  server.Get("/.*", route);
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
