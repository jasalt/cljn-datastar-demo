#include "native.hpp"
#include <boost/asio.hpp>
#include <boost/beast.hpp>

namespace probe {
namespace net = boost::asio;
namespace http = boost::beast::http;
using net::ip::tcp;

struct beast_server : listener {
  net::io_context io;
  tcp::acceptor acceptor;
  explicit beast_server(int port)
      : acceptor(io, {net::ip::address_v4::loopback(), static_cast<unsigned short>(port)}) {
    net::co_spawn(io, accept(), net::detached);
  }
  net::awaitable<void> accept() {
    for (;;) {
      auto socket = co_await acceptor.async_accept(net::use_awaitable);
      net::co_spawn(io, session(std::move(socket)), net::detached);
    }
  }
  net::awaitable<void> session(tcp::socket socket) {
    boost::beast::flat_buffer buffer;
    for (;;) {
      http::request<http::string_body> req;
      co_await http::async_read(socket, buffer, req, net::use_awaitable);
      reply result;
      handle(ctx, std::string(req.target()), result);
      http::response<http::empty_body> res;
      res.result(result.status);
      res.set(http::field::content_type, "text/event-stream");
      res.keep_alive(req.keep_alive());
      res.chunked(true);
      http::response_serializer<http::empty_body> header(res);
      co_await http::async_write_header(socket, header, net::use_awaitable);
      for (auto &s : result.chunks)
        co_await net::async_write(socket, http::make_chunk(net::buffer(s)), net::use_awaitable);
      co_await net::async_write(socket, http::make_chunk_last(), net::use_awaitable);
      if (!req.keep_alive()) co_return;
    }
  }
  void poll() override { io.run_for(std::chrono::milliseconds(10)); }
};
listener *listen(int port) {
  try { return new beast_server(port); }
  catch (std::exception const &) { return nullptr; }
}
}
