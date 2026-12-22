#pragma once
#include <event2/event.h>
#include <event2/http.h>
#include <event2/http_struct.h>
#include <event2/keyvalq_struct.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <gc/gc.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <atomic>
#include <csignal>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace demo_http {
using jank::runtime::object_ref;
using jank::runtime::make_box;
using Fields = std::vector<std::pair<std::string,std::string>>;
using Root = std::shared_ptr<object_ref>;

// Shared limits; demo.http reads the request limits when it configures evhttp.
constexpr size_t max_body = 1 << 20;        // request body bytes
constexpr size_t max_headers = 64 << 10;    // request header bytes
constexpr size_t max_pending = 1 << 20;     // queued + transport-buffered bytes per stream
constexpr size_t max_queued = 1024;         // worker jobs and unadmitted requests before 503
constexpr auto turn = std::chrono::milliseconds(10);  // loop turn while shutting down
constexpr auto check = std::chrono::milliseconds(50); // how often the loop asks (running)
constexpr auto grace = std::chrono::seconds(5);       // shutdown wait for running handlers and callbacks

// Native queues aren't scanned by BDWGC. Keep callbacks rooted until the last job finishes.
inline Root root(object_ref value) {
  auto p = new (GC_malloc_uncollectable(sizeof(object_ref))) object_ref(value);
  return Root(p, [](object_ref *v) { v->~object_ref(); GC_free(v); });
}

// Shared with its workers, so a worker stuck in application code can be
// detached at shutdown and still find the pool when it returns. Jobs capture
// exchanges, never the server.
struct pool {
  std::mutex m;
  std::condition_variable cv, idle;
  std::deque<std::function<void()>> jobs;
  std::vector<std::thread> workers;
  int running = 0;
  bool stopping = false;
  void work() {
    GC_stack_base base{};
    bool registered = !GC_thread_is_registered();
    if (registered && (GC_get_stack_base(&base) != GC_SUCCESS ||
                       GC_register_my_thread(&base) != GC_SUCCESS)) {
      std::cerr << "Cannot register HTTP worker with BDWGC" << std::endl;
      std::terminate(); // Running jank on an unregistered stack is unsafe.
    }
    for (;;) {
      std::unique_lock lock(m);
      cv.wait(lock, [&]{ return stopping || !jobs.empty(); });
      if (jobs.empty()) break;
      auto job = std::move(jobs.front());
      jobs.pop_front();
      lock.unlock();
      job();
    }
    if (registered) GC_unregister_my_thread();
    std::lock_guard lock(m);
    --running;
    idle.notify_all();
  }
  bool full() {
    std::lock_guard lock(m);
    return jobs.size() >= max_queued;
  }
  void submit(std::function<void()> job) {
    std::lock_guard lock(m);
    jobs.push_back(std::move(job));
    cv.notify_one();
  }
  static std::shared_ptr<pool> start(int threads) {
    auto p = std::make_shared<pool>();
    p->running = threads;
    for (int i=0; i<threads; ++i) p->workers.emplace_back([p]{ p->work(); });
    return p;
  }
  // Run queued jobs, then join; detach workers still busy at the deadline.
  // Returns false if any were detached.
  bool join(std::chrono::steady_clock::time_point until) {
    std::unique_lock lock(m);
    stopping = true;
    cv.notify_all();
    bool done = idle.wait_until(lock, until, [&]{ return running == 0; });
    lock.unlock();
    for (auto &w : workers) done ? w.join() : w.detach();
    workers.clear();
    return done;
  }
};

inline object_ref pairs(Fields const &items) {
  object_ref result = jank::runtime::obj::persistent_vector::empty();
  for (auto const &[k, v] : items)
    result = jank::runtime::conj(result, jank::runtime::conj(
      jank::runtime::conj(jank::runtime::obj::persistent_vector::empty(), make_box(k)), make_box(v)));
  return result;
}
inline std::string decode(std::string text) {
  size_t len = 0;
  auto p = evhttp_uridecode(text.c_str(), 1, &len);
  if (!p) return {};
  std::string result(p, len);
  free(p);
  return result;
}
inline object_ref form(std::string const &text) {
  Fields fields;
  for (size_t i = 0; i < text.size();) {
    auto end = text.find('&', i);
    auto item = text.substr(i, end-i);
    auto eq = item.find('=');
    if (eq != 0 && !item.empty()) fields.emplace_back(decode(item.substr(0,eq)),
      eq == std::string::npos ? "" : decode(item.substr(eq+1)));
    if (end == std::string::npos) break;
    i = end+1;
  }
  return pairs(fields);
}

