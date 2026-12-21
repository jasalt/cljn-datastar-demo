#include "native.hpp"
#include <restinio/core.hpp>

namespace probe {
struct rest_server : listener {
  restinio::http_server_t<> server;
  explicit rest_server(int port)
      : server(restinio::own_io_context(), [this, port](auto &settings) {
          settings.address("127.0.0.1").port(port).request_handler(
            [this](restinio::request_handle_t req) {
              reply result;
              handle(ctx, req->header().request_target(), result);
              auto response = req->create_response<restinio::chunked_output_t>(
                {restinio::http_status_code_t(result.status), ""});
              response.append_header("Content-Type", "text/event-stream");
              for (auto &s : result.chunks) response.append_chunk(std::move(s));
              return response.done();
            });
        }) { server.open_sync(); }
  void poll() override { server.io_context().run_for(std::chrono::milliseconds(10)); }
};
listener *listen(int port) {
  try { return new rest_server(port); }
  catch (std::exception const &) { return nullptr; }
}
}
