#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <sdbusplus/async/fdio.hpp>
#include <sdbusplus/varlink/connection.hpp>
#include <sdbusplus/varlink/protocol.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <system_error>

namespace sdbusplus::varlink
{

namespace
{
// Maximum number of fds which can be passed in a single message (matches
// the kernel's SCM_MAX_FD).
constexpr size_t max_fds = 253;

void close_fds(std::vector<int>& fds) noexcept
{
    for (auto f : fds)
    {
        ::close(f);
    }
    fds.clear();
}

} // namespace

message& message::operator=(message&& o) noexcept
{
    if (this != &o)
    {
        close_fds(fds);
        json = std::move(o.json);
        fds = std::exchange(o.fds, {});
    }
    return *this;
}

message::~message()
{
    close_fds(fds);
}

connection::connection(async::context& ctx, int f) : context_ref(ctx), fd(f)
{
    auto flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
    {
        auto e = errno;
        ::close(fd);
        fd = -1;
        throw std::system_error(e, std::generic_category(),
                                "Failed to set O_NONBLOCK");
    }

    write_fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (write_fd < 0)
    {
        auto e = errno;
        ::close(fd);
        fd = -1;
        throw std::system_error(e, std::generic_category(), "dup");
    }
}

connection::~connection()
{
    close();
    if (fd >= 0)
    {
        ::close(fd);
    }
    if (write_fd >= 0)
    {
        ::close(write_fd);
    }
}

auto connection::connect(async::context& ctx, const std::string& path)
    -> std::shared_ptr<connection>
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
        len += 1; // Include the NUL terminator.
    }

    int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0)
    {
        throw std::system_error(errno, std::generic_category(), "socket");
    }
    // Connecting to a local socket does not block (meaningfully), so do it
    // synchronously and switch to non-blocking afterwards.
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), len) < 0)
    {
        auto e = errno;
        ::close(s);
        throw std::system_error(e, std::generic_category(),
                                "connect to " + path);
    }

    return std::make_shared<connection>(ctx, s);
}

void connection::close() noexcept
{
    if (!closed && fd >= 0)
    {
        // Do not close the fd here: a task may be waiting on it in the
        // event loop.  Shutting it down wakes any waiter instead.
        ::shutdown(fd, SHUT_RDWR);
    }
    closed = true;
    for (auto& p : input_fds)
    {
        close_fds(p.fds);
    }
    input_fds.clear();
    for (auto& o : output)
    {
        close_fds(o.fds);
    }
    output.clear();
}

bool connection::fill()
{
    while (!closed)
    {
        char buffer[64 * 1024];
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * max_fds)];

        iovec iov{buffer, sizeof(buffer)};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);

        auto rc = ::recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (rc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                return true;
            }
            return false;
        }

        // Collect any fds; these belong to the message which begins at the
        // start of this chunk.  (The kernel does not merge data carrying
        // fds with data sent by later sendmsg calls into a single read.)
        std::vector<int> fds{};
        for (auto* c = CMSG_FIRSTHDR(&msg); c != nullptr;
             c = CMSG_NXTHDR(&msg, c))
        {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            {
                auto n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t i = 0; i < n; ++i)
                {
                    int f;
                    std::memcpy(&f, CMSG_DATA(c) + i * sizeof(int),
                                sizeof(int));
                    fds.push_back(f);
                }
            }
        }
        if (!fds.empty())
        {
            input_fds.push_back({input.size(), std::move(fds)});
        }
        if (msg.msg_flags & MSG_CTRUNC)
        {
            // Some fds were lost; the message cannot be trusted.
            return false;
        }

        if (rc == 0)
        {
            return false;
        }
        input.append(buffer, static_cast<size_t>(rc));

        if (input.size() > max_message_size)
        {
            return false;
        }
    }
    return false;
}

std::optional<message> connection::extract()
{
    auto end = input.find('\0');
    if (end == std::string::npos)
    {
        return std::nullopt;
    }

    nlohmann::json j = nlohmann::json::parse(
        input.begin(), input.begin() + static_cast<ptrdiff_t>(end), nullptr,
        false);

    // Assign fds which arrived with this message's data.
    std::vector<int> fds{};
    while (!input_fds.empty() && input_fds.front().offset <= end)
    {
        auto& p = input_fds.front().fds;
        fds.insert(fds.end(), p.begin(), p.end());
        p.clear();
        input_fds.pop_front();
    }
    for (auto& p : input_fds)
    {
        p.offset -= end + 1;
    }
    input.erase(0, end + 1);

    message m{std::move(j), std::move(fds)};
    if (m.json.is_discarded())
    {
        throw service_error::invalid_parameter("message");
    }
    return m;
}

auto connection::read(std::function<bool()> abort)
    -> async::task<std::optional<message>>
{
    while (true)
    {
        if (closed || ctx.stop_requested() || (abort && abort()))
        {
            co_return std::nullopt;
        }
        if (auto m = extract(); m)
        {
            co_return m;
        }
        if (eof)
        {
            co_return std::nullopt;
        }

        if (!fill())
        {
            eof = true;
            continue;
        }
        if (input.find('\0') != std::string::npos)
        {
            continue;
        }

        // Wait for more data.  The fdio only exists while waiting so that a
        // readable socket does not wake the event loop while a call is
        // being processed.
        try
        {
            async::fdio io{ctx, fd, EPOLLIN, stop_poll_interval};
            co_await io.next();
        }
        catch (const async::fdio_timeout_exception&)
        {
            // Loop around to check for stop.
        }
    }
}

void connection::send(const nlohmann::json& j, encode_context fds)
{
    if (closed)
    {
        return;
    }

    auto f = fds.release();
    if (f.size() > max_fds)
    {
        close_fds(f);
        throw std::length_error("Too many file descriptors in message");
    }

    outgoing o{};
    o.data = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    o.data.push_back('\0');
    o.fds = std::move(f);
    output.push_back(std::move(o));

    flush_some();

    if (!output.empty() && !writer_running && !closed)
    {
        if (ctx.stop_requested())
        {
            // Cannot spawn new work while stopping; the data is dropped.
            return;
        }
        writer_running = true;
        ctx.spawn([](std::shared_ptr<connection> self) -> async::task<> {
            co_await self->writer();
        }(shared_from_this()));
    }
}

void connection::flush_some()
{
    while (!output.empty() && !closed)
    {
        auto& o = output.front();

        iovec iov{o.data.data() + o.offset, o.data.size() - o.offset};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * max_fds)];
        if (!o.fds.empty())
        {
            auto size = sizeof(int) * o.fds.size();
            msg.msg_control = control;
            msg.msg_controllen = CMSG_SPACE(size);
            std::memset(control, 0, sizeof(control));
            auto* c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(size);
            std::memcpy(CMSG_DATA(c), o.fds.data(), size);
        }

        auto rc = ::sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (rc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                return;
            }
            // The peer is gone; drop everything.
            close();
            return;
        }

        // The fds have been sent with the first chunk.
        close_fds(o.fds);
        o.offset += static_cast<size_t>(rc);
        if (o.offset >= o.data.size())
        {
            output.pop_front();
        }
    }
}

auto connection::writer() -> async::task<>
{
    while (!output.empty() && !closed && !ctx.stop_requested())
    {
        try
        {
            async::fdio io{ctx, write_fd, EPOLLOUT, stop_poll_interval};
            co_await io.next();
        }
        catch (const async::fdio_timeout_exception&)
        {}
        flush_some();
    }
    writer_running = false;
}

} // namespace sdbusplus::varlink
