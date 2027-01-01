#pragma once
// C++17/C++23 RAII wrapper for NNG 2.1 (nanomsg next generation): sockets that exchange whole messages over TCP,
// IPC and inside one process, with ready-made patterns (request/reply, publish/subscribe, pipeline, pair, survey,
// bus). Errors carry the NNG_* code (nng::errc) as std::error_code.

#include <nng/nng.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace nng {

// Everything up to Protocol is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// The values of enum nng_err: e.code == nng::errc::state. Codes above 0x10000000 are an error of the operating
// system that NNG has no name for.
enum class errc {
    interrupted = NNG_EINTR,
    no_memory = NNG_ENOMEM,
    invalid = NNG_EINVAL,
    busy = NNG_EBUSY,
    timed_out = NNG_ETIMEDOUT,
    connection_refused = NNG_ECONNREFUSED,
    closed = NNG_ECLOSED,
    again = NNG_EAGAIN, // never given here: a wait of 0 ms that finds nothing is timed_out
    not_supported = NNG_ENOTSUP,
    address_in_use = NNG_EADDRINUSE,
    state = NNG_ESTATE,
    not_found = NNG_ENOENT,
    protocol = NNG_EPROTO,
    unreachable = NNG_EUNREACHABLE,
    address_invalid = NNG_EADDRINVAL,
    permission = NNG_EPERM,
    message_size = NNG_EMSGSIZE,
    connection_aborted = NNG_ECONNABORTED,
    connection_reset = NNG_ECONNRESET,
    canceled = NNG_ECANCELED,
    no_files = NNG_ENOFILES,
    no_space = NNG_ENOSPC,
    exists = NNG_EEXIST,
    read_only = NNG_EREADONLY,
    write_only = NNG_EWRITEONLY,
    crypto = NNG_ECRYPTO,
    peer_auth = NNG_EPEERAUTH,
    bad_type = NNG_EBADTYPE,
    connection_shutdown = NNG_ECONNSHUT,
    stopped = NNG_ESTOPPED,
    internal = NNG_EINTERNAL,
};

} // namespace nng

template <>
struct std::is_error_code_enum<nng::errc> : std::true_type {};

