#pragma once

#include <nlohmann/json.hpp>
#include <sdbusplus/async/context.hpp>
#include <sdbusplus/async/task.hpp>
#include <sdbusplus/varlink/codec.hpp>
#include <sdbusplus/varlink/connection.hpp>
#include <sdbusplus/varlink/protocol.hpp>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sdbusplus::varlink
{

/** Handle used to reply to a method call.
 *
 *  A reply handle may outlive the method call when the call was made with
 *  'more' (ex. a Watch method), in which case further replies are sent with
 *  `continues` until a final reply or error is sent, or the client goes
 *  away.
 */
class reply
{
  public:
    reply(std::shared_ptr<connection> conn, const call& c) :
        conn(std::move(conn)), more_(c.more), oneway_(c.oneway)
    {}

    /** Send a reply.
     *
     *  @param[in] parameters - The reply parameters (a JSON object).
     *  @param[in] fds - File descriptors referenced by the parameters.
     *  @param[in] continues - True if further replies will follow; only
     *                         valid if the call was made with 'more'.
     */
    void send(nlohmann::json parameters, encode_context fds = {},
              bool continues = false);

    /** Send an error reply; this completes the call. */
    void send_error(const error& e);

    /** True if the call was made with 'more'. */
    bool more() const noexcept
    {
        return more_;
    }

    /** True if the call was made with 'oneway'. */
    bool oneway() const noexcept
    {
        return oneway_;
    }

    /** True once a final reply has been sent or the client disconnected. */
    bool done() const noexcept;

  private:
    std::weak_ptr<connection> conn;
    bool more_ = false;
    bool oneway_ = false;
    bool done_ = false;
};

/** An object registered with the service for an interface.
 *
 *  Implemented by the sdbus++-generated Varlink adaptors.
 */
class object
{
  public:
    virtual ~object() = default;

    /** Handle a method call.
     *
     *  @param[in] c - The call (the object has already been resolved).
     *  @param[in] msg - The received message (holding any fds).
     *  @param[in] r - The reply handle.
     *
     *  Exceptions are converted into error replies:
     *    - varlink::error is sent as is.
     *    - invalid_parameter becomes org.varlink.service.InvalidParameter.
     *    - Anything else becomes <interface>.Failed.
     */
    virtual auto handle(const call& c, const message& msg,
                        std::shared_ptr<reply> r) -> async::task<> = 0;
};

/** Information reported by org.varlink.service.GetInfo. */
struct service_info
{
    std::string vendor = "OpenBMC";
    std::string product{};
    std::string version{};
    std::string url = "https://github.com/openbmc";
};

/** A Varlink service listening on a unix socket.
 *
 *  Typical usage:
 *
 *      sdbusplus::async::context ctx;
 *      sdbusplus::varlink::service svc{ctx, "/run/my-service.varlink"};
 *      MyObject obj{ctx, "/xyz/openbmc_project/my/object"};
 *      sdbusplus::varlink::aserver::xyz::openbmc_project::my::Iface
 *          vobj{svc, obj, "/xyz/openbmc_project/my/object"};
 *      ctx.spawn(svc.run());
 *      ctx.run();
 *
 *  The service implements org.varlink.service and the generic
 *  `<interface>.ListObjects` method, resolves the `object_path` parameter
 *  of every call to a registered object and forwards the call to it.
 */
class service : private async::context_ref
{
  public:
    using info_t = service_info;

    /** Create a service listening at a unix socket path.
     *
     *  Abstract-namespace sockets are specified with a leading '@'.  Any
     *  existing (stale) socket at the path is removed.
     */
    service(async::context& ctx, const std::string& path, info_t info = {});

    /** Create a service using an already listening socket (ex. from
     *  systemd socket activation).  The service takes ownership of fd. */
    service(async::context& ctx, int listen_fd, info_t info = {});

    service(const service&) = delete;
    service& operator=(const service&) = delete;
    service(service&&) = delete;
    service& operator=(service&&) = delete;
    ~service();

    /** Accept and serve connections until stop() is called or the context
     *  is stopped.  Spawn this on the context. */
    auto run() -> async::task<>;

    /** Stop accepting connections and close existing ones. */
    void stop() noexcept;

    /** Register an object implementing an interface.
     *
     *  @param[in] interface - The Varlink interface name.
     *  @param[in] description - The Varlink IDL of the interface; must
     *                           remain valid for the life of the service.
     *  @param[in] path - The object path of the object.
     *  @param[in] obj - The object; must be unregistered before it is
     *                   destroyed.
     *
     *  @throws std::invalid_argument if the path is already registered for
     *          the interface.
     */
    void add_object(std::string_view interface, std::string_view description,
                    const std::string& path, object* obj);

    /** Unregister an object. */
    void remove_object(std::string_view interface, const std::string& path,
                       object* obj) noexcept;

    struct state;

  private:
    std::shared_ptr<state> s;
};

} // namespace sdbusplus::varlink