struct reply { int code = 200; Fields headers; std::string body; Root producer; };
inline void status(reply *r, int n) { r->code = n; }
inline void header(reply *r, std::string k, std::string v) { r->headers.emplace_back(k,v); }
inline void body(reply *r, std::string text) { r->body = std::move(text); }

// Workers never touch libevent. They queue an exchange and write an eventfd;
// the loop then advances only the exchanges that changed.
struct exchange;
struct wakeup {
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  std::mutex m;
  std::vector<std::shared_ptr<exchange>> ready;
  bool stopped = false;
  ~wakeup() { ::close(fd); }
  void push(std::shared_ptr<exchange> s) {
    {
      std::lock_guard lock(m);
      if (stopped) return;
      ready.push_back(std::move(s));
    }
    uint64_t one = 1;
    (void)!::write(fd, &one, sizeof one);
  }
  std::vector<std::shared_ptr<exchange>> take() {
    uint64_t n;
    (void)!::read(fd, &n, sizeof n);
    std::lock_guard lock(m);
    return std::exchange(ready, {});
  }
  // Entries own exchanges, which own this: once the loop is gone, keep none.
  void stop() {
    { std::lock_guard lock(m); stopped = true; }
    take();
  }
};

// Only the loop touches req. Handlers receive a copy of the input, never a socket.
struct exchange : std::enable_shared_from_this<exchange> {
  evhttp_request *req;
  std::string method, path, version, remote, query, input;
  Fields headers;
  bool urlencoded = false;
  reply result;
  std::atomic<bool> ready{false}, busy{false};
  int64_t id = 0;
  std::mutex m;
  std::string pending;
  size_t buffered = 0;
  Root timer;
  std::chrono::steady_clock::time_point due;
  bool closed = false, overflow = false;
  bool orphaned = false; // abandoned while busy: that worker runs on-close
  std::shared_ptr<wakeup> wake;
  std::atomic<bool> queued{false};
  event *alarm = nullptr; // loop-owned timer for `after`

