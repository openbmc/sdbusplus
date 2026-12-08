<%
    from sdbusplus.varlink import cpp_string_literal_delimiter

    ns = interface.cppNamespace()
    cls = interface.classname
    dbus_t = f"::sdbusplus::common::{ns}::{cls}"

    def cpp_type(f):
        return f.element.cppTypeParam(interface.name, full=True)

    def has_fd(fields):
        return any("unix_fd" in cpp_type(f) for f in fields)

    idl = interface.varlink_idl(loader)
    delim = cpp_string_literal_delimiter(idl)
    mapped_errors = [e for e in vl.errors if e.dbus_name]
    get_m = vl.method_for("get")
    set_m = vl.method_for("set")
    watch_m = vl.method_for("watch")
    methods = [m for m in vl.methods if m.kind == "method"]
    signals = [m for m in vl.methods if m.kind == "signal"]
    property_names = ", ".join(f'"{p.name}"' for p in vl.properties)
%>\
#pragma once
#include <nlohmann/json.hpp>
#include <sdbusplus/async/server.hpp>
#include <sdbusplus/async/task.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/varlink/client.hpp>
#include <sdbusplus/varlink/codec.hpp>
#include <sdbusplus/varlink/protocol.hpp>
#include <sdbusplus/varlink/service.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

% for h in interface.cpp_includes():
#include <${h}>
% endfor
#include <${interface.headerFile("aserver")}>

/* Varlink bindings for ${interface.name}
 * (Varlink interface ${vl.name}).
 *
 *  - sdbusplus::varlink::common::${ns}::${cls}
 *      The interface name and IDL description.
 *  - sdbusplus::varlink::aserver::${ns}::${cls}
 *      Exposes an sdbusplus::aserver object via a sdbusplus::varlink::service.
 *  - sdbusplus::varlink::client::${ns}::${cls}
 *      Typed client for the interface.
 */

namespace sdbusplus::varlink::common::${ns}
{

struct ${cls}
{
    /** The Varlink interface name. */
    static constexpr auto interface = "${vl.name}";
    /** The D-Bus interface this interface was generated from. */
    static constexpr auto dbus_interface = "${interface.name}";
    /** The Varlink IDL of the interface. */
    static constexpr std::string_view description = R"${delim}(${idl})${delim}";

    /** Convert an sdbusplus exception into the Varlink error to reply with.
     */
    static ::sdbusplus::varlink::error map_error(
        const ::sdbusplus::exception::exception& e)
    {
% if mapped_errors:
        const std::string_view name = e.name();
% endif
% for err in mapped_errors:
        if (name == "${err.dbus_name}")
        {
            return ::sdbusplus::varlink::error(
                "${vl.name}.${err.name}", {{"message", e.description()}});
        }
% endfor
        return ::sdbusplus::varlink::error(
            "${vl.name}.Failed",
            {{"name", e.name()}, {"message", e.description()}});
    }
% if vl.properties:

    /** Decode the 'Properties' type. */
    static ${dbus_t}::properties_t decode_properties(
        const nlohmann::json& j, ::sdbusplus::varlink::decode_context& ctx)
    {
        if (!j.is_object())
        {
            throw ::sdbusplus::varlink::decode_error("expected object");
        }
        ${dbus_t}::properties_t p{};
    % for f in vl.properties:
        p.${f.element.snake_case} =
            ::sdbusplus::varlink::decode_field<${cpp_type(f)}>(
                j, "${f.name}", ctx);
    % endfor
        return p;
    }

    /** Encode the 'Properties' type. */
    static nlohmann::json encode_properties(
        const ${dbus_t}::properties_t& p,
        ::sdbusplus::varlink::encode_context& ctx)
    {
        auto j = nlohmann::json::object();
    % for f in vl.properties:
        j["${f.name}"] =
            ::sdbusplus::varlink::encode(p.${f.element.snake_case}, ctx);
    % endfor
        return j;
    }
% endif
};

} // namespace sdbusplus::varlink::common::${ns}