namespace nng {

// name() "nng", message() from nng_strerror. Codes that mean the same as a std::errc compare equal to it:
// e.code == std::errc::timed_out.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "nng"; }
        std::string message(int c) const override { return nng_strerror(static_cast<nng_err>(c)); }
        std::error_condition default_error_condition(int c) const noexcept override
        {
            switch (static_cast<errc>(c)) {
            case errc::interrupted: return std::errc::interrupted;
            case errc::no_memory: return std::errc::not_enough_memory;
            case errc::invalid: return std::errc::invalid_argument;
            case errc::busy: return std::errc::device_or_resource_busy;
            case errc::timed_out: return std::errc::timed_out;
            case errc::connection_refused: return std::errc::connection_refused;
            case errc::again: return std::errc::resource_unavailable_try_again;
            case errc::not_supported: return std::errc::not_supported;
            case errc::address_in_use: return std::errc::address_in_use;
            case errc::protocol: return std::errc::protocol_error;
            case errc::unreachable: return std::errc::host_unreachable;
            case errc::address_invalid: return std::errc::address_not_available;
            case errc::permission: return std::errc::permission_denied;
            case errc::message_size: return std::errc::message_size;
            case errc::connection_aborted: return std::errc::connection_aborted;
            case errc::connection_reset: return std::errc::connection_reset;
            case errc::canceled: return std::errc::operation_canceled;
            case errc::no_files: return std::errc::too_many_files_open;
            case errc::no_space: return std::errc::no_space_on_device;
            default: return {c, *this};
            }
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == nng::errc::state, e.code == std::errc::timed_out
    std::string message;  // code.message(), or a clearer text for the errors the wrapper itself finds
};

enum class Protocol {
    Pair,       // one to one, both ways
    Pub,        // sends to every subscriber
    Sub,        // receives what it subscribed to
    Req,        // asks, then receives the answer
    Rep,        // receives a question, then answers it
    Push,       // sends each message to one of the pullers
    Pull,       // receives from the pushers
    Bus,        // sends to every direct neighbour
    Surveyor,   // asks everybody, receives answers until the survey time ends
    Respondent, // receives a survey, then answers it
};

// How long to wait. 0 ms: only what can be done at once. A negative time counts as 0.
using Timeout = std::chrono::milliseconds;
// Waits without a limit; so does any time over 24 days, more than NNG can count.
inline constexpr Timeout forever = (Timeout::max)();

// What a Socket is opened with. Leave out what should stay as NNG sets it. An option that the protocol does not
// have is an error of Socket::open (not_supported), never ignored.
struct Settings {
    // A peer that sends more bytes in one message is disconnected and the message is lost; not checked over inproc.
    // NNG allocates what the peer announces, and would accept 1 GiB itself. 0 is an error (in C: no limit).
    std::size_t maxMessageSize = 64u << 20;
    std::optional<int> receiveBuffer; // Pair, Sub, Bus: messages that may wait here, up to 8192
    std::optional<int> sendBuffer;    // Pair, Pub, Push, Bus: messages that may wait for a peer, up to 8192
    // Before it dials again NNG waits a random time below Min (NNG: 1 s). With Max that grows up to Max.
    std::optional<Timeout> reconnectMin, reconnectMax;
    // Req: asks again when there is no answer after this time, or up to twice as long, and then every resendTime
    // (NNG: after 60 s, then every second), and at once when the connection breaks, so Rep may get one question
    // twice. forever: never; receive() then gives connection_reset.
    std::optional<Timeout> resendTime;
    std::optional<Timeout> surveyTime; // Surveyor: how long answers are accepted (NNG: 1 s)
    std::optional<bool> preferNew;     // Sub: a full buffer drops the oldest message (NNG: true) or the new one
};

// The connections of a Socket since it was opened. A growing `ended` is the only trace of messages lost with a
// connection, of a peer that sent too much, and of a peer that was refused (a wrong protocol, a second Pair).
struct Connections {
    std::uint64_t made;
    std::uint64_t ended; // those that were refused too, so it may be larger than `made`
};

} // namespace nng

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace nng { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace nng { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

namespace detail {

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(int e) { return fail(make_error_code(static_cast<errc>(e))); }
inline unexpected<Error> fail(errc e, const char* why) { return unexpected<Error>(Error{make_error_code(e), why}); }
inline Result<void> check(int e)
{
    if (e != 0)
        return fail(e);
    return {};
}

// Once per process and never undone. nng_fini waits for the threads of NNG: at the end of a program, or of a DLL,
// they may be gone already and it would wait for ever. The system takes everything back anyway.
inline int init() noexcept
{
    static std::atomic<bool> done{false};
    if (done)
        return 0;
    static_cast<void>(category()); // made before the threads of NNG use it, also when the program ends meanwhile
    const int e = nng_init(nullptr); // two threads at once: counted twice, harmless
    if (e == 0)
        done = true;
    return e;
}

inline constexpr nng_duration longest = (std::numeric_limits<nng_duration>::max)();

// tooLong: what stands for a time that does not fit.
inline nng_duration toC(Timeout t, nng_duration tooLong) noexcept
{
    if (t.count() > longest)
        return tooLong;
    return t.count() < 0 ? 0 : static_cast<nng_duration>(t.count()); // negative values are special in C
}

struct Free {
    void operator()(nng_msg* m) const noexcept { nng_msg_free(m); }
    void operator()(nng_aio* a) const noexcept { nng_aio_free(a); }
};

// One set of names for sockets and contexts.
inline void send(nng_socket s, nng_aio* a) noexcept { nng_socket_send(s, a); }
inline void send(nng_ctx c, nng_aio* a) noexcept { nng_ctx_send(c, a); }
inline void receive(nng_socket s, nng_aio* a) noexcept { nng_socket_recv(s, a); }
inline void receive(nng_ctx c, nng_aio* a) noexcept { nng_ctx_recv(c, a); }
inline int subscribe(nng_socket s, Input t) noexcept { return nng_sub0_socket_subscribe(s, t.data(), t.size()); }
inline int subscribe(nng_ctx c, Input t) noexcept { return nng_sub0_ctx_subscribe(c, t.data(), t.size()); }
inline int unsubscribe(nng_socket s, Input t) noexcept { return nng_sub0_socket_unsubscribe(s, t.data(), t.size()); }
inline int unsubscribe(nng_ctx c, Input t) noexcept { return nng_sub0_ctx_unsubscribe(c, t.data(), t.size()); }

template <class T>
struct Async;

// One for a Socket and all its Contexts. Knows every operation that has begun, but for a dial. The timer of NNG can
// reach for the context or socket of an operation even after its result is known, so both must live until
// nng_aio_free has returned: it waits for the timer.
struct Gate {
    struct Running {
        nng_aio* aio;
        const void* owner;     // the State
        bool finished = false; // asynchronous, and its done() has run: nobody else will free it
        bool freeing = false;
        int stopping = 0; // how many stop() are using aio
    };
    using Entry = std::list<Running>::iterator;

    std::mutex mutex; // for everything here; the functions below get it locked and unlock it while they wait
    std::condition_variable changed;
    bool closed = false;
    std::list<Running> running; // receives before sends, see State::add

    void release(Entry i, std::unique_lock<std::mutex>& lock)
    {
        i->freeing = true;
        changed.wait(lock, [&] { return i->stopping == 0; });
        lock.unlock();
        nng_aio_free(i->aio);
        lock.lock();
        running.erase(i);
        changed.notify_all();
    }

    // Frees what is finished; owner nullptr: of all.
    void sweep(const void* owner, std::unique_lock<std::mutex>& lock)
    {
        for (auto i = running.begin(); i != running.end();) {
            if (i->finished && !i->freeing && (!owner || i->owner == owner)) {
                release(i, lock);
                i = running.begin(); // the list may have changed
            } else {
                ++i;
            }
        }
    }

    // Ends all operations and waits until they are freed. No new ones may begin: `closed` is set already.
    void stop(const void* owner, std::unique_lock<std::mutex>& lock)
    {
        for (auto i = running.begin(); i != running.end(); ++i) {
            if (i->freeing || (owner && i->owner != owner))
                continue;
            ++i->stopping;
            lock.unlock();
            nng_aio_stop(i->aio); // waits for its done()
            lock.lock();
            --i->stopping;
            changed.notify_all();
        }
        sweep(owner, lock);
        changed.wait(lock, [&] {
            return std::none_of(running.begin(), running.end(),
                                [&](const Running& r) { return !owner || r.owner == owner; });
        });
    }
};

// Only close() stops an operation.
inline int resultOf(nng_aio* a) noexcept
{
    const int e = nng_aio_result(a);
    return e == NNG_ESTOPPED ? static_cast<int>(NNG_ECLOSED) : e;
}

// Whether a send that has ended gave the message to NNG. One that was stopped may have done it just before.
inline bool tookMessage(nng_aio* a) noexcept
{
    const int e = nng_aio_result(a);
    return e == 0 || (e == NNG_ESTOPPED && !nng_aio_get_msg(a));
}

} // namespace detail

// Owns one message; move-only. Empty after a move from it, and after a send that took it.
class Message {
public:
    Message() = default;

    // Copies the bytes. Like a std::string, throws std::bad_alloc.
    explicit Message(Input data)
    {
        nng_msg* m = nullptr;
        if (nng_msg_alloc(&m, data.size()) != 0)
            throw std::bad_alloc();
        msg_.reset(m);
        if (!data.empty())
            std::memcpy(nng_msg_body(m), data.data(), data.size());
    }

    // The content, whole. Valid as long as the message.
    span<const std::uint8_t> bytes() const noexcept
    {
        return {static_cast<const std::uint8_t*>(msg_ ? nng_msg_body(msg_.get()) : nullptr), size()};
    }
    std::string_view text() const noexcept { return {reinterpret_cast<const char*>(bytes().data()), size()}; }
    std::size_t size() const noexcept { return msg_ ? nng_msg_len(msg_.get()) : 0; }

private:
    template <class>
    friend class Endpoint;
    template <class>
    friend struct detail::Async;
    std::unique_ptr<nng_msg, detail::Free> msg_;
};

namespace detail {

// One asynchronous operation. Owns itself: done() runs once on a thread of NNG, whatever happens to the socket.
template <class T>
struct Async {
    std::promise<Result<T>> promise;
    Message message;            // to send
    std::function<void()> sent; // after a send, before its result is known
    std::shared_ptr<Gate> gate;
    Gate::Entry entry;
    nng_aio* aio = nullptr;

    static void done(void* arg) noexcept
    {
        const std::unique_ptr<Async> self(static_cast<Async*>(arg));
        if (self->sent)
            self->sent();
        try {
            self->promise.set_value(self->result());
        } catch (...) { // std::bad_alloc; must not pass through C
            self->promise.set_exception(std::current_exception());
        }
        const auto keep = self->gate; // longer than the lock
        const std::lock_guard<std::mutex> lock(keep->mutex);
        self->entry->finished = true; // freed by the next operation or by close(): here it would wait for itself
    }

    Result<T> result()
    {
        const int e = resultOf(aio);
        if constexpr (std::is_void_v<T>) {
            if (tookMessage(aio))
                static_cast<void>(message.msg_.release()); // NNG owns it now
            return check(e);
        } else {
            if (e != 0)
                return fail(e);
            Message m;
            m.msg_.reset(nng_aio_get_msg(aio));
            return m;
        }
    }
};

} // namespace detail

// What a Socket and a Context have in common. Several threads may use one object at once, but for moving it; it may
// be closed or destroyed while others wait in it. After a move from it every call gives errc::closed.
template <class Id>
class Endpoint {
public:
    Endpoint(Endpoint&&) noexcept = default;
    Endpoint& operator=(Endpoint&& o) noexcept
    {
        if (this != &o) {
            close();
            state_ = std::move(o.state_);
        }
        return *this;
    }
    ~Endpoint() { close(); }

    // Ends every wait on it, in any thread, with errc::closed; so does the destructor. Later calls give
    // errc::closed too. Messages that NNG has not sent yet are lost. The send of a Req that waits beside a receive
    // ends with errc::canceled.
    void close() noexcept
    {
        if (state_)
            state_->close();
    }

    // Copies the data and sends it as one message. OK means that NNG took the message, not that anybody received
    // it. Errors: timed_out (nobody is ready to take it), not_supported (a protocol that only receives), state
    // (Rep and Respondent: no question to answer, or the last answer still waits for a slow peer), canceled (Req: a
    // newer question took its place), closed. Throws std::bad_alloc.
    [[nodiscard]] Result<void> send(Input data, Timeout timeout = forever) { return send(Message(data), timeout); }

    // The same without a copy. After an error the message is still yours, unchanged. But a Rep or Respondent cannot
    // try again after timed_out: for NNG that question is answered.
    [[nodiscard]] Result<void> send(Message&& message, Timeout timeout = forever)
    {
        if (!message.msg_)
            return empty();
        Aio aio = makeAio(forSend(timeout));
        if (!aio)
            return detail::fail(errc::no_memory);
        const auto state = state_;
        detail::Gate::Entry entry;
        if (const int e = startSend(message, aio.get(), entry))
            return detail::fail(e);
        nng_aio_wait(aio.get()); // from here on nothing of *this may be used: it may be gone
        state->sent(aio.get());
        const int e = detail::resultOf(aio.get());
        if (detail::tookMessage(aio.get()))
            static_cast<void>(message.msg_.release()); // NNG owns it now
        state->free(std::move(aio), entry);
        return detail::check(e);
    }

    // Waits for one message and gives it whole, whatever its size. Errors: timed_out, not_supported (a protocol
    // that only sends), state (Req and Surveyor: no question is open; Req, Rep and Respondent: another receive
    // waits already), connection_reset (Req that must not ask again), closed.
    // Req and Surveyor: timed_out also ends the question, and its late answers are dropped; ask again. Only a
    // timeout of 0 ms leaves it open. A Surveyor waits at most until its survey ends.
    [[nodiscard]] Result<Message> receive(Timeout timeout = forever)
    {
        const auto state = state_;
        Aio aio = makeAio(timeout);
        if (!aio)
            return detail::fail(errc::no_memory);
        detail::Gate::Entry entry;
        if (const int e = startReceive(aio.get(), entry))
            return detail::fail(e);
        nng_aio_wait(aio.get()); // from here on nothing of *this may be used: it may be gone
        const int e = detail::resultOf(aio.get());
        Message m;
        if (e == 0)
            m.msg_.reset(nng_aio_get_msg(aio.get()));
        state->free(std::move(aio), entry);
        if (e != 0)
            return detail::fail(e);
        return m;
    }

    // The same without waiting: the future gets the result, errc::closed too when the object is closed or
    // destroyed first. Dropping the future does not stop the operation: a message that then comes is lost.
    [[nodiscard]] std::future<Result<Message>> receiveAsync(Timeout timeout = forever)
    {
        return async<Message>(Message(), timeout, [this](auto& op) { return startReceive(op.aio, op.entry); });
    }

    // After an error the message is gone. Of several at once NNG does not promise the order.
    [[nodiscard]] std::future<Result<void>> sendAsync(Message&& message, Timeout timeout = forever)
    {
        if (!message.msg_) {
            std::promise<Result<void>> p;
            p.set_value(empty());
            return p.get_future();
        }
        return async<void>(std::move(message), forSend(timeout),
                           [this](auto& op) {
                               op.sent = [state = state_, aio = op.aio] { state->sent(aio); };
                               return startSend(op.message, op.aio, op.entry);
                           });
    }

    // Sub only (others: not_supported): messages that begin with these bytes; "" is every message. Without a
    // subscription nothing arrives.
    [[nodiscard]] Result<void> subscribe(Input prefix)
    {
        return detail::check(start([&](Id id) { return detail::subscribe(id, prefix); }));
    }
    // Errors: not_found (no such subscription).
    [[nodiscard]] Result<void> unsubscribe(Input prefix)
    {
        return detail::check(start([&](Id id) { return detail::unsubscribe(id, prefix); }));
    }

protected:
    using Aio = std::unique_ptr<nng_aio, detail::Free>;

    struct State {
        const Id id;
        const Protocol protocol;
        const std::shared_ptr<detail::Gate> gate;
        bool closed = false;
        nng_aio* sending = nullptr;                   // see startSend
        std::atomic<std::uint64_t> made{0}, ended{0}; // see Connections; NNG keeps the address of this State

        State(Id i, Protocol p, std::shared_ptr<detail::Gate> g) noexcept : id(i), protocol(p), gate(std::move(g)) {}

        void close() noexcept
        {
            std::unique_lock<std::mutex> lock(gate->mutex);
            closed = true;
            if constexpr (std::is_same_v<Id, nng_ctx>) {
                gate->stop(this, lock);
                if (!gate->closed) // a closed socket has closed its contexts itself
                    nng_ctx_close(id);
            } else {
                gate->closed = true;
                gate->stop(nullptr, lock);
                lock.unlock();
                nng_socket_close(id); // the second time NNG only says that it is closed
            }
        }

        // Runs f, a call that does not wait for a peer, wholly before the Socket closes or not at all: then it is
        // NNG_ECLOSED. When a send, receive or dial of NNG meets nng_socket_close halfway, it can wait for ever, and
        // a context, dialer or listener that is just being made, used or closed can be used after it was freed.
        template <class F>
        int start(F f)
        {
            const std::lock_guard<std::mutex> lock(gate->mutex);
            return closed || gate->closed ? static_cast<int>(NNG_ECLOSED) : f();
        }

        void sent(nng_aio* aio) noexcept
        {
            const std::lock_guard<std::mutex> lock(gate->mutex);
            if (sending == aio)
                sending = nullptr;
        }

        // For start(): before the operation begins. Throws std::bad_alloc.
        // Gate::stop goes from the front: NNG in a Debug build ends the process when the send of a Req is stopped
        // while a receive waits beside it.
        detail::Gate::Entry add(nng_aio* aio, bool receives)
        {
            return gate->running.insert(receives ? gate->running.begin() : gate->running.end(), {aio, this});
        }

        // An operation that somebody waited for. By its entry: a new operation may have the address of a freed one.
        void free(Aio aio, detail::Gate::Entry entry) noexcept
        {
            std::unique_lock<std::mutex> lock(gate->mutex);
            static_cast<void>(aio.release());
            gate->release(entry, lock);
        }
    };

    Endpoint(Id id, Protocol protocol, std::shared_ptr<detail::Gate> gate)
        : state_(std::make_shared<State>(id, protocol, std::move(gate)))
    {
    }
    std::shared_ptr<State> state_; // shared with operations that wait; empty after a move

    // f(id) under the lock of close(); gives its code of NNG, or NNG_ECLOSED without calling it.
    template <class F>
    int start(F f) const
    {
        return state_ ? state_->start([&] { return f(state_->id); }) : static_cast<int>(NNG_ECLOSED);
    }

    Aio makeAio(Timeout timeout, void (*done)(void*) = nullptr, void* arg = nullptr) const noexcept
    {
        nng_aio* a = nullptr;
        if (nng_aio_alloc(&a, done, arg) != 0) // no_memory is its only error
            return nullptr;
        const nng_duration t = detail::toC(timeout, NNG_DURATION_INFINITE);
        nng_aio_set_timeout(a, t == 0 ? 1 : t);
        if (t == 0) // a deadline in the past; a Surveyor takes a timeout of 0 for "to the end of the survey"
            nng_aio_set_expire(a, 0);
        return Aio(a);
    }

private:
    // With 0 ms NNG never sends from these two, also when nothing is in the way.
    Timeout forSend(Timeout t) const noexcept
    {
        if (state_ && (state_->protocol == Protocol::Bus || state_->protocol == Protocol::Respondent))
            return std::max<Timeout>(t, Timeout(1));
        return t;
    }

    // These two: 0, or the error when the operation has not begun.
    int startReceive(nng_aio* aio, detail::Gate::Entry& entry) const
    {
        return start([&](Id id) {
            entry = state_->add(aio, true);
            detail::receive(id, aio);
            return 0;
        });
    }

    int startSend(const Message& message, nng_aio* aio, detail::Gate::Entry& entry) const
    {
        // A message received from a Pair, or not sent by a Req, has a header, which Push and Pub would send as data.
        nng_msg_header_clear(message.msg_.get());
        nng_aio_set_msg(aio, message.msg_.get());
        return start([&](Id id) {
            // NNG ends the whole process when one Rep or Respondent has two answers that wait for a slow peer.
            // It waits as long as the operation still has its message.
            const bool answers = state_->protocol == Protocol::Rep || state_->protocol == Protocol::Respondent;
            if (answers && state_->sending && nng_aio_get_msg(state_->sending))
                return static_cast<int>(NNG_ESTATE);
            entry = state_->add(aio, false);
            if (answers)
                state_->sending = aio; // until State::sent
            detail::send(id, aio);
            return 0;
        });
    }

    template <class T, class Start>
    std::future<Result<T>> async(Message&& message, Timeout timeout, Start begin)
    {
        if (state_) {
            std::unique_lock<std::mutex> lock(state_->gate->mutex);
            state_->gate->sweep(state_.get(), lock);
        }
        auto op = std::make_unique<detail::Async<T>>();
        auto future = op->promise.get_future();
        Aio aio = makeAio(timeout, detail::Async<T>::done, op.get());
        if (!aio) {
            op->promise.set_value(detail::fail(errc::no_memory));
            return future;
        }
        op->aio = aio.get();
        op->message = std::move(message);
        op->gate = state_ ? state_->gate : nullptr;
        if (const int e = begin(*op)) {
            op->promise.set_value(detail::fail(e));
            return future;
        }
        static_cast<void>(op.release()); // done() deletes it, maybe it already has
        static_cast<void>(aio.release()); // the Gate frees it
        return future;
    }

    static unexpected<Error> empty()
    {
        return detail::fail(errc::invalid, "the message is empty: it was moved from or already sent");
    }
};

// One of several independent conversations on one Socket: with a context for each, a Req asks many questions at
// once and a Rep answers many. A Context of a Sub has its own subscriptions and buffer, and none at first.
// Closed together with its Socket; its calls then give errc::closed.
class Context : public Endpoint<nng_ctx> {
    friend class Socket;
    using Endpoint::Endpoint;
};

// Owns an nng_socket; move-only.
class Socket : public Endpoint<nng_socket> {
public:
    // Errors: not_supported and invalid (a setting; the message names it), invalid (no such protocol), no_memory.
    static Result<Socket> open(Protocol protocol, const Settings& settings = {})
    {
        if (settings.maxMessageSize == 0)
            return detail::fail(errc::invalid, "maxMessageSize is 0");
        if (const int e = detail::init())
            return detail::fail(e);
        nng_socket id{};
        if (const int e = opener(protocol)(&id))
            return detail::fail(e);
        Socket s(id, protocol, std::make_shared<detail::Gate>());
        if (auto r = s.apply(settings); !r)
            return unexpected<Error>(std::move(r.error()));
        for (const auto event : {NNG_PIPE_EV_ADD_POST, NNG_PIPE_EV_REM_POST})
            if (const int e = nng_pipe_notify(id, event, count, s.state_.get()))
                return detail::fail(e);
        return s;
    }

    // Accepts connections: "tcp://127.0.0.1:5555", "ipc:///tmp/name" (a file, on Windows too),
    // "inproc://name". Without a host ("tcp://:5555") it is open to every network interface.
    // Gives the address it listens on, for port 0 with the port the system chose: with a host, ready for dial().
    // Errors: address_in_use, address_invalid, invalid, not_supported (an unknown scheme).
    [[nodiscard]] Result<std::string> listen(std::string_view url)
    {
        if (url.find('\0') != url.npos)
            return nul();
        std::string text(url);
        const int e = start([&](nng_socket id) -> int {
            nng_listener l{};
            const nng_url* bound = nullptr;
            if (const int failed = nng_listen(id, text.c_str(), &l, 0))
                return failed;
            if (const int failed = nng_listener_get_url(l, &bound)) // valid until the socket is closed
                return failed;
            text.resize(static_cast<std::size_t>(nng_url_sprintf(nullptr, 0, bound)) + 1);
            nng_url_sprintf(&text[0], text.size(), bound);
            text.pop_back(); // the NUL
            return 0;
        });
        if (e != 0)
            return detail::fail(e);
        return text;
    }

    // Connects, and waits until the first attempt ends; the system decides how long that takes. Later NNG connects
    // again by itself when the connection breaks. OK also when the peer then refuses: see connections().
    // Errors: connection_refused (nobody listens), address_invalid, invalid, not_supported (an unknown scheme),
    // closed.
    [[nodiscard]] Result<void> dial(std::string_view url)
    {
        if (url.find('\0') != url.npos)
            return nul();
        const Aio aio = makeAio(forever);
        if (!aio)
            return detail::fail(errc::no_memory);
        const std::string address(url);
        const auto state = state_;
        nng_dialer d{};
        if (const int e = start([&](nng_socket id) {
                const int failed = nng_dialer_create(&d, id, address.c_str());
                if (failed == 0)
                    nng_dialer_start_aio(d, NNG_FLAG_NONBLOCK, aio.get()); // the result goes to aio, as in nng_dial
                return failed;
            }))
            return detail::fail(e);
        nng_aio_wait(aio.get()); // from here on nothing of *this may be used: it may be gone
        int e = nng_aio_result(aio.get());
        if (e != 0 && state->start([&] { return nng_dialer_close(d); }) == NNG_ECLOSED)
            e = NNG_ECLOSED; // the socket has closed its dialers itself; NNG names several errors for that
        return detail::check(e);
    }

    // The same without waiting: tries in the background until somebody listens. Only a wrong address is an error.
    [[nodiscard]] Result<void> dialInBackground(std::string_view url)
    {
        if (url.find('\0') != url.npos)
            return nul();
        const std::string address(url);
        return detail::check(
            start([&](nng_socket id) { return nng_dial(id, address.c_str(), nullptr, NNG_FLAG_NONBLOCK); }));
    }

    // Errors: not_supported (Pair, Pub, Push, Pull and Bus have no contexts).
    Result<Context> context()
    {
        nng_ctx c{};
        if (const int e = start([&](nng_socket id) { return nng_ctx_open(&c, id); }))
            return detail::fail(e);
        return Context(c, state_->protocol, state_->gate);
    }

    // For example a Pub that waits for its first subscriber: made > 0. After a move from the Socket: zeros.
    Connections connections() const noexcept
    {
        return state_ ? Connections{state_->made, state_->ended} : Connections{};
    }

private:
    using Endpoint::Endpoint;

    static void count(nng_pipe, nng_pipe_ev event, void* arg) noexcept
    {
        auto& s = *static_cast<State*>(arg);
        ++(event == NNG_PIPE_EV_ADD_POST ? s.made : s.ended);
    }

    Result<void> apply(const Settings& s)
    {
        const auto check = [](int e, const char* option) -> Result<void> {
            if (e == 0)
                return {};
            const auto code = make_error_code(static_cast<errc>(e));
            return unexpected<Error>(Error{code, std::string(option) + ": " + code.message()});
        };
        auto r = check(nng_socket_set_size(state_->id, NNG_OPT_RECVMAXSZ, s.maxMessageSize), "maxMessageSize");
        // NNG takes these two from every protocol, also where they do nothing.
        const auto p = state_->protocol;
        const bool both = p == Protocol::Pair || p == Protocol::Bus;
        if (r && s.receiveBuffer && !both && p != Protocol::Sub)
            r = check(NNG_ENOTSUP, "receiveBuffer");
        if (r && s.sendBuffer && !both && p != Protocol::Pub && p != Protocol::Push)
            r = check(NNG_ENOTSUP, "sendBuffer");
        if (r && s.receiveBuffer)
            r = check(nng_socket_set_int(state_->id, NNG_OPT_RECVBUF, *s.receiveBuffer), "receiveBuffer");
        if (r && s.sendBuffer)
            r = check(nng_socket_set_int(state_->id, NNG_OPT_SENDBUF, *s.sendBuffer), "sendBuffer");
        if (r && s.preferNew)
            r = check(nng_socket_set_bool(state_->id, NNG_OPT_SUB_PREFNEW, *s.preferNew), "preferNew");
        const auto time = [&](const std::optional<Timeout>& t, const char* name, const char* option, int tooLong) {
            if (r && t)
                r = check(nng_socket_set_ms(state_->id, name, detail::toC(*t, tooLong)), option);
        };
        // Only here, before any message: with a question on its way, switching resendTime on or off makes NNG free
        // the question twice or never. "Infinite" would end every survey at once.
        time(s.resendTime, NNG_OPT_REQ_RESENDTIME, "resendTime", NNG_DURATION_INFINITE);
        if (s.resendTime && *s.resendTime <= Timeout(detail::longest)) // how often NNG looks for what to ask again
            time(s.resendTime, NNG_OPT_REQ_RESENDTICK, "resendTime", detail::longest);
        time(s.surveyTime, NNG_OPT_SURVEYOR_SURVEYTIME, "surveyTime", detail::longest);
        // Half: NNG doubles the time before it compares it with the maximum.
        time(s.reconnectMin, NNG_OPT_RECONNMINT, "reconnectMin", detail::longest / 2);
        time(s.reconnectMax, NNG_OPT_RECONNMAXT, "reconnectMax", detail::longest / 2);
        return r;
    }

    static unexpected<Error> nul() { return detail::fail(errc::address_invalid, "the address has a NUL inside"); }

    static int (*opener(Protocol p) noexcept)(nng_socket*)
    {
        switch (p) {
        case Protocol::Pair: return nng_pair1_open;
        case Protocol::Pub: return nng_pub0_open;
        case Protocol::Sub: return nng_sub0_open;
        case Protocol::Req: return nng_req0_open;
        case Protocol::Rep: return nng_rep0_open;
        case Protocol::Push: return nng_push0_open;
        case Protocol::Pull: return nng_pull0_open;
        case Protocol::Bus: return nng_bus0_open;
        case Protocol::Surveyor: return nng_surveyor0_open;
        case Protocol::Respondent: return nng_respondent0_open;
        }
        return [](nng_socket*) -> int { return NNG_EINVAL; }; // a number cast to Protocol
    }
};

}} // namespace nng::cxx23 or nng::cxx17
