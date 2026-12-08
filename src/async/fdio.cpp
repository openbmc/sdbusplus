#include <poll.h>

#include <sdbusplus/async/fdio.hpp>

namespace sdbusplus::async
{
fdio::fdio(context& ctx, int fd, std::chrono::microseconds timeout) :
    fdio(ctx, fd, EPOLLIN, timeout)
{}

fdio::fdio(context& ctx, int fd, uint32_t events,
           std::chrono::microseconds timeout) :
    context_ref(ctx),
    timeout(std::chrono::duration_cast<event_t::time_resolution>(timeout)),
    ioFd(fd), ioEvents(events)
{
    static auto eventHandler =
        [](sd_event_source*, int, uint32_t, void* data) noexcept {
            static_cast<fdio*>(data)->handleEvent();
            return 0;
        };

    try
    {
        source = event_loop().add_io(fd, events, eventHandler, this);
    }
    catch (...)
    {
        throw std::runtime_error("Failed to add fd to event loop");
    }
}

void fdio::handleEvent() noexcept
{
    std::unique_lock l{lock};
    if (complete == nullptr)
    {
        return;
    }
    auto c = std::exchange(complete, nullptr);
    l.unlock();
    c->complete();
}

void fdio::handleTimeout() noexcept
{
    std::unique_lock l{lock};
    if (complete == nullptr)
    {
        return;
    }

    // Data may have arrived on the fd before the timer fired.
    // When both the I/O event and timer are ready simultaneously,
    // the event loop may dispatch the timer first. Check for data
    // to avoid a spurious timeout in this race.
    short pollEvents = 0;
    if (ioEvents & EPOLLIN)
    {
        pollEvents |= POLLIN;
    }
    if (ioEvents & EPOLLOUT)
    {
        pollEvents |= POLLOUT;
    }
    struct pollfd pfd = {ioFd, pollEvents, 0};

    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & pollEvents))
    {
        auto c = std::exchange(complete, nullptr);
        l.unlock();
        c->complete();
        return;
    }

    auto c = std::exchange(complete, nullptr);
    l.unlock();
    c->error(std::make_exception_ptr(fdio_timeout_exception()));
}

namespace fdio_ns
{

fdio_completion::~fdio_completion()
{
    std::unique_lock l{fdioInstance.lock};

    if (fdioInstance.complete == this)
    {
        std::exchange(fdioInstance.complete, nullptr);
    }
}

void fdio_completion::start() noexcept
{
    // Set ourselves as the awaiting Receiver
    std::unique_lock l{fdioInstance.lock};

    if (std::exchange(fdioInstance.complete, this) != nullptr)
    {
        // We do not support two awaiters; throw exception. Since we are in
        // a noexcept context this will std::terminate anyhow, which is
        // approximately the same as 'assert' but with better information.
        try
        {
            throw std::logic_error(
                "fdio_completion started with another await already pending!");
        }
        catch (...)
        {
            std::terminate();
        }
    }

    l.unlock();

    // Schedule the timeout
    if (fdioInstance.timeout != event_t::time_resolution::zero())
    {
        static auto eventHandler =
            [](sd_event_source*, uint64_t, void* data) noexcept {
                static_cast<fdio*>(data)->handleTimeout();
                return 0;
            };

        try
        {
            source = fdioInstance.event_loop().add_oneshot_timer(
                eventHandler, &fdioInstance, fdioInstance.timeout);
        }
        catch (...)
        {
            error(std::current_exception());
        }
    }
}

} // namespace fdio_ns

} // namespace sdbusplus::async