namespace sdbusplus::varlink::aserver::${ns}
{

/** Expose an sdbusplus::aserver object implementing ${interface.name}
 *  via a Varlink service.
 *
 *  Property reads and writes, method calls and signals are forwarded to
 *  (and from) the aserver object, so the object behaves the same over both
 *  D-Bus and Varlink:
 *
 *      MyObject obj{ctx, path};
 *      sdbusplus::varlink::aserver::${ns}::${cls} vobj{svc, obj, path};
 *
 *  (As a class member: `...::${cls}<MyObject> vobj;`.)
 *
 *  The adaptor must be destroyed before the service.  If the aserver object
 *  is destroyed first the adaptor unregisters itself.
 */
namespace details
{
// Find the aserver base (and the Instance type) of an object type.
template <typename I, typename S>
auto aserver_base(::sdbusplus::aserver::${ns}::details::${cls}<I, S>*)
    -> ::sdbusplus::aserver::${ns}::details::${cls}<I, S>;
template <typename I, typename S>
auto aserver_instance(::sdbusplus::aserver::${ns}::details::${cls}<I, S>*)
    -> I;
} // namespace details

template <typename AServerObject>
class ${cls} :
    public ::sdbusplus::varlink::object,
    private ${dbus_t}::observer
{
  public:
    /** The aserver interface class of the object. */
    using base_t =
        decltype(details::aserver_base(static_cast<AServerObject*>(nullptr)));
    /** The implementation (Instance) type of the aserver object. */
    using Instance =
        decltype(details::aserver_instance(static_cast<AServerObject*>(nullptr)));
    using common_t = ::sdbusplus::varlink::common::${ns}::${cls};
    using dbus_t = ${dbus_t};

    ${cls}(::sdbusplus::varlink::service& svc, AServerObject& obj, std::string path) :
        vl_svc(svc), vl_obj(&obj), vl_path(std::move(path))
    {
        svc.add_object(common_t::interface, common_t::description,
                       vl_path, this);
        vl_obj->add_observer(this);
    }

    ${cls}(::sdbusplus::varlink::service& svc, AServerObject& obj,
           const ::sdbusplus::object_path& path) :
        ${cls}(svc, obj, path.str)
    {}

    ${cls}(const ${cls}&) = delete;
    ${cls}& operator=(const ${cls}&) = delete;
    ${cls}(${cls}&&) = delete;
    ${cls}& operator=(${cls}&&) = delete;

    ~${cls}() override
    {
        detach();
    }

    auto handle(const ::sdbusplus::varlink::call& c,
                const ::sdbusplus::varlink::message& msg,
                std::shared_ptr<::sdbusplus::varlink::reply> r)
        -> ::sdbusplus::async::task<> override
    {
        if (vl_obj == nullptr)
        {
            throw no_such_object();
        }

        [[maybe_unused]] const auto member = c.member();
        try
        {
% if get_m:
            if (member == "${get_m.name}")
            {
                ::sdbusplus::varlink::encode_context ctx{};
                auto p = encode_properties(ctx);
                r->send({{"properties", std::move(p)}}, std::move(ctx));
                co_return;
            }
% endif
% if set_m:
            if (member == "${set_m.name}")
            {
                set_properties(c, msg);
                r->send(nlohmann::json::object());
                co_return;
            }
% endif
% if watch_m:
            if (member == "${watch_m.name}")
            {
                ::sdbusplus::varlink::encode_context ctx{};
                auto p = encode_properties(ctx);
                const bool more = r->more();
                r->send({{"properties", std::move(p)},
                         {"changed", std::vector<std::string>{${property_names}}}},
                        std::move(ctx), more);
                if (more)
                {
                    add_watcher(property_watchers, std::move(r));
                }
                co_return;
            }
% endif
% for m in signals:
            if (member == "${m.name}")
            {
                if (!r->more())
                {
                    throw ::sdbusplus::varlink::service_error::expected_more();
                }
                add_watcher(signal_watchers_${m.element.snake_case},
                            std::move(r));
                co_return;
            }
% endfor
% for m in methods:
            if (member == "${m.name}")
            {
                co_await method_${m.element.snake_case}(c, msg, std::move(r));
                co_return;
            }
% endfor
        }
        catch (const ::sdbusplus::exception::exception& e)
        {
            throw common_t::map_error(e);
        }

        throw ::sdbusplus::varlink::service_error::method_not_found(c.method);
    }

  private:
    using watchers_t = std::vector<std::shared_ptr<::sdbusplus::varlink::reply>>;

    ::sdbusplus::varlink::error no_such_object() const
    {
        return ::sdbusplus::varlink::error("${vl.name}.NoSuchObject",
                                           {{"object_path", vl_path}});
    }

    static void add_watcher(watchers_t& watchers,
                            std::shared_ptr<::sdbusplus::varlink::reply> r)
    {
        std::erase_if(watchers, [](const auto& w) { return w->done(); });
        watchers.push_back(std::move(r));
    }

    /** Unregister from the service and the aserver object. */
    void detach() noexcept
    {
        if (vl_obj == nullptr)
        {
            return;
        }
        vl_obj->remove_observer(this);
        vl_obj = nullptr;
        vl_svc.remove_object(common_t::interface, vl_path, this);

        // End any active streams.
        auto err = no_such_object();
% if watch_m:
        for (auto& w : property_watchers)
        {
            w->send_error(err);
        }
        property_watchers.clear();
% endif
% for m in signals:
        for (auto& w : signal_watchers_${m.element.snake_case})
        {
            w->send_error(err);
        }
        signal_watchers_${m.element.snake_case}.clear();
% endfor
    }

    // observer
    void removed() override
    {
        detach();
    }
% if vl.properties:

    /** Encode the current value of all properties (via the aserver
     *  getters, so overridden get_property calls are honored). */
    nlohmann::json encode_properties(::sdbusplus::varlink::encode_context& ctx)
    {
        auto j = nlohmann::json::object();
    % for f in vl.properties:
        if constexpr (requires(base_t& b) { b.${f.element.snake_case}(); })
        {
            j["${f.name}"] = ::sdbusplus::varlink::encode(
                vl_obj->${f.element.snake_case}(), ctx);
        }
    % endfor
        return j;
    }
% endif
% if watch_m:

    // observer
    void property_changed(std::string_view name) override
    {
        std::erase_if(property_watchers,
                      [](const auto& w) { return w->done(); });
        // Copy, since a send may fail and close a connection.
        auto watchers = property_watchers;
        for (auto& w : watchers)
        {
            ::sdbusplus::varlink::encode_context ctx{};
            auto p = encode_properties(ctx);
            w->send({{"properties", std::move(p)},
                     {"changed", std::vector<std::string>{std::string(name)}}},
                    std::move(ctx), true);
        }
    }

    watchers_t property_watchers{};
% endif
% if set_m:

    void set_properties(const ::sdbusplus::varlink::call& c,
                        const ::sdbusplus::varlink::message& msg)
    {
        auto dctx = msg.decode_ctx();

        // Decode and validate everything first so that an invalid request
        // leaves the object unchanged.
    % for f in vl.writable:
        auto v_${f.element.snake_case} =
            ::sdbusplus::varlink::decode_optional_field<${cpp_type(f)}>(
                c.parameters, "${f.name}", dctx);
    % endfor

    % for f in vl.writable:
<%
    tag = f"dbus_t::{f.element.snake_case}_t"
%>\
        constexpr bool settable_${f.element.snake_case} =
            !::sdbusplus::async::server::details::has_set_property_msg<
                ${tag}, Instance, ${cpp_type(f)}> ||
            ::sdbusplus::async::server::details::has_set_property_nomsg<
                ${tag}, Instance, ${cpp_type(f)}>;
        if (v_${f.element.snake_case} && !settable_${f.element.snake_case})
        {
            // The implementation requires the D-Bus message.
            throw ::sdbusplus::varlink::service_error::method_not_implemented(
                c.method);
        }
    % endfor

    % for f in vl.writable:
        if constexpr (settable_${f.element.snake_case})
        {
            if (v_${f.element.snake_case})
            {
                vl_obj->${f.element.snake_case}(
                    std::move(*v_${f.element.snake_case}));
            }
        }
    % endfor
    }
% endif
% for m in signals:
<%
    s = m.element
%>\

    // observer
    void signal_${s.snake_case}(\
${", ".join(f"const {cpp_type(f)}& {f.element.camelCase}" for f in m.outputs)}) override
    {
        auto& vl_watchers = signal_watchers_${s.snake_case};
        std::erase_if(vl_watchers, [](const auto& w) { return w->done(); });
        auto vl_copy = vl_watchers;
        for (auto& vl_w : vl_copy)
        {
            ::sdbusplus::varlink::encode_context vl_ctx{};
            auto vl_j = nlohmann::json::object();
    % for f in m.outputs:
            vl_j["${f.name}"] =
                ::sdbusplus::varlink::encode(${f.element.camelCase}, vl_ctx);
    % endfor
            vl_w->send(std::move(vl_j), std::move(vl_ctx), true);
        }
    }

    watchers_t signal_watchers_${s.snake_case}{};
% endfor
% for m in methods:
<%
    me = m.element
    params = [f for f in m.inputs if f.element is not None]
    rets = m.outputs
    tag = f"dbus_t::{me.snake_case}_t"
    ptypes = ", ".join(cpp_type(f) for f in params)
    pargs = ", ".join(f"std::move(p_{i})" for i in range(len(params)))
%>\

    auto method_${me.snake_case}(
        [[maybe_unused]] const ::sdbusplus::varlink::call& c,
        [[maybe_unused]] const ::sdbusplus::varlink::message& msg,
        std::shared_ptr<::sdbusplus::varlink::reply> r)
        -> ::sdbusplus::async::task<>
    {
        if constexpr (::sdbusplus::async::server::details::has_method_nomsg<
                          ${tag}, Instance${", " + ptypes if ptypes else ""}>)
        {
    % if params:
            auto dctx = msg.decode_ctx();
    % endif
    % for i, f in enumerate(params):
            auto p_${i} = ::sdbusplus::varlink::decode_field<${cpp_type(f)}>(
                c.parameters, "${f.name}", dctx);
    % endfor

            auto& self = static_cast<Instance&>(*vl_obj);
            using return_t = typename ${tag}::return_type;
            constexpr bool is_async = std::is_same_v<
                ::sdbusplus::async::task<return_t>,
                decltype(self.method_call(${tag}{}${", " + pargs if pargs else ""}))>;

    % if not rets:
            if constexpr (is_async)
            {
                co_await self.method_call(${tag}{}${", " + pargs if pargs else ""});
            }
            else
            {
                self.method_call(${tag}{}${", " + pargs if pargs else ""});
            }
            r->send(nlohmann::json::object());
    % else:
            auto result = co_await [&]() -> ::sdbusplus::async::task<return_t> {
                if constexpr (is_async)
                {
                    co_return co_await self.method_call(${tag}{}${", " + pargs if pargs else ""});
                }
                else
                {
                    co_return self.method_call(${tag}{}${", " + pargs if pargs else ""});
                }
            }();

            ::sdbusplus::varlink::encode_context ctx{};
            auto j = nlohmann::json::object();
        % if len(rets) == 1:
            j["${rets[0].name}"] = ::sdbusplus::varlink::encode(result, ctx);
        % else:
            % for i, f in enumerate(rets):
            j["${f.name}"] =
                ::sdbusplus::varlink::encode(std::get<${i}>(result), ctx);
            % endfor
        % endif
            r->send(std::move(j), std::move(ctx));
    % endif
        }
        else
        {
            throw ::sdbusplus::varlink::service_error::method_not_implemented(
                c.method);
        }
    }
% endfor

    ::sdbusplus::varlink::service& vl_svc;
    base_t* vl_obj;
    std::string vl_path;
};

} // namespace sdbusplus::varlink::aserver::${ns}

