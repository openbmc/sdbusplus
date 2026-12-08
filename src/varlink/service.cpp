#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <sdbusplus/async/fdio.hpp>
#include <sdbusplus/exception.hpp>
#include <sdbusplus/varlink/service.hpp>

#include <cerrno>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <system_error>

namespace sdbusplus::varlink
{

void reply::send(nlohmann::json parameters, encode_context fds, bool continues)
{
    if (done_)
    {
        return;
    }
    if (continues && !more_)
    {
        throw std::logic_error(
            "varlink: 'continues' reply to a call without 'more'");
    }
    if (!continues)
    {
        done_ = true;
    }
    if (oneway_)
    {
        return;
    }
    if (auto c = conn.lock(); c)
    {
        c->send(make_reply(std::move(parameters), continues), std::move(fds));
    }
}

void reply::send_error(const error& e)
{
    if (done_)
    {
        return;
    }
    done_ = true;
    if (oneway_)
    {
        return;
    }
    if (auto c = conn.lock(); c)
    {
        c->send(make_error(e));
    }
}

bool reply::done() const noexcept
{
    if (done_)
    {
        return true;
    }
    auto c = conn.lock();
    return !c || c->is_closed();
}

struct service::state
{
    struct interface_t
    {
        std::string_view description;
        std::map<std::string, object*, std::less<>> objects;
    };

    async::context& ctx;
    info_t info;
    int listen_fd = -1;
    bool stopped = false;
    std::map<std::string, interface_t, std::less<>> interfaces{};
    std::vector<std::weak_ptr<connection>> connections{};

    state(async::context& ctx, int fd, info_t info) :
        ctx(ctx), info(std::move(info)), listen_fd(fd)
    {}

    ~state()
    {
        if (listen_fd >= 0)
        {
            ::close(listen_fd);
        }
    }

    bool stopping() const noexcept
    {
        return stopped || ctx.stop_requested();
    }

    auto dispatch(std::shared_ptr<connection> conn, const message& msg,
                  const call& c, std::shared_ptr<reply> r) -> async::task<>;
    void dispatch_service(const call& c, reply& r);

    static auto serve(std::shared_ptr<state> self,
                      std::shared_ptr<connection> conn) -> async::task<>;
};

namespace
{

int listen_on(const std::string& path)
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof(addr.sun_path))
    {
        throw std::invalid_argument("Invalid Varlink socket path: " + path);
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    socklen_t len = offsetof(sockaddr_un, sun_path) + path.size();
    if (path[0] == '@')
    {
        addr.sun_path[0] = '\0';
    }
    else
    {
        len += 1;
        // Remove any stale socket from a previous instance.
        ::unlink(path.c_str());
    }

    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
    {
        throw std::system_error(errno, std::generic_category(), "socket");
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), len) < 0 ||
        ::listen(fd, SOMAXCONN) < 0)
    {
        auto e = errno;
        ::close(fd);
        throw std::system_error(e, std::generic_category(),
                                "listen on " + path);
    }
    return fd;
}

std::string interface_of(const call& c)
{
    return std::string(c.interface());
}

} // namespace

service::service(async::context& ctx, const std::string& path, info_t info) :
    service(ctx, listen_on(path), std::move(info))
{}

service::service(async::context& ctx, int listen_fd, info_t info) :
    context_ref(ctx), s(std::make_shared<state>(ctx, listen_fd, info))
{
    auto flags = ::fcntl(listen_fd, F_GETFL);
    if (flags >= 0)
    {
        ::fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
    }
}

service::~service()
{
    stop();
}

void service::stop() noexcept
{
    s->stopped = true;
    for (auto& w : s->connections)
    {
        if (auto c = w.lock(); c)
        {
            c->close();
        }
    }
    s->connections.clear();
}

void service::add_object(std::string_view interface,
                         std::string_view description, const std::string& path,
                         object* obj)
{
    auto [it, _] = s->interfaces.try_emplace(std::string(interface));
    it->second.description = description;
    if (!it->second.objects.try_emplace(path, obj).second)
    {
        throw std::invalid_argument(
            "Object " + path + " already registered for " +
            std::string(interface));
    }
}

void service::remove_object(std::string_view interface, const std::string& path,
                            object* obj) noexcept
{
    auto it = s->interfaces.find(interface);
    if (it == s->interfaces.end())
    {
        return;
    }
    auto o = it->second.objects.find(path);
    if (o != it->second.objects.end() && o->second == obj)
    {
        it->second.objects.erase(o);
    }
}

auto service::run() -> async::task<>
{
    auto self = s;

    while (!self->stopping())
    {
        try
        {
            async::fdio io{ctx, self->listen_fd, EPOLLIN,
                           connection::stop_poll_interval};
            co_await io.next();
        }
        catch (const async::fdio_timeout_exception&)
        {
            continue;
        }

        while (!self->stopping())
        {
            int fd = ::accept4(self->listen_fd, nullptr, nullptr,
                               SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0)
            {
                if (errno == EINTR || errno == ECONNABORTED)
                {
                    continue;
                }
                // EAGAIN (nothing more to accept), or a resource error
                // (ex. EMFILE) which we wait out.
                break;
            }

            std::shared_ptr<connection> conn{};
            try
            {
                conn = std::make_shared<connection>(ctx, fd);
            }
            catch (const std::exception&)
            {
                // Resource exhaustion (the fd has been closed); drop the
                // client but keep serving.
                continue;
            }

            // Forget connections which have since gone away.
            std::erase_if(self->connections,
                          [](const auto& w) { return w.expired(); });
            self->connections.push_back(conn);

            ctx.spawn(state::serve(self, std::move(conn)));
        }
    }
}

