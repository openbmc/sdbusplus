#pragma once

#include <nlohmann/json.hpp>
#include <sdbusplus/async/context.hpp>
#include <sdbusplus/async/mutex.hpp>
#include <sdbusplus/async/task.hpp>
#include <sdbusplus/varlink/codec.hpp>
#include <sdbusplus/varlink/connection.hpp>
#include <sdbusplus/varlink/protocol.hpp>

#include <functional>
#include <memory>
#include <string>

namespace sdbusplus::varlink
{

/** A connection to a Varlink service.
 *
 *  Varlink processes the calls on a connection in order, so calls made via
 *  a client are serialized; use separate clients for concurrent calls (and
 *  for streaming calls, which occupy the connection until they complete).
 */
class client_connection
{
  public:
    /** Connect to the service listening at a unix socket path. */
    client_connection(async::context& ctx, const std::string& path) :
        client_connection(connection::connect(ctx, path))
    {}

    explicit client_connection(std::shared_ptr<connection> conn) :
        conn(std::move(conn)), mtx(std::make_unique<async::mutex>(
                                   "sdbusplus::varlink::client_connection"))
    {}

    client_connection(client_connection&&) = default;
    client_connection& operator=(client_connection&&) = default;

    /** Call a method and wait for its reply.
     *
     *  @return The reply message (parameters and received fds).
     *  @throws error if the service replies with an error.
     */
    auto call(std::string method, nlohmann::json parameters,
              encode_context fds = {}) -> async::task<message>;

    /** Call a method with 'more', invoking a callback for each reply.
     *
     *  Completes once the final reply (one without 'continues') has been
     *  received and handled.  The callback may return false to stop
     *  receiving, which closes the connection.
     *
     *  @throws error if the service replies with an error.
     */
    auto call_more(std::string method, nlohmann::json parameters,
                   std::function<bool(message&&, bool continues)> callback,
                   encode_context fds = {}) -> async::task<>;

    /** Call a method without waiting for (or receiving) a reply. */
    void call_oneway(std::string method, nlohmann::json parameters,
                     encode_context fds = {});

    /** Call org.varlink.service.GetInfo. */
    auto get_info() -> async::task<nlohmann::json>;

    /** Call org.varlink.service.GetInterfaceDescription. */
    auto get_interface_description(std::string interface)
        -> async::task<std::string>;

    connection& get_connection() noexcept
    {
        return *conn;
    }

  private:
    /** Read a reply, throwing on error replies or disconnects. */
    auto read_reply(bool& continues) -> async::task<message>;

    std::shared_ptr<connection> conn;
    // Heap-allocated so the connection remains movable.
    std::unique_ptr<async::mutex> mtx;
};

} // namespace sdbusplus::varlink