namespace sdbusplus::varlink::client::${ns}
{

/** Typed Varlink client for ${interface.name}.
 *
 *      sdbusplus::varlink::client_connection conn{ctx, "/run/my-service.varlink"};
 *      sdbusplus::varlink::client::${ns}::${cls} c{conn, path};
 *
 *  An empty path omits 'object_path' (valid when the service has a single
 *  object implementing the interface).  Any returned unix_fd is owned by
 *  the caller.
 */
class ${cls}
{
  public:
    using common_t = ::sdbusplus::varlink::common::${ns}::${cls};
    using dbus_t = ${dbus_t};

    explicit ${cls}(::sdbusplus::varlink::client_connection& conn, std::string path = {}) :
        vl_conn(conn), vl_path(std::move(path))
    {}

    ${cls}(::sdbusplus::varlink::client_connection& conn,
           const ::sdbusplus::object_path& path) :
        ${cls}(conn, path.str)
    {}

    /** List the paths of all objects implementing the interface. */
    auto list_objects() -> ::sdbusplus::async::task<std::vector<std::string>>
    {
        auto m = co_await vl_conn.call("${vl.name}.ListObjects",
                                    nlohmann::json::object());
        auto ctx = m.decode_ctx();
        co_return ::sdbusplus::varlink::decode_field<std::vector<std::string>>(
            m.json.at("parameters"), "paths", ctx);
    }
% if get_m:

