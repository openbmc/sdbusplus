#include <poll.h>

#include <sdbusplus/async/fdio.hpp>

namespace sdbusplus::async
{
fdio::fdio(context& ctx, int fd, std::chrono::microseconds timeout) :
    context_ref(ctx),
    timeout(std::chrono::duration_cast<event_t::time_resolution>(timeout)),
    fd(fd)
{
    // No sd-event source while idle.  Sources are created on demand in
    // start() and retired before completion/cancel so a ready fd with
    // no waiter does not wake (and spin) the event loop.
}

fdio::~fdio() noexcept
{
    auto locks = lock_both();
    complete = nullptr;
    retire_locked();
}

auto fdio::lock_both() -> both_locks
{
    auto el = event_loop().obtain_lock();
    std::unique_lock fl{lock};
    return {std::move(el), std::move(fl)};
}

void fdio::retire_locked() noexcept
{
    // Caller holds the event lock (via run_one or obtain_lock)
    // plus the fdio lock.
    io_source.reset_locked();
    timer_source.reset_locked();
}

void fdio::handle_event() noexcept
{
    // Called with the event lock held by run_one. Take only the fdio
    // lock and retire with the _locked helper.
    fdio_ns::fdio_completion* c = nullptr;
    {
        std::unique_lock fl{lock};
        if (complete == nullptr)
        {
            return;
        }
        c = std::exchange(complete, nullptr);
        retire_locked();
    }
    c->complete();
}

void fdio::handle_timeout() noexcept
{
    fdio_ns::fdio_completion* c = nullptr;
    bool readable = false;
    {
        std::unique_lock fl{lock};
        if (complete == nullptr)
        {
            return;
        }

        // Data may have arrived on the fd before the timer fired.
        // When both the I/O event and timer are ready simultaneously,
        // the event loop may dispatch the timer first. Check for data
        // to avoid a spurious timeout in this race.
        struct pollfd pfd = {fd, POLLIN, 0};
        readable = ::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN);

        c = std::exchange(complete, nullptr);
        retire_locked();
    }
    if (readable)
    {
        c->complete();
    }
    else
    {
        c->error(std::make_exception_ptr(fdio_timeout_exception()));
    }
}

namespace fdio_ns
{

fdio_completion::~fdio_completion()
{
    // Destruction usually happens inline on the event thread:
    // handle_event/handle_timeout retire, then resume the waiter
    // while run_one still holds the event lock, so taking it here
    // would self-deadlock. Check under the fdio lock first and
    // return without touching the event lock when already retired.
    {
        std::unique_lock fl{fdio_instance.lock};
        if (fdio_instance.complete != this)
        {
            return;
        }
    }
    auto guards = fdio_instance.lock_both();
    if (fdio_instance.complete == this)
    {
        fdio_instance.complete = nullptr;
        fdio_instance.retire_locked();
    }
}

void fdio_completion::start() noexcept
{
    auto guards = fdio_instance.lock_both();
    if (fdio_instance.complete != nullptr)
    {
        try
        {
            throw std::logic_error(
                "fdio_completion started with another await already pending!");
        }
        catch (...)
        {
            guards.fl.unlock();
            guards.el = {};
            std::terminate();
        }
    }

    static auto io_handler =
        [](sd_event_source*, int, uint32_t, void* data) noexcept {
            static_cast<fdio*>(data)->handle_event();
            return 0;
        };
    static auto timer_handler =
        [](sd_event_source*, uint64_t, void* data) noexcept {
            static_cast<fdio*>(data)->handle_timeout();
            return 0;
        };

    try
    {
        fdio_instance.io_source = fdio_instance.event_loop().add_io_locked(
            fdio_instance.fd, EPOLLIN, io_handler, &fdio_instance);
        if (fdio_instance.timeout != event_t::time_resolution::zero())
        {
            fdio_instance.timer_source =
                fdio_instance.event_loop().add_oneshot_timer_locked(
                    timer_handler, &fdio_instance, fdio_instance.timeout);
        }
    }
    catch (...)
    {
        auto failure = std::current_exception();
        fdio_instance.retire_locked();
        guards.fl.unlock();
        guards.el = {};
        error(failure);
        return;
    }

    fdio_instance.complete = this;
}

} // namespace fdio_ns

} // namespace sdbusplus::async