auto service::state::serve(std::shared_ptr<state> self,
                           std::shared_ptr<connection> conn) -> async::task<>
{
    std::deque<message> queued{};

    while (!self->stopping())
    {
        std::optional<message> msg{};
        if (!queued.empty())
        {
            msg = std::move(queued.front());
            queued.pop_front();
        }
        else
        {
            try
            {
                msg =
                    co_await conn->read([self]() { return self->stopping(); });
            }
            catch (const error& e)
            {
                // Malformed message; report it and drop the connection.
                conn->send(make_error(e));
                break;
            }
        }
        if (!msg)
        {
            break;
        }

        std::shared_ptr<reply> r{};
        try
        {
            auto c = call::parse(msg->json);
            r = std::make_shared<reply>(conn, c);
            co_await self->dispatch(conn, *msg, c, r);
        }
        catch (const error& e)
        {
            // Raised by call::parse.
            conn->send(make_error(e));
            break;
        }

        // Varlink calls on a connection are processed in order, so while a
        // streaming ('more') call is active, hold any further calls until
        // the stream completes.
        while (r && !r->done() && !self->stopping())
        {
            try
            {
                auto next = co_await conn->read([self, r]() {
                    return r->done() || self->stopping();
                });
                if (!next)
                {
                    if (conn->is_closed() || !r->done())
                    {
                        // EOF from the client ends the stream.
                        conn->close();
                    }
                    break;
                }
                queued.push_back(std::move(*next));
            }
            catch (const error& e)
            {
                conn->send(make_error(e));
                conn->close();
                break;
            }
        }
        if (conn->is_closed())
        {
            break;
        }
    }

    conn->close();
}

void service::state::dispatch_service(const call& c, reply& r)
{
    auto member = c.member();
    if (member == "GetInfo")
    {
        std::vector<std::string> names{"org.varlink.service"};
        for (const auto& [name, iface] : interfaces)
        {
            names.push_back(name);
        }
        r.send({{"vendor", info.vendor},
                {"product", info.product},
                {"version", info.version},
                {"url", info.url},
                {"interfaces", names}});
    }
    else if (member == "GetInterfaceDescription")
    {
        auto it = c.parameters.find("interface");
        if (it == c.parameters.end() || !it->is_string())
        {
            throw service_error::invalid_parameter("interface");
        }
        auto name = it->get<std::string>();
        if (name == "org.varlink.service")
        {
            r.send({{"description", service_interface_description}});
            return;
        }
        auto iface = interfaces.find(name);
        if (iface == interfaces.end())
        {
            throw service_error::interface_not_found(name);
        }
        r.send({{"description", iface->second.description}});
    }
    else
    {
        throw service_error::method_not_found(c.method);
    }
}

auto service::state::dispatch(std::shared_ptr<connection>, const message& msg,
                              const call& c, std::shared_ptr<reply> r)
    -> async::task<>
{
    auto iface_name = interface_of(c);

    try
    {
        if (c.upgrade)
        {
            // Protocol upgrades are not supported by any generated interface.
            throw service_error::method_not_implemented(c.method);
        }

        if (iface_name == "org.varlink.service")
        {
            dispatch_service(c, *r);
            co_return;
        }

        auto iface = interfaces.find(iface_name);
        if (iface == interfaces.end())
        {
            throw service_error::interface_not_found(iface_name);
        }

        if (c.member() == "ListObjects")
        {
            std::vector<std::string> paths{};
            for (const auto& [path, obj] : iface->second.objects)
            {
                paths.push_back(path);
            }
            r->send({{"paths", paths}});
            co_return;
        }

        // Resolve the object.
        object* obj = nullptr;
        auto& objects = iface->second.objects;
        auto p = c.parameters.find("object_path");
        if (p != c.parameters.end() && !p->is_null())
        {
            if (!p->is_string())
            {
                throw service_error::invalid_parameter("object_path");
            }
            auto path = p->get<std::string>();
            auto o = objects.find(path);
            if (o == objects.end())
            {
                throw error(iface_name + ".NoSuchObject",
                            {{"object_path", path}});
            }
            obj = o->second;
        }
        else if (objects.size() == 1)
        {
            obj = objects.begin()->second;
        }
        else
        {
            throw error(iface_name + ".ObjectRequired");
        }

        co_await obj->handle(c, msg, r);
    }
    catch (const error& e)
    {
        r->send_error(e);
    }
    catch (const invalid_parameter& e)
    {
        r->send_error(service_error::invalid_parameter(e.parameter()));
    }
    catch (const sdbusplus::exception::exception& e)
    {
        r->send_error(
            error(iface_name + ".Failed",
                  {{"name", e.name()}, {"message", e.description()}}));
    }
    catch (const std::exception& e)
    {
        r->send_error(error(iface_name + ".Failed",
                            {{"name", "org.freedesktop.DBus.Error.Failed"},
                             {"message", e.what()}}));
    }

    // A non-streaming call which did not reply is a bug in the handler;
    // ensure the client is not left waiting.
    if (!r->done() && !r->more())
    {
        r->send_error(error(iface_name + ".Failed",
                            {{"name", "org.freedesktop.DBus.Error.NoReply"},
                             {"message", "Method did not reply"}}));
    }
}

} // namespace sdbusplus::varlink