    /** Get all properties. */
    auto properties() -> ::sdbusplus::async::task<dbus_t::properties_t>
    {
        auto m = co_await vl_conn.call("${vl.name}.${get_m.name}", vl_params());
        auto ctx = m.decode_ctx();
        auto p = common_t::decode_properties(
            m.json.at("parameters").at("properties"), ctx);
    % if has_fd(vl.properties):
        m.fds.clear(); // Ownership of fds passes to the caller.
    % endif
        co_return p;
    }
% endif
% for f in vl.writable:

    /** Set the ${f.name} property. */
    auto ${f.element.snake_case}(${cpp_type(f)} value) -> ::sdbusplus::async::task<>
    {
        ::sdbusplus::varlink::encode_context ctx{};
        auto p = vl_params();
        p["${f.name}"] = ::sdbusplus::varlink::encode(value, ctx);
        co_await vl_conn.call("${vl.name}.${set_m.name}", std::move(p),
                           std::move(ctx));
    }
% endfor
% if watch_m:

    /** Get the properties, then follow changes to them.
     *
     *  The callback receives the properties and the names of the changed
     *  properties; return false to stop watching (which closes the
     *  connection).  Requires a dedicated client connection.
     */
    auto watch_properties(
        std::function<bool(dbus_t::properties_t, std::vector<std::string>)>
            callback) -> ::sdbusplus::async::task<>
    {
        co_await vl_conn.call_more(
            "${vl.name}.${watch_m.name}", vl_params(),
            [&](::sdbusplus::varlink::message&& m, bool) {
                auto ctx = m.decode_ctx();
                const auto& j = m.json.at("parameters");
                auto p = common_t::decode_properties(j.at("properties"), ctx);
    % if has_fd(vl.properties):
                m.fds.clear(); // Ownership of fds passes to the caller.
    % endif
                return callback(
                    std::move(p),
                    ::sdbusplus::varlink::decode_field<std::vector<std::string>>(
                        j, "changed", ctx));
            });
    }
% endif
% for m in signals:
<%
    s = m.element
    types = ", ".join(cpp_type(f) for f in m.outputs)
%>\