  explicit exchange(evhttp_request *r) : req(r) {
    switch (r->type) {
      case EVHTTP_REQ_HEAD: method="HEAD"; break;
      case EVHTTP_REQ_POST: method="POST"; break;
      case EVHTTP_REQ_PUT: method="PUT"; break;
      case EVHTTP_REQ_PATCH: method="PATCH"; break;
      case EVHTTP_REQ_DELETE: method="DELETE"; break;
      case EVHTTP_REQ_OPTIONS: method="OPTIONS"; break;
      default: method="GET";
    }
    version = r->minor ? "HTTP/1.1" : "HTTP/1.0";
    char *peer = nullptr;
    ev_uint16_t peer_port = 0;
    evhttp_connection_get_peer(r->evcon,&peer,&peer_port);
    if (peer) remote = peer;
    auto uri = evhttp_request_get_evhttp_uri(r);
    // Ring's :uri is the raw request path; %2F must not become a separator.
    if (auto p = evhttp_uri_get_path(uri)) path = p;
    if (auto q = evhttp_uri_get_query(uri)) query = q;
    for (auto h = r->input_headers->tqh_first; h; h=h->next.tqe_next)
      headers.emplace_back(h->key,h->value);
    if (auto type = evhttp_find_header(r->input_headers,"Content-Type")) {
      std::string media(type);
      urlencoded = !strcasecmp(media.substr(0,media.find(';')).c_str(),"application/x-www-form-urlencoded");
    }
    input.resize(evbuffer_get_length(r->input_buffer));
    evbuffer_remove(r->input_buffer,input.data(),input.size());
  }
  // Ask the loop to advance this exchange; at most one queue entry at a time.
  void notify() {
    if (wake && !queued.exchange(true)) wake->push(shared_from_this());
  }
  void log(char const *phase) {
    std::string what = "unknown error";
    try { throw; }
    catch (object_ref const &e) { what = jank::runtime::to_string(e); }
    catch (jank::error_ref const &e) { what = e->message.c_str(); }
    catch (std::exception const &e) { what = e.what(); }
    catch (...) {}
    std::cerr << "[demo.http] " << phase << " failed for " << method << ' ' << path << ": " << what << std::endl;
  }
  void dispatch(Root handler) {
    try {
      object_ref line = jank::runtime::obj::persistent_vector::empty();
      for (auto &s : {method,path,version,remote}) line = jank::runtime::conj(line,make_box(s));
      auto producer = handler->call(line,make_box(query),form(query),
        urlencoded ? form(input) : object_ref{jank::runtime::jank_nil},pairs(headers),make_box(input),
        make_box<jank::runtime::obj::opaque_box>(&result,"demo_http::reply*"));
      if (!producer.is_nil() && method != "HEAD") result.producer = root(producer);
    } catch (...) {
      log("handler");
      result = {500, {{"Content-Type","text/plain"}}, "Internal server error", {}};
    }
    // Do not retain request payloads for the lifetime of idle streams.
    std::string{}.swap(input);
    std::string{}.swap(query);
    Fields{}.swap(headers);
    ready = true;
    notify();
  }
  void run(bool open) {
    try { result.producer->call(make_box(id),make_box(open)); }
    catch (...) {
      log(open ? "stream" : "on-close");
      std::lock_guard lock(m); closed = true;
    }
    done();
  }
  // A stream callback returned. Callbacks of one stream never overlap.
  void done() {
    bool close_now;
    {
      std::lock_guard lock(m);
      busy = false;
      close_now = std::exchange(orphaned,false);
    }
    if (close_now) run(false);
    else notify();
  }
};
using State = std::shared_ptr<exchange>;
inline std::mutex registry;
inline std::unordered_map<int64_t,State> streams;
inline int64_t next_id = 0;
inline State find_stream(int64_t id) {
  std::lock_guard lock(registry);
  auto it = streams.find(id);
  return it == streams.end() ? nullptr : it->second;
}
inline bool send(int64_t id, std::string bytes) {
  auto s = find_stream(id);
  if (!s) return false;
  bool ok;
  {
    std::lock_guard lock(s->m);
    if (s->closed) return false;
    ok = s->pending.size() + s->buffered + bytes.size() <= max_pending;
    if (ok) s->pending += bytes;
    else s->closed = s->overflow = true;
  }
  s->notify();
  return ok;
}
// A single stream-local continuation: no sleeping worker and no timer that
// outlives its stream. The loop submits it only after the previous job exits.
inline bool after(int64_t id, int ms, object_ref f) {
  auto s = find_stream(id);
  if (!s) return false;
  {
    std::lock_guard lock(s->m);
    if (s->closed || s->timer) return false;
    s->due = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    s->timer = root(f);
  }
  s->notify();
  return true;
}
inline bool close(int64_t id) {
  auto s = find_stream(id);
  if (!s) return false;
  bool was_open;
  { std::lock_guard lock(s->m); was_open = !std::exchange(s->closed,true); }
  s->notify();
  return was_open;
}

// A write to a reset peer raises SIGPIPE, which libevent doesn't suppress. Block
// it on the loop thread only, the sole writer, so a host REPL keeps its handlers.
struct sigpipe_block {
  sigset_t pipe, previous;
  sigpipe_block() {
    sigemptyset(&pipe);
    sigaddset(&pipe,SIGPIPE);
    pthread_sigmask(SIG_BLOCK,&pipe,&previous);
  }
  ~sigpipe_block() {
    if (sigismember(&previous,SIGPIPE)) return;
    timespec now{};
    while (sigtimedwait(&pipe,nullptr,&now) == SIGPIPE) {} // discard before unblocking
    pthread_sigmask(SIG_SETMASK,&previous,nullptr);
  }
};

