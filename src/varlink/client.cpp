#include <sdbusplus/varlink/client.hpp>

#include <utility>

namespace sdbusplus::varlink
{

auto client_connection::read_reply(bool& continues) -> async::task<message>
{
    auto m = co_await conn->read();
    if (!m)
    {
        throw error("org.varlink.service.Disconnected");
    }
    if (!m->json.is_object())
    {
        throw service_error::invalid_parameter("reply");
    }

    if (auto e = m->json.find("error"); e != m->json.end())
    {
        auto params = m->json.value("parameters", nlohmann::json::object());
        throw error(e->is_string() ? e->get<std::string>() : "unknown",
                    std::move(params));
    }

    continues = m->json.value("continues", false);
    co_return std::move(*m);
}

auto client_connection::call(std::string method, nlohmann::json parameters,
                             encode_context fds) -> async::task<message>
{
    async::lock_guard lock{*mtx};
    co_await lock.lock();

    varlink::call c{};
    c.method = std::move(method);
    c.parameters = std::move(parameters);
    conn->send(c.to_json(), std::move(fds));

    bool continues = false;
    auto m = co_await read_reply(continues);
    if (continues)
    {
        throw error("org.varlink.service.InvalidParameter",
                    {{"parameter", "continues"}});
    }
    co_return m;
}

auto client_connection::call_more(std::string method, nlohmann::json parameters,
                                  std::function<bool(message&&, bool)> callback,
                                  encode_context fds) -> async::task<>
{
    async::lock_guard lock{*mtx};
    co_await lock.lock();

    varlink::call c{};
    c.method = std::move(method);
    c.parameters = std::move(parameters);
    c.more = true;
    conn->send(c.to_json(), std::move(fds));

    bool continues = true;
    while (continues)
    {
        auto m = co_await read_reply(continues);
        if (!callback(std::move(m), continues))
        {
            // The service will keep streaming; the only way to stop is to
            // drop the connection.
            conn->close();
            co_return;
        }
    }
}

void client_connection::call_oneway(
    std::string method, nlohmann::json parameters, encode_context fds)
{
    varlink::call c{};
    c.method = std::move(method);
    c.parameters = std::move(parameters);
    c.oneway = true;
    conn->send(c.to_json(), std::move(fds));
}

auto client_connection::get_info() -> async::task<nlohmann::json>
{
    auto m =
        co_await call("org.varlink.service.GetInfo", nlohmann::json::object());
    co_return m.json.value("parameters", nlohmann::json::object());
}

auto client_connection::get_interface_description(std::string interface)
    -> async::task<std::string>
{
    auto m = co_await call("org.varlink.service.GetInterfaceDescription",
                           {{"interface", std::move(interface)}});
    co_return m.json.at("parameters").at("description").get<std::string>();
}

} // namespace sdbusplus::varlink