    /** Receive the '${s.name}' signal.
     *
     *  Return false from the callback to stop watching (which closes the
     *  connection).  Requires a dedicated client connection.
     */
    auto watch_${s.snake_case}(std::function<bool(${types})> callback)
        -> ::sdbusplus::async::task<>
    {
        co_await vl_conn.call_more(
            "${vl.name}.${m.name}", vl_params(),
            [&](::sdbusplus::varlink::message&& m, bool) {
                [[maybe_unused]] auto ctx = m.decode_ctx();
                [[maybe_unused]] const auto& j = m.json.at("parameters");
    % for i, f in enumerate(m.outputs):
                auto v_${i} = ::sdbusplus::varlink::decode_field<${cpp_type(f)}>(
                    j, "${f.name}", ctx);
    % endfor
    % if has_fd(m.outputs):
                m.fds.clear(); // Ownership of fds passes to the caller.
    % endif
                return callback(${", ".join(f"std::move(v_{i})" for i in range(len(m.outputs)))});
            });
    }
% endfor
% for m in methods:
<%
    me = m.element
    params = [f for f in m.inputs if f.element is not None]
    rets = m.outputs
    ret_t = "void" if not rets else (cpp_type(rets[0]) if len(rets) == 1 else "std::tuple<" + ", ".join(cpp_type(f) for f in rets) + ">")
%>\

    /** ${me.name}
    % for line in me.description.strip().splitlines():
     *  ${line.rstrip()}
    % endfor
     */
    auto ${me.snake_case}(${", ".join(f"{cpp_type(f)} {f.element.camelCase}" for f in params)})
        -> ::sdbusplus::async::task<${ret_t}>
    {
        ::sdbusplus::varlink::encode_context vl_ectx{};
        auto vl_args = vl_params();
    % for f in params:
        vl_args["${f.name}"] =
            ::sdbusplus::varlink::encode(${f.element.camelCase}, vl_ectx);
    % endfor
        [[maybe_unused]] auto vl_reply = co_await vl_conn.call(
            "${vl.name}.${m.name}", std::move(vl_args), std::move(vl_ectx));
    % if rets:
        auto vl_ctx = vl_reply.decode_ctx();
        const auto& vl_j = vl_reply.json.at("parameters");
        % if len(rets) == 1:
        auto vl_result = ::sdbusplus::varlink::decode_field<${ret_t}>(
            vl_j, "${rets[0].name}", vl_ctx);
        % else:
        auto vl_result = ${ret_t}{
            % for f in rets:
            ::sdbusplus::varlink::decode_field<${cpp_type(f)}>(
                vl_j, "${f.name}", vl_ctx),
            % endfor
        };
        % endif
        % if has_fd(rets):
        vl_reply.fds.clear(); // Ownership of fds passes to the caller.
        % endif
        co_return vl_result;
    % endif
    }
% endfor

  private:
    nlohmann::json vl_params() const
    {
        auto p = nlohmann::json::object();
        if (!vl_path.empty())
        {
            p["object_path"] = vl_path;
        }
        return p;
    }

    ::sdbusplus::varlink::client_connection& vl_conn;
    std::string vl_path;
};

} // namespace sdbusplus::varlink::client::${ns}