struct server {
  Root handler;
  std::shared_ptr<pool> tasks;
  int limit, active = 0;
  std::shared_ptr<wakeup> wake = std::make_shared<wakeup>();
  std::unordered_map<exchange *,State> requests;
  server(object_ref f, int threads, int cap) : handler(root(f)), tasks(pool::start(threads)), limit(cap) {}
  // Late callbacks, even on detached workers, still notify; stop accepting those.
  // A callback still running after the grace period keeps its worker; let it go.
  ~server() {
    // Queued on-close jobs get at least a second after the grace period.
    if (!tasks->join(std::max(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(1))))
      std::cerr << "[demo.http] stopped with callbacks still running; their workers were detached" << std::endl;
    wake->stop();
  }
  static void accept(evhttp_request *r, void *ctx) {
    auto &self = *static_cast<server *>(ctx);
    // Shed new requests, never cleanup jobs for streams already admitted.
    if (self.tasks->full() || self.requests.size() >= size_t(self.limit)+max_queued) {
      evhttp_send_error(r,503,nullptr); return;
    }
    auto s = std::make_shared<exchange>(r);
    s->wake = self.wake;
    self.requests.emplace(s.get(),s);
    // On EOF libevent detaches unfinished requests; on explicit connection
    // free it still owns the request. Never retain a dangling request pointer.
    // Streaming responses keep reading for close detection, so this also
    // reports a client that leaves an idle stream.
    evhttp_connection_set_closecb(r->evcon, [](evhttp_connection *, void *arg) {
      auto s = static_cast<exchange *>(arg);
      if (!s->req->evcon) evhttp_request_free(s->req);
      s->req = nullptr;
      s->notify();
    }, s.get());
    self.tasks->submit([s,f=self.handler]{ s->dispatch(f); });
  }
  // Rearm a stream's alarm for its pending continuation.
  static void alarm(evutil_socket_t, short, void *arg) { static_cast<exchange *>(arg)->notify(); }
  void schedule(State const &s, event_base *base) {
    if (!s->alarm) s->alarm = evtimer_new(base,alarm,s.get());
    auto left = std::chrono::duration_cast<std::chrono::microseconds>(s->due - std::chrono::steady_clock::now());
    auto us = std::max<int64_t>(left.count(), 0);
    timeval tv{time_t(us / 1000000), suseconds_t(us % 1000000)};
    evtimer_add(s->alarm,&tv);
  }
  // Refresh the byte budget whenever libevent has flushed a stream's output.
  static void flushed(evhttp_connection *, void *arg) { static_cast<exchange *>(arg)->notify(); }
  bool advance(State const &s, event_base *base, bool stop) {
    auto r = s->req;
    if (!s->id) {
      if (!r) return true;
      // On stop, give running handlers a grace period to finish their reply.
      if (!s->ready) {
        if (!stop || std::chrono::steady_clock::now() < deadline) return false;
        evhttp_connection_free(r->evcon);
        return true;
      }
      auto &res = s->result;
      if (res.producer && (stop || active >= limit))
        res = {503, {{"Retry-After","1"}}, stop ? "Server stopping" : "Too many open streams", {}};
      for (auto &[k,v] : res.headers) evhttp_add_header(r->output_headers,k.c_str(),v.c_str());
      if (!res.producer) {
        evhttp_connection_set_closecb(r->evcon,nullptr,nullptr);
        if (s->method != "HEAD") evbuffer_add(r->output_buffer,res.body.data(),res.body.size());
        evhttp_send_reply(r,res.code,nullptr,nullptr);
        return true;
      }
      if (!r->minor) {
        // HTTP/1.0 has no chunks: only closing the connection can end a stream.
        // libevent decides from the request header, so override keep-alive there.
        while (!evhttp_remove_header(r->input_headers,"Connection")) {}
        evhttp_add_header(r->input_headers,"Connection","close");
      }
      evhttp_send_reply_start(r,res.code,nullptr);
      s->buffered = evbuffer_get_length(bufferevent_get_output(evhttp_connection_get_bufferevent(r->evcon)));
      { std::lock_guard lock(registry); streams[s->id = ++next_id] = s; }
      ++active;
      s->busy = true;
      tasks->submit([s]{ s->run(true); });
      return false;
    }
    std::unique_lock lock(s->m);
    if (stop || !r) s->closed = true;
    if (r && s->overflow) {
      evhttp_connection_set_closecb(r->evcon,nullptr,nullptr);
      s->req = nullptr;
      evhttp_connection_free(r->evcon);
      s->closed = true;
    } else if (r) {
      if (!s->pending.empty()) {
        evbuffer_add(r->output_buffer,s->pending.data(),s->pending.size());
        evhttp_send_reply_chunk_with_cb(r,r->output_buffer,flushed,s.get());
        s->pending.clear();
      }
      s->buffered = evbuffer_get_length(bufferevent_get_output(evhttp_connection_get_bufferevent(r->evcon)));
      if (s->closed) {
        evhttp_connection_set_closecb(r->evcon,nullptr,nullptr);
        s->req = nullptr;
        evhttp_send_reply_end(r);
      }
    }
    if (!s->closed && !s->busy && s->timer) {
      if (std::chrono::steady_clock::now() < s->due) schedule(s,base);
      else {
        s->busy = true;
        tasks->submit([s,f=std::move(s->timer)] {
          bool cancelled; // closed while this job was queued
          { std::lock_guard lock(s->m); cancelled = s->closed; }
          try { if (!cancelled) f->call(); }
          catch (...) {
            s->log("timer");
            std::lock_guard lock(s->m);
            s->closed = true;
          }
          s->done();
        });
      }
    }
    // A callback that outlives the grace period would hold stop forever: abandon it.
    if (!s->closed || (s->busy && !(stop && std::chrono::steady_clock::now() >= deadline))) return false;
    bool deferred = s->orphaned = s->busy;
    lock.unlock();
    { std::lock_guard guard(registry); streams.erase(s->id); }
    --active;
    if (!deferred) tasks->submit([s]{ s->run(false); });
    return true;
  }
  void finish(State const &s) {
    if (s->alarm) { event_free(s->alarm); s->alarm = nullptr; }
    requests.erase(s.get());
  }
  // Advance only exchanges that a worker, timer or socket callback marked.
  static void woken(evutil_socket_t, short, void *arg) {
    auto &self = *static_cast<server *>(arg);
    for (auto &s : self.wake->take()) {
      s->queued = false;
      if (self.requests.contains(s.get()) && self.advance(s,self.base,self.halting)) self.finish(s);
    }
  }
  event_base *base = nullptr;
  bool halting = false;
  std::chrono::steady_clock::time_point deadline;
  void dispatch_for(std::chrono::milliseconds ms) {
    timeval timeout{0,int(std::chrono::microseconds(ms).count())};
    event_base_loopexit(base,&timeout);
    event_base_dispatch(base);
  }
  void serve(evhttp *http, event_base *ev, object_ref running) {
    sigpipe_block blocked;
    base = ev;
    auto notice = event_new(base,wake->fd,EV_READ|EV_PERSIST,woken,this);
    event_add(notice,nullptr);
    evhttp_set_gencb(http,accept,this);
    // Work is event-driven; the timeout only bounds how long (running) goes unchecked.
    while (jank::runtime::truthy(running.call())) dispatch_for(check);
    evhttp_set_gencb(http,nullptr,nullptr);
    halting = true;
    deadline = std::chrono::steady_clock::now() + grace;
    // Shutdown is rare: sweep every exchange each turn until all are done.
    do {
      std::vector<State> all;
      for (auto &[_,s] : requests) all.push_back(s);
      for (auto &s : all) if (advance(s,base,true)) finish(s);
      dispatch_for(turn);
    } while (!requests.empty());
    dispatch_for(turn); // flush final chunk terminators before freeing sockets
    event_free(notice);
  }
};
inline volatile std::sig_atomic_t stopping = 0;
inline void stop(int) { stopping = 1; }
inline bool running() { return !stopping; }
inline void serve(evhttp *http, event_base *base, object_ref handler, int threads, int cap,
                  object_ref running, bool cli) {
  server instance(handler,threads,cap);
  auto prev_int = SIG_DFL, prev_term = SIG_DFL;
  if (cli) {
    stopping = 0;
    prev_int = std::signal(SIGINT,stop);
    prev_term = std::signal(SIGTERM,stop);
  }
  instance.serve(http,base,running);
  if (cli) { std::signal(SIGINT,prev_int); std::signal(SIGTERM,prev_term); }
}
}
