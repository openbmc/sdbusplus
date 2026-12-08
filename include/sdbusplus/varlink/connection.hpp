#pragma once

#include <nlohmann/json.hpp>
#include <sdbusplus/async/context.hpp>
#include <sdbusplus/async/task.hpp>
#include <sdbusplus/varlink/codec.hpp>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sdbusplus::varlink
{

/** A received Varlink message, along with any file descriptors received
 *  with it.  The message owns (and closes) the file descriptors.
 */
class message
{
  public:
    message() = default;
    message(nlohmann::json j, std::vector<int> fds) :
        json(std::move(j)), fds(std::move(fds))
    {}
    message(const message&) = delete;
    message& operator=(const message&) = delete;
    message(message&& o) noexcept :
        json(std::move(o.json)), fds(std::exchange(o.fds, {}))
    {}
    message& operator=(message&& o) noexcept;
    ~message();

    /** Get a decode-context referencing the received fds. */
    decode_context decode_ctx() const
    {
        return decode_context{fds};
    }

    nlohmann::json json;
    std::vector<int> fds;
};

/** A Varlink connection over a unix stream socket.
 *
 *  Handles message framing (NUL-terminated JSON), file descriptor passing
 *  (SCM_RIGHTS) and non-blocking writes.  Used by both the service (for
 *  each accepted client) and the client.
 *
 *  All operations must be performed from tasks running on the context.
 */
class connection :
    public std::enable_shared_from_this<connection>,
    private async::context_ref
{
  public:
    /** Interval at which blocked reads check if the context or connection
     *  has been stopped. */
    static constexpr auto stop_poll_interval = std::chrono::seconds(1);

    /** Maximum size of a single message. */
    static constexpr size_t max_message_size = 16 * 1024 * 1024;

    /** Take ownership of a connected socket. */
    connection(async::context& ctx, int fd);
    connection(const connection&) = delete;
    connection& operator=(const connection&) = delete;
    connection(connection&&) = delete;
    connection& operator=(connection&&) = delete;
    ~connection();

    /** Connect to the Varlink service listening at a unix socket path.
     *
     *  Abstract-namespace sockets are specified with a leading '@'.
     */
    static auto connect(async::context& ctx, const std::string& path)
        -> std::shared_ptr<connection>;

    /** Read the next message.
     *
     *  @param[in] abort - Optional predicate, checked whenever the read
     *                     wakes up (at least every stop_poll_interval);
     *                     the read returns std::nullopt once it is true.
     *
     *  @return The message, or std::nullopt if the connection was closed
     *          (by the peer, by close(), because the context is stopping,
     *          or because 'abort' returned true).
     *  @throws error (InvalidParameter) on malformed data.
     */
    auto read(std::function<bool()> abort = {})
        -> async::task<std::optional<message>>;

    /** Queue a message for transmission.
     *
     *  This never blocks; if the socket is not writable the data is queued
     *  and written asynchronously.  Ownership of any fds in the
     *  encode_context is transferred to the connection.
     */
    void send(const nlohmann::json& j, encode_context fds = {});

    /** Close the connection.
     *
     *  The socket is shut down (waking any pending read, which completes
     *  with std::nullopt) and queued output is discarded.  The descriptor
     *  itself is closed on destruction.
     */
    void close() noexcept;

    bool is_closed() const noexcept
    {
        return closed;
    }

    async::context& context() noexcept
    {
        return ctx;
    }

  private:
    struct outgoing
    {
        std::string data;
        std::vector<int> fds;
        size_t offset = 0;
    };

    struct pending_fds
    {
        size_t offset;
        std::vector<int> fds;
    };

    /** Try to extract a complete message from the input buffer. */
    std::optional<message> extract();
    /** Perform non-blocking reads until EAGAIN; false on EOF. */
    bool fill();
    /** Write as much queued data as possible without blocking. */
    void flush_some();
    /** Wait for the socket to become writable and flush the queue. */
    auto writer() -> async::task<>;

    int fd = -1;
    // Duplicate of fd used to wait for EPOLLOUT; sd-event does not allow two
    // sources for the same fd.
    int write_fd = -1;
    bool closed = false;
    std::string input{};
    std::deque<pending_fds> input_fds{};
    bool eof = false;

    std::deque<outgoing> output{};
    bool writer_running = false;
};

} // namespace sdbusplus::varlink
