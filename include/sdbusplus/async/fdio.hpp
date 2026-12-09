#pragma once

#include <sdbusplus/async/context.hpp>
#include <sdbusplus/async/execution.hpp>
#include <sdbusplus/event.hpp>

namespace sdbusplus::async
{

namespace fdio_ns
{
struct fdio_completion;
template <execution::receiver Receiver>
struct fdio_operation;
struct fdio_sender;
} // namespace fdio_ns

class fdio : private context_ref, details::context_friend
{
  public:
    fdio() = delete;
    fdio(const fdio&) = delete;
    fdio& operator=(const fdio&) = delete;
    fdio(fdio&&) = delete;
    fdio& operator=(fdio&&) = delete;
    ~fdio() noexcept;

    fdio(context& ctx, int fd,
         std::chrono::microseconds timeout = std::chrono::microseconds(0));

    /** Get the next fd event.
     *  Note: the implementation only supports a single awaiting task.  Two
     *  tasks should not share this object and both call `next`.
     */
    auto next() noexcept;
    /** Get the next fd event with a per-wait timeout.
     *
     *  Unlike the construction-time timeout, this applies only to the
     *  single returned sender.  A zero duration disables the timeout
     *  for that wait.  This keeps per-device timeouts (e.g. shared
     *  serial port) out of shared mutable state: each `co_await
     *  next(timeout)` carries its own deadline.
     */
    auto next(std::chrono::microseconds timeout) noexcept;

    friend fdio_ns::fdio_completion;
    template <execution::receiver R>
    friend struct fdio_ns::fdio_operation;
    friend struct fdio_ns::fdio_sender;

  private:
    event_t::time_resolution timeout;
    int fd;
    // Only armed while a wait is in progress, so an idle ready fd
    // has nothing to wake the loop and spin it. Retired together
    // before settling so a stale timer cannot fire into the next wait.
    event_source_t io_source;
    event_source_t timer_source;
    std::mutex lock{};
    fdio_ns::fdio_completion* complete{nullptr};

    event_t& event_loop()
    {
        return get_event_loop(ctx);
    }

    // Holds both locks in event->fdio order. Members destroy in
    // reverse order (fdio then event), so the ordering is enforced
    // structurally rather than by convention at each call site.
    struct both_locks
    {
        event_t::guard el;
        std::unique_lock<std::mutex> fl;
    };
    auto lock_both() -> both_locks;

    void handle_event() noexcept;
    void handle_timeout() noexcept;
    // Caller must hold event lock plus the fdio lock.
    // Retires both sources without re-acquiring the event lock.
    void retire_locked() noexcept;
};

class fdio_timeout_exception : public std::runtime_error
{
  public:
    fdio_timeout_exception() : std::runtime_error("Timeout") {}
};

namespace fdio_ns
{

struct fdio_completion
{
    fdio_completion() = delete;
    fdio_completion(const fdio_completion&) = delete;
    fdio_completion& operator=(const fdio_completion&) = delete;
    fdio_completion(fdio_completion&&) = delete;

    explicit fdio_completion(fdio& fdio_instance,
                             event_t::time_resolution timeout) noexcept :
        fdio_instance(fdio_instance), timeout(timeout) {};
    ~fdio_completion();

    friend fdio;

    void start() noexcept;

  protected:
    fdio& fdio_instance;
    // Deadline for this wait only.  Captured at connect() time so
    // concurrent waits can't race on a shared setter.
    event_t::time_resolution timeout;

  private:
    virtual void complete() noexcept = 0;
    virtual void error(std::exception_ptr exception_ptr) noexcept = 0;
    virtual void stop() noexcept = 0;
};

// Implementation (templated based on Receiver) of fdio_completion.
template <execution::receiver Receiver>
struct fdio_operation : fdio_completion
{
    fdio_operation(fdio& fdio_instance, Receiver r,
                   event_t::time_resolution timeout) :
        fdio_completion(fdio_instance, timeout), receiver(std::move(r))
    {}

  private:
    void complete() noexcept override final
    {
        execution::set_value(std::move(receiver));
    }

    void error(std::exception_ptr exception_ptr) noexcept override final
    {
        execution::set_error(std::move(receiver), exception_ptr);
    }

    void stop() noexcept override final
    {
        // Stopping an already-retired wait is common inline on the
        // event thread, where taking the event lock would
        // self-deadlock. Check under the fdio lock first; an armed
        // cancel takes event then fdio and must not run on the event
        // thread with the loop held.
        {
            std::unique_lock fl{fdio_instance.lock};
            if (fdio_instance.complete != this)
            {
                fl.unlock();
                execution::set_stopped(std::move(receiver));
                return;
            }
        }
        auto guards = fdio_instance.lock_both();
        {
            if (fdio_instance.complete == this)
            {
                fdio_instance.complete = nullptr;
                fdio_instance.retire_locked();
            }
            else
            {
                guards.fl.unlock();
                guards.el = {};
                return;
            }
        }
        guards.fl.unlock();
        guards.el = {};
        execution::set_stopped(std::move(receiver));
    }

    Receiver receiver;
};

// fdio Sender implementation.
struct fdio_sender
{
    using sender_concept = execution::sender_t;

    fdio_sender() = delete;
    explicit fdio_sender(fdio& fdio_instance) noexcept :
        fdio_instance(fdio_instance), timeout(fdio_instance.timeout) {};
    explicit fdio_sender(fdio& fdio_instance,
                         event_t::time_resolution timeout) noexcept :
        fdio_instance(fdio_instance), timeout(timeout) {};

    template <typename Self, class... Env>
    static constexpr auto get_completion_signatures(Self&&, Env&&...)
        -> execution::completion_signatures<
            execution::set_value_t(),
            execution::set_error_t(std::exception_ptr),
            execution::set_stopped_t()>;

    template <execution::receiver R>
    auto connect(R r) -> fdio_operation<R>
    {
        return {fdio_instance, std::move(r), timeout};
    }

  private:
    fdio& fdio_instance;
    event_t::time_resolution timeout;
};

} // namespace fdio_ns

inline auto fdio::next() noexcept
{
    return fdio_ns::fdio_sender{*this};
}

inline auto fdio::next(std::chrono::microseconds timeout) noexcept
{
    return fdio_ns::fdio_sender{
        *this, std::chrono::duration_cast<event_t::time_resolution>(timeout)};
}

} // namespace sdbusplus::async
