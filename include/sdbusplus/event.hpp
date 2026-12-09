#pragma once

#include <systemd/sd-event.h>

#include <chrono>
#include <mutex>
#include <utility>

namespace sdbusplus
{
namespace event
{
class event;

/** RAII holder for sd_event_sources */
class source
{
  public:
    friend event;

    source() = default;
    explicit source(event& e) : ev(&e) {}

    source(const source&) = delete;
    source(source&&);
    source& operator=(const source&) = delete;
    source& operator=(source&&);
    ~source();

    /** Remove without taking the event lock. Caller must hold it. */
    void reset_locked() noexcept;

  private:
    source(event& e, sd_event_source*& s) : ev(&e)
    {
        sourcep = std::exchange(s, nullptr);
    }

    event* ev = nullptr;
    sd_event_source* sourcep = nullptr;
};

/** sd-event wrapper for eventfd
 *
 *  This can be used to create something similar to a std::condition_variable
 *  but backed by sd-event.
 */
class condition
{
  public:
    friend event;

    condition() = delete;
    explicit condition(event& e) : condition_source(e) {}
    condition(const condition&) = delete;
    condition(condition&&);

    condition& operator=(const condition&) = delete;
    condition& operator=(condition&&);

    ~condition() = default;

    /** Increment the signal count on the eventfd. */
    void signal();
    /** Acknowledge all pending signals on the eventfd. */
    void ack();

  private:
    struct fd_holder
    {
        int fd = -1;
        fd_holder() = default;
        explicit fd_holder(int f) : fd(f) {}
        ~fd_holder()
        {
            if (fd >= 0)
            {
                ::close(fd);
            }
        }
        fd_holder(const fd_holder&) = delete;
        fd_holder& operator=(const fd_holder&) = delete;
    } fd;
    source condition_source;

    condition(source&& s, int&& f) :
        fd(std::exchange(f, -1)), condition_source(std::move(s))
    {}
};

/** sd-event based run-loop implementation.
 *
 *  This is sd-event is thread-safe in the sense that one thread may be
 *  executing 'run_one' while other threads create (or destruct) additional
 *  sources.  This might result in the 'run_one' exiting having done no
 *  work, but the state of the underlying sd-event structures is kept
 *  thread-safe.
 */
class event
{
  public:
    using time_resolution = std::chrono::microseconds;
    using guard = std::unique_lock<std::mutex>;

    event();
    event(const event&) = delete;
    event(event&& e) = delete;

    ~event()
    {
        sd_event_unref(eventp);
    }

    /** Execute a single iteration of the run-loop (see sd_event_run). */
    void run_one(time_resolution timeout = time_resolution::max());
    /** Force a pending `run_one` to exit. */
    void break_run();

    /** Acquire the event lock, waking a running loop if necessary. */
    auto obtain_lock() -> guard;

    /** Add a file-descriptor source to the sd-event (see sd_event_add_io). */
    source add_io(int fd, uint32_t events, sd_event_io_handler_t handler,
                  void* data);
    /** Add without taking the lock. Caller must hold it. */
    auto add_io_locked(int fd, uint32_t events, sd_event_io_handler_t handler,
                       void* data) -> source;

    /** Add a eventfd-based sdbusplus::event::condition to the run-loop. */
    condition add_condition(sd_event_io_handler_t handler, void* data);

    /** Add a one shot timer source to the run-loop. */
    auto add_oneshot_timer(
        sd_event_time_handler_t handler, void* data, time_resolution time,
        time_resolution accuracy = std::chrono::milliseconds(1)) -> source;
    /** Add without taking the lock. Caller must hold it. */
    auto add_oneshot_timer_locked(
        sd_event_time_handler_t handler, void* data, time_resolution time,
        time_resolution accuracy = std::chrono::milliseconds(1)) -> source;

    friend source;

  private:
    static int run_wakeup(sd_event_source*, int, uint32_t, void*);

    sd_event* eventp = nullptr;

    std::mutex lock{};

    template <bool Signal>
    auto obtain_lock_impl() -> guard;
    auto obtain_lock_nosignal() -> guard;
    std::mutex obtain_lock_stage{};

    // Condition to allow 'break_run' to exit the run-loop.
    condition run_condition{*this};
};

} // namespace event

using event_t = event::event;
using event_source_t = event::source;
using event_cond_t = event::condition;

} // namespace sdbusplus
