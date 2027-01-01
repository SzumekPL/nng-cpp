// Compares the wrapper with raw NNG: one end is the wrapper, the other raw C, in both directions, and the same
// wrong calls must give the same code. Only loopback, ipc and inproc, ports from the system, no time limits.
#undef NDEBUG
#include <nng.hpp>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN // else `small` is a macro
#include <windows.h>
#endif

using namespace nng;
using namespace std::chrono_literals;

// NNG itself loses a TCP connection that is made just while its socket is closed; raw C does the same.
extern "C" const char* __lsan_default_suppressions();
extern "C" const char* __lsan_default_suppressions() { return "leak:nni_tcp_dial\n"; }

// A buffer is not text, a pointer has no size, and a Message is moved, not copied.
static_assert(!std::is_constructible_v<Input, char (&)[4]> && !std::is_constructible_v<Input, const char*>);
static_assert(std::is_constructible_v<Input, const char (&)[4]> && std::is_constructible_v<Input, std::string>);
static_assert(!std::is_copy_constructible_v<Message> && !std::is_copy_constructible_v<Socket> &&
              !std::is_copy_constructible_v<Context>);
static_assert(std::is_nothrow_move_constructible_v<Socket> && std::is_nothrow_move_assignable_v<Context>);

namespace {

std::atomic<int> progress{0};

const struct {
    Protocol protocol;
    int (*open)(nng_socket*);
} all[] = {{Protocol::Pair, nng_pair1_open},   {Protocol::Pub, nng_pub0_open},
           {Protocol::Sub, nng_sub0_open},     {Protocol::Req, nng_req0_open},
           {Protocol::Rep, nng_rep0_open},     {Protocol::Push, nng_push0_open},
           {Protocol::Pull, nng_pull0_open},   {Protocol::Bus, nng_bus0_open},
           {Protocol::Surveyor, nng_surveyor0_open}, {Protocol::Respondent, nng_respondent0_open}};

template <class T>
int code(const Result<T>& r) { return r ? 0 : r.error().code.value(); }

Socket open(Protocol p, const Settings& s = {}) { return orThrow(Socket::open(p, s)); }

std::string bytesOf(nng_msg* m)
{
    std::string text(static_cast<const char*>(nng_msg_body(m)), nng_msg_len(m));
    nng_msg_free(m);
    return text;
}

struct Raw { // a raw C socket
    explicit Raw(int (*open)(nng_socket*))
    {
        assert(nng_init(nullptr) == 0 && open(&s) == 0);
        assert(nng_socket_set_ms(s, NNG_OPT_RECONNMINT, 10) == 0);
    }
    ~Raw() { nng_socket_close(s); }
    void dial(const std::string& url) { assert(nng_dial(s, url.c_str(), nullptr, 0) == 0); }
    std::string listen(const std::string& url)
    {
        nng_listener l{};
        assert(nng_listen(s, url.c_str(), &l, 0) == 0);
        int port = 0;
        if (nng_listener_get_int(l, NNG_OPT_BOUND_PORT, &port) != 0)
            return url;
        return url.substr(0, url.rfind(':') + 1) + std::to_string(port);
    }
    int send(std::string_view text) { return nng_send(s, text.data(), text.size(), 0); }
    std::string recv()
    {
        nng_msg* m = nullptr;
        assert(nng_recvmsg(s, &m, 0) == 0);
        return bytesOf(m);
    }
    nng_socket s{};
};

template <class F>
void until(F done) // no time limit of its own: the watchdog in main() ends a test that hangs
{
    while (!done())
        std::this_thread::sleep_for(1ms);
}

void spin(int n)
{
    for (std::atomic<int> k{0}; k < n; ++k) {}
}

std::string unique()
{
    static const auto id = std::to_string(std::random_device{}());
    static int n = 0;
    return "nng-cpp-" + id + "-" + std::to_string(++n);
}
std::string ipc() { return "ipc://" + (std::filesystem::temp_directory_path() / unique()).generic_string(); }
std::string inproc() { return "inproc://" + unique(); }
const std::string tcp = "tcp://127.0.0.1:0";

const std::string samples[] = {"", "x", std::string("a\0b\0", 4), std::string(1023, 'q'), std::string(3u << 20, 'z')};

// Each protocol with its partner, wrapper to C and C to wrapper, over each transport.
void sameMessages()
{
    const struct {
        Protocol sender, receiver;
        bool answers;
    } pairs[] = {{Protocol::Pair, Protocol::Pair, true},  {Protocol::Req, Protocol::Rep, true},
                 {Protocol::Surveyor, Protocol::Respondent, true}, {Protocol::Bus, Protocol::Bus, true},
                 {Protocol::Pub, Protocol::Sub, false},   {Protocol::Push, Protocol::Pull, false}};
    const auto raw = [](Protocol p) { return all[static_cast<int>(p)].open; };
    for (const auto& p : pairs) {
        for (const std::string& url : {tcp, ipc(), inproc()}) {
            { // the wrapper sends
                Settings slow;
                if (p.sender == Protocol::Surveyor)
                    slow.surveyTime = forever;
                auto s = open(p.sender, slow);
                Raw r(raw(p.receiver));
                if (p.receiver == Protocol::Sub)
                    assert(nng_sub0_socket_subscribe(r.s, nullptr, 0) == 0);
                r.dial(orThrow(s.listen(url)));
                until([&] { return s.connections().made == 1; });
                for (const auto& text : samples) {
                    orThrow(s.send(text));
                    assert(r.recv() == text);
                    if (p.answers) {
                        assert(r.send("re:" + text) == 0);
                        assert(orThrow(s.receive()).text() == "re:" + text);
                    }
                }
            }
            { // the wrapper receives
                Raw s(raw(p.sender));
                if (p.sender == Protocol::Surveyor)
                    assert(nng_socket_set_ms(s.s, NNG_OPT_SURVEYOR_SURVEYTIME, 100000000) == 0);
                std::atomic<int> made{0};
                assert(nng_pipe_notify(s.s, NNG_PIPE_EV_ADD_POST,
                                       [](nng_pipe, nng_pipe_ev, void* n) { ++*static_cast<std::atomic<int>*>(n); },
                                       &made) == 0);
                auto r = open(p.receiver);
                if (p.receiver == Protocol::Sub)
                    orThrow(r.subscribe(""));
                orThrow(r.dial(s.listen(url)));
                until([&] { return made == 1; });
                for (const auto& text : samples) {
                    assert(s.send(text) == 0);
                    const auto got = orThrow(r.receive());
                    assert(got.text() == text && got.size() == text.size() && got.bytes().size() == text.size());
                    if (p.answers) {
                        orThrow(r.send("re:" + text));
                        assert(s.recv() == "re:" + text);
                    }
                }
                nng_socket_close(s.s); // before `made` goes
            }
            ++progress;
        }
    }
}

// The same wrong call on a wrapped and on a raw socket.
void sameErrors()
{
    for (const auto& p : all) {
        auto s = open(p.protocol);
        Raw c(p.open);
        // Deliberate difference: a wait of 0 ms is timed_out here, NNG_EAGAIN with NNG_FLAG_NONBLOCK in C.
        const auto same = [](int fromC) { return fromC == NNG_EAGAIN ? static_cast<int>(NNG_ETIMEDOUT) : fromC; };

        nng_msg* m = nullptr;
        for (const auto t : {0ms, -5ms, std::chrono::milliseconds::min()})
            assert(code(s.receive(t)) == same(nng_recvmsg(c.s, &m, NNG_FLAG_NONBLOCK)) && !s.receive(t));

        const int sent = code(s.send("hi", 0ms));
        const int sentC = nng_send(c.s, "hi", 2, NNG_FLAG_NONBLOCK);
        if (p.protocol == Protocol::Bus) // deliberate: in C a Bus never sends without waiting
            assert(sent == 0 && sentC == NNG_EAGAIN);
        else if (p.protocol == Protocol::Respondent) // deliberate: C hides what is wrong
            assert(sent == NNG_ESTATE && sentC == NNG_EAGAIN && c.send("hi") == NNG_ESTATE);
        else
            assert(sent == same(sentC));

        assert(code(s.subscribe("x")) == nng_sub0_socket_subscribe(c.s, "x", 1));
        assert(code(s.unsubscribe("y")) == nng_sub0_socket_unsubscribe(c.s, "y", 1));
        assert(code(s.unsubscribe("x")) == nng_sub0_socket_unsubscribe(c.s, "x", 1));
        nng_ctx id{};
        assert(code(s.context()) == nng_ctx_open(&id, c.s));

        // Not here: "tcp://" is a valid address in NNG, any port on every network interface.
        for (const char* url : {"", "tcp", "nosuch://x", "tcp://127.0.0.1:99999", "tcp://127.0.0.1:x",
                                "tcp://127.0.0.1:-1", "ws://127.0.0.1:0", "tls+tcp://127.0.0.1:0", "udp://127.0.0.1:0"}) {
            assert(!s.listen(url) && code(s.listen(url)) == nng_listen(c.s, url, nullptr, 0));
            assert(!s.dial(url) && code(s.dial(url)) == nng_dial(c.s, url, nullptr, 0));
            assert(code(s.dialInBackground(url)) == nng_dial(c.s, url, nullptr, NNG_FLAG_NONBLOCK));
        }
        const auto nobody = s.dial(inproc());
        assert(nobody.error().code == std::errc::connection_refused && nobody.error().code == errc::connection_refused);
        assert(nng_dial(c.s, inproc().c_str(), nullptr, 0) == NNG_ECONNREFUSED);
        const std::string missing = ipc();
        assert(!s.dial(missing) && code(s.dial(missing)) == nng_dial(c.s, missing.c_str(), nullptr, 0));

        // Deliberate: C would stop at the NUL and use another address.
        const std::string_view nul("inproc://a\0b", 12);
        assert(s.listen(nul).error().code == errc::address_invalid && s.dial(nul).error().code == errc::address_invalid &&
               s.dialInBackground(nul).error().code == errc::address_invalid);

        for (const std::string& any : {tcp, ipc(), inproc()}) {
            const std::string url = orThrow(s.listen(any));
            const auto taken = open(Protocol::Pair).listen(url);
            assert(taken.error().code == std::errc::address_in_use);
            assert(nng_listen(c.s, url.c_str(), nullptr, 0) == NNG_EADDRINUSE);
        }
        ++progress;
    }
    assert(Socket::open(static_cast<Protocol>(99)).error().code == std::errc::invalid_argument);
}

void addresses()
{
    auto s = open(Protocol::Pair);
    const std::string v4 = orThrow(s.listen(tcp));
    assert(v4.rfind("tcp://127.0.0.1:", 0) == 0 && v4.substr(16) != "0" && std::stoi(v4.substr(16)) > 0);
    assert(orThrow(open(Protocol::Pair).listen("tcp4://127.0.0.1:0")).rfind("tcp4://127.0.0.1:", 0) == 0);
    if (const auto v6 = open(Protocol::Pair).listen("tcp://[::1]:0")) // a machine without IPv6 refuses
        assert(v6->rfind("tcp://[::1]:", 0) == 0 && v6->back() != ':' && *v6 != "tcp://[::1]:0");
    const std::string name = inproc(), file = ipc();
    assert(orThrow(s.listen(name)) == name && orThrow(s.listen(file)) == file);
}

void settings()
{
    const auto fails = [](Protocol p, const Settings& s, errc e, const char* name) {
        const auto r = Socket::open(p, s);
        return !r && r.error().code == e && r.error().message.find(name) == 0;
    };
    Settings s;
    s.maxMessageSize = 0;
    assert(fails(Protocol::Pair, s, errc::invalid, "maxMessageSize"));
    s = {};
    s.receiveBuffer = -1;
    assert(fails(Protocol::Pair, s, errc::invalid, "receiveBuffer: "));
    s.receiveBuffer = 8193;
    assert(fails(Protocol::Pair, s, errc::invalid, "receiveBuffer: "));
    s = {};
    s.receiveBuffer = 10; // C takes it and does nothing
    assert(fails(Protocol::Pull, s, errc::not_supported, "receiveBuffer: "));
    s = {};
    s.sendBuffer = 10;
    assert(fails(Protocol::Req, s, errc::not_supported, "sendBuffer: "));
    s.sendBuffer = 8193;
    assert(fails(Protocol::Push, s, errc::invalid, "sendBuffer: "));
    s = {};
    s.preferNew = true;
    assert(fails(Protocol::Pub, s, errc::not_supported, "preferNew: "));
    s = {};
    s.resendTime = 1s;
    assert(fails(Protocol::Surveyor, s, errc::not_supported, "resendTime: "));
    s = {};
    s.surveyTime = 1s;
    assert(fails(Protocol::Req, s, errc::not_supported, "surveyTime: "));

    // A Push without a peer takes exactly sendBuffer messages.
    s = {};
    s.sendBuffer = 2;
    s.reconnectMin = 5ms;
    s.reconnectMax = forever;
    auto push = open(Protocol::Push, s);
    orThrow(push.send("1", 0ms));
    orThrow(push.send("2", 0ms));
    assert(push.send("3", 0ms).error().code == std::errc::timed_out);
    Raw pull(nng_pull0_open);
    pull.dial(orThrow(push.listen(tcp)));
    assert(pull.recv() == "1" && pull.recv() == "2");

    // A survey that never ends, and one that has ended.
    s = {};
    s.surveyTime = forever;
    auto survey = open(Protocol::Surveyor, s);
    Raw respondent(nng_respondent0_open);
    respondent.dial(orThrow(survey.listen(inproc())));
    until([&] { return survey.connections().made == 1; });
    orThrow(survey.send("?"));
    assert(survey.receive(0ms).error().code == errc::timed_out); // deliberate: in C this waits until the survey ends
    assert(respondent.recv() == "?" && respondent.send("!") == 0);
    assert(orThrow(survey.receive()).text() == "!"); // 0 ms left the survey open
    assert(survey.receive(1ms).error().code == errc::timed_out);
    assert(survey.receive(0ms).error().code == errc::state); // 1 ms ended it, as in C
    s.surveyTime = 1ms;
    auto brief = open(Protocol::Surveyor, s);
    orThrow(brief.send("?"));
    until([&] { return brief.receive().error().code == errc::state; });
}

// Contexts, and what a Sub with a full buffer drops.
void pubSub()
{
    for (const bool preferNew : {true, false}) {
        Settings two;
        two.receiveBuffer = 2;
        two.preferNew = preferNew;
        auto sub = open(Protocol::Sub, two);
        auto end = orThrow(sub.context()); // sees each message after `sub` does
        orThrow(sub.subscribe(std::string_view("a\0", 2)));
        orThrow(end.subscribe("end"));
        Raw pub(nng_pub0_open);
        orThrow(sub.dial(pub.listen(tcp)));
        until([&] { pub.send("end"); return end.receive(1ms).has_value(); }); // the subscriber is there
        for (const char n : {'1', '2', '3', '4'})
            pub.send(std::string("a\0", 2) + n);
        pub.send("a-other");
        pub.send("end now");
        while (orThrow(end.receive()).text() != "end now") {}
        const std::string first(1, preferNew ? '3' : '1'), second(1, preferNew ? '4' : '2');
        assert(orThrow(sub.receive(0ms)).text() == std::string("a\0", 2) + first);
        assert(orThrow(sub.receive(0ms)).text() == std::string("a\0", 2) + second);
        assert(sub.receive(0ms).error().code == errc::timed_out);

        orThrow(sub.unsubscribe(std::string_view("a\0", 2)));
        assert(sub.unsubscribe(std::string_view("a\0", 2)).error().code == errc::not_found);
        pub.send(std::string("a\0", 2) + "5");
        pub.send("end again");
        assert(orThrow(end.receive()).text() == "end again");
        assert(sub.receive(0ms).error().code == errc::timed_out);
    }
}

// Several questions at once on one Req, answered in another order by one Rep; both ends wrapped, then one raw.
void contexts()
{
    auto rep = open(Protocol::Rep);
    auto req = open(Protocol::Req);
    orThrow(req.dial(orThrow(rep.listen(tcp))));
    std::vector<Context> asking, answering;
    for (int i = 0; i < 4; ++i) {
        asking.push_back(orThrow(req.context()));
        answering.push_back(orThrow(rep.context()));
        orThrow(asking.back().send(std::to_string(i)));
    }
    std::vector<Message> questions;
    for (auto& c : answering)
        questions.push_back(orThrow(c.receive()));
    for (std::size_t i = answering.size(); i-- > 0;)
        orThrow(answering[i].send("answer " + std::string(questions[i].text())));
    for (int i = 0; i < 4; ++i)
        assert(orThrow(asking[static_cast<std::size_t>(i)].receive()).text() == "answer " + std::to_string(i));

    Raw c(nng_req0_open);
    nng_ctx id{};
    c.dial(orThrow(rep.listen(tcp)));
    assert(nng_ctx_open(&id, c.s) == 0);
    nng_msg* m = nullptr;
    assert(nng_msg_alloc(&m, 0) == 0 && nng_msg_append(m, "raw", 3) == 0 && nng_ctx_sendmsg(id, m, 0) == 0);
    assert(orThrow(answering[0].receive()).text() == "raw");
    orThrow(answering[0].send("ok"));
    assert(nng_ctx_recvmsg(id, &m, 0) == 0 && bytesOf(m) == "ok");

    // 0 ms leaves a question open, a longer wait that ends does not, as in C.
    orThrow(asking[2].send("slow"));
    assert(asking[2].receive(0ms).error().code == errc::timed_out);
    assert(orThrow(rep.receive()).text() == "slow");
    orThrow(rep.send("done", 0ms));
    assert(orThrow(asking[2].receive()).text() == "done");
    orThrow(asking[2].send("too slow"));
    assert(asking[2].receive(1ms).error().code == errc::timed_out);
    assert(asking[2].receive(1ms).error().code == errc::state);
    assert(orThrow(rep.receive()).text() == "too slow");

    // The state of each context is its own, and the same as in C.
    assert(answering[1].send("no question").error().code == errc::state);
    assert(asking[1].receive().error().code == errc::state);
    assert(asking[1].subscribe("").error().code == errc::not_supported);

    // Closing one context leaves the rest alone; the Socket closes all.
    asking[0].close();
    assert(asking[0].send("x").error().code == errc::closed && asking[0].receive().error().code == errc::closed);
    auto orphan = std::move(asking[1]);
    assert(asking[1].send("x").error().code == errc::closed); // moved from
    orThrow(orphan.send("still works"));
    { const auto gone = std::move(req); }
    assert(orphan.receive().error().code == errc::closed && orphan.send("x").error().code == errc::closed);
    assert(req.context().error().code == errc::closed);
}

// After an error the message is still ours, unchanged, and can go out through another socket.
void failedSends()
{
    auto push = open(Protocol::Push);
    Raw pull(nng_pull0_open);
    pull.dial(orThrow(push.listen(inproc())));
    for (const auto& p : all) {
        auto s = open(p.protocol);
        Message m("mine");
        const auto r = s.send(std::move(m), 1ms);
        const bool sends = p.protocol == Protocol::Pub || p.protocol == Protocol::Bus || p.protocol == Protocol::Surveyor;
        assert(r.has_value() == sends && m.text() == (sends ? "" : "mine"));
        if (sends) // these say OK with nobody there
            continue;
        s.close();
        assert(s.send(std::move(m)).error().code == errc::closed && m.text() == "mine");
        orThrow(push.send(std::move(m)));
        assert(pull.recv() == "mine" && m.size() == 0);
        assert(push.send(std::move(m)).error().code == errc::invalid);
        assert(push.sendAsync(std::move(m)).get().error().code == errc::invalid);
    }
    // A second question cancels the first, which is still waiting to be sent.
    auto req = open(Protocol::Req);
    Message first("first");
    std::atomic<bool> canceled{false};
    std::thread waiting([&] {
        assert(req.send(std::move(first)).error().code == errc::canceled);
        canceled = true;
    });
    until([&] { return !req.send("second", 1ms) && canceled; });
    waiting.join();
    assert(first.text() == "first");
}

// Deliberate fix: C puts the header of a message from a Pair in front of the text when Push or Pub sends it on.
void forwarding()
{
    Raw source(nng_pair1_open), push(nng_push0_open), pull(nng_pull0_open);
    auto pair = open(Protocol::Pair);
    auto wrapped = open(Protocol::Push);
    source.dial(orThrow(pair.listen(inproc())));
    pull.dial(orThrow(wrapped.listen(inproc())));
    assert(source.send("text") == 0);
    orThrow(wrapped.send(orThrow(pair.receive())));
    assert(pull.recv() == "text");

    Raw pairC(nng_pair1_open), pullC(nng_pull0_open), sourceC(nng_pair1_open);
    sourceC.dial(pairC.listen(inproc()));
    pullC.dial(push.listen(inproc()));
    assert(sourceC.send("text") == 0);
    nng_msg* m = nullptr;
    assert(nng_recvmsg(pairC.s, &m, 0) == 0 && nng_sendmsg(push.s, m, 0) == 0);
    assert(pullC.recv().size() == 8);
}

// A raw TCP connection.
struct Tcp {
    explicit Tcp(const std::string& url)
    {
        assert(nng_aio_alloc(&aio, nullptr, nullptr) == 0 && nng_stream_dialer_alloc(&dialer, url.c_str()) == 0);
        nng_stream_dialer_dial(dialer, aio);
        nng_aio_wait(aio);
        assert(nng_aio_result(aio) == 0);
        stream = static_cast<nng_stream*>(nng_aio_get_output(aio, 0));
    }
    ~Tcp()
    {
        nng_stream_free(stream);
        nng_stream_dialer_free(dialer);
        nng_aio_free(aio);
    }
    int run(void (*what)(nng_stream*, nng_aio*), void* data, std::size_t size)
    {
        nng_iov iov{data, size};
        nng_aio_set_iov(aio, 1, &iov);
        what(stream, aio);
        nng_aio_wait(aio);
        return nng_aio_result(aio);
    }
    void send(std::string data) { run(nng_stream_send, &data[0], data.size()); } // may fail: the peer hangs up early
    void untilClosed()
    {
        char buf[64];
        while (run(nng_stream_recv, buf, sizeof buf) == 0) {}
    }
    nng_aio* aio = nullptr;
    nng_stream_dialer* dialer = nullptr;
    nng_stream* stream = nullptr;
};

void hostilePeers()
{
    auto pull = open(Protocol::Pull);
    const std::string url = orThrow(pull.listen(tcp));
    const std::string hello("\0SP\0\0\x50\0\0", 8); // a Push
    const auto length = [](std::uint64_t n) {
        std::string s;
        for (int i = 56; i >= 0; i -= 8)
            s += static_cast<char>(n >> i);
        return s;
    };
    const Tcp mute(url); // says nothing, and must not stop the others
    for (const std::string& data :
         {std::string("GET / HTTP/1.1\r\n\r\n"), std::string(4096, '\xff'), std::string("\0SP\1\0\x50\0\0", 8),
          hello + length(~std::uint64_t{0}), hello + length(std::uint64_t{1} << 63), hello + length(std::uint64_t{1} << 40),
          hello + length((64u << 20) + 1)}) {
        Tcp t(url);
        t.send(data);
        t.untilClosed(); // NNG hangs up
        ++progress;
    }
    until([&] { return pull.connections().ended == 4; }); // those that sent a wrong length
    {
        const auto before = pull.connections().made;
        Tcp half(url);
        half.send(hello + length(100) + "only a part");
        until([&] { return pull.connections().made > before; });
    }
    { Tcp wrong(url); wrong.send(std::string("\0SP\0\0\x10\0\0", 8)); wrong.untilClosed(); } // a Pair
    Tcp good(url);
    good.send(hello + length(4) + "good");
    assert(orThrow(pull.receive()).text() == "good"); // and nothing of the rest
    assert(pull.receive(0ms).error().code == errc::timed_out);
    // The four, the half message and the refused Pair. One that ended at once may be missing in `made`.
    until([&] { return pull.connections().ended == 6; });
    assert(pull.connections().made >= 2 && pull.connections().made <= 6);
}

// A peer that asks and never reads the answers. In C a second answer that has to wait ends the whole process.
void deafPeers()
{
    const struct {
        Protocol protocol;
        char number; // of the peer's protocol, Req and Surveyor
    } both[] = {{Protocol::Rep, '\x30'}, {Protocol::Respondent, '\x62'}};
    for (const auto& b : both) {
        auto rep = open(b.protocol);
        Tcp deaf(orThrow(rep.listen(tcp)));
        const std::string question("\0\0\0\0\0\0\0\5\x80\0\0\1?", 13);
        deaf.send(std::string("\0SP\0\0", 5) + b.number + std::string("\0\0", 2));
        const std::string big(1u << 20, 'x');
        std::vector<std::future<Result<void>>> waiting;
        for (;;) { // until TCP takes no more, one answer is on its way and one waits
            deaf.send(question);
            assert(orThrow(rep.receive()).text() == "?");
            waiting.push_back(rep.sendAsync(Message(big)));
            if (waiting.back().wait_for(0s) != std::future_status::ready)
                continue;
            const auto r = waiting.back().get();
            waiting.pop_back();
            if (r)
                continue;
            assert(r.error().code == errc::state); // refused, and the question is still open
            Message mine("mine");
            if (const auto again = rep.send(std::move(mine)); !again) { // TCP may have taken some more meanwhile
                assert(again.error().code == errc::state && mine.text() == "mine");
                break;
            }
        }
        rep.close();
        for (auto& f : waiting) {
            const int e = code(f.get());
            assert(e == 0 || e == NNG_ECLOSED);
        }
        ++progress;
    }
    // After a send has ended, whatever its result, the next one may begin.
    auto rep = open(Protocol::Rep);
    Raw req(nng_req0_open);
    req.dial(orThrow(rep.listen(inproc())));
    for (int i = 0; i < 3; ++i) {
        assert(rep.send("nobody asked").error().code == errc::state);
        assert(req.send("?") == 0 && orThrow(rep.receive()).text() == "?");
        if (i == 1)
            orThrow(rep.sendAsync(Message("!")).get());
        else
            orThrow(rep.send("!"));
        assert(req.recv() == "!");
    }
}

void tooBig()
{
    for (const std::string& any : {tcp, ipc()}) {
        Settings small;
        small.maxMessageSize = 1000;
        auto pull = open(Protocol::Pull, small);
        Raw push(nng_push0_open);
        push.dial(orThrow(pull.listen(any)));
        assert(push.send(std::string(1000, 'x')) == 0);
        assert(orThrow(pull.receive()).size() == 1000);
        assert(pull.connections().ended == 0);
        assert(push.send(std::string(1001, 'y')) == 0); // C says OK to the sender
        until([&] { return pull.connections().ended == 1; });
        until([&] { return pull.connections().made == 2; }); // it connects again
        assert(push.send("next") == 0);
        assert(orThrow(pull.receive()).text() == "next");
    }
}

void peerLeaves()
{
    // A wait outlives a broken connection.
    auto pull = open(Protocol::Pull);
    const std::string url = orThrow(pull.listen(tcp));
    auto waiting = pull.receiveAsync();
    { auto first = open(Protocol::Push); orThrow(first.dial(url)); }
    until([&] { return pull.connections().ended == 1; });
    Raw second(nng_push0_open);
    second.dial(url);
    assert(second.send("late") == 0 && orThrow(waiting.get()).text() == "late");

    // Rep: an answer to somebody who has left is OK, as in C.
    auto rep = open(Protocol::Rep);
    const std::string service = orThrow(rep.listen(inproc()));
    {
        Raw req(nng_req0_open);
        req.dial(service);
        assert(req.send("?") == 0);
        assert(orThrow(rep.receive()).text() == "?");
    }
    until([&] { return rep.connections().ended == 1; });
    orThrow(rep.send("nobody reads this"));

    // Req: asks the next Rep again by itself, or with resendTime forever gives an error.
    for (const bool again : {true, false}) {
        Settings s;
        s.reconnectMin = 5ms;
        if (!again)
            s.resendTime = forever;
        auto req = open(Protocol::Req, s);
        const std::string where = inproc();
        auto broken = std::make_unique<Raw>(nng_rep0_open);
        broken->listen(where);
        orThrow(req.dial(where));
        orThrow(req.send("question"));
        assert(broken->recv() == "question");
        broken.reset();
        if (again) {
            Raw next(nng_rep0_open);
            next.listen(where);
            assert(next.recv() == "question" && next.send("answer") == 0);
            assert(orThrow(req.receive()).text() == "answer");
        } else {
            assert(req.receive().error().code == std::errc::connection_reset);
            assert(req.receive().error().code == errc::state);
        }
    }

    // resendTime: the same question again and again until it is answered.
    Settings impatient;
    impatient.resendTime = 20ms;
    auto req = open(Protocol::Req, impatient);
    Raw slow(nng_rep0_open);
    orThrow(req.dial(slow.listen(inproc())));
    orThrow(req.send("again"));
    const auto asked = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i)
        assert(slow.recv() == "again");
    assert(std::chrono::steady_clock::now() - asked < 5s); // NNG alone looks once a second whether to ask again: 9 s
    assert(slow.send("now") == 0 && orThrow(req.receive()).text() == "now");

    // A peer of the wrong protocol: dial() is OK, as in C, but it shows.
    auto pub = open(Protocol::Pub);
    auto wrong = open(Protocol::Pull);
    orThrow(wrong.dial(orThrow(pub.listen(inproc()))));
    until([&] { return wrong.connections().ended > 0 && pub.connections().ended > 0; });
    assert(wrong.connections().made == 0 && pub.connections().made == 0);
}

// NNG alone can wait for ever here: a receive, send or dial that begins while the socket is being closed.
void closeRaces()
{
    for (const auto& p : all) {
        for (int i = 0; i < 300; ++i) {
            Settings s;
            if (p.protocol == Protocol::Surveyor)
                s.surveyTime = forever;
            auto socket = open(p.protocol, s);
            if (p.protocol == Protocol::Surveyor)
                orThrow(socket.send("?"));
            std::atomic<int> ready{0};
            const auto run = [&](auto f) {
                return std::thread([&ready, f] {
                    ++ready;
                    while (ready < 4) {}
                    const int e = f();
                    assert(e == NNG_ECLOSED || e == NNG_ENOTSUP || e == NNG_ESTATE || e == 0 || e == NNG_ECANCELED ||
                           e == NNG_ECONNREFUSED);
                });
            };
            std::thread threads[] = {run([&] { return code(socket.receive()); }), run([&] { return code(socket.send("x")); }),
                                     run([&] { return code(socket.dial("inproc://nobody")); })};
            while (ready < 3) {}
            ++ready;
            spin(i * 10);
            socket.close();
            for (auto& t : threads)
                t.join();
            assert(socket.receive().error().code == errc::closed && socket.send("x").error().code == errc::closed);
            assert(socket.dial("inproc://x").error().code == errc::closed);
            assert(socket.listen("inproc://x").error().code == errc::closed);
            socket.close(); // twice is harmless
        }
        ++progress;
    }
    // listen(), dialInBackground() and context() must not touch what close() frees.
    for (int i = 0; i < 300; ++i) {
        auto s = open(Protocol::Rep);
        std::atomic<bool> go{false};
        std::thread t([&] {
            while (!go) {}
            for (int n = 0; n < 5; ++n)
                for (const int e : {code(s.listen(n == 0 ? tcp : inproc())), code(s.dialInBackground("inproc://nobody")),
                                    code(s.context())})
                    assert(e == 0 || e == NNG_ECLOSED);
        });
        go = true;
        spin(i * 100);
        s.close();
        t.join();
    }
}

// A Context is used and closed in one thread while its Socket is closed in another.
void contextRaces()
{
    for (const auto p : {Protocol::Req, Protocol::Rep, Protocol::Sub, Protocol::Surveyor, Protocol::Respondent}) {
        for (int i = 0; i < 200; ++i) {
            auto s = open(p);
            auto c = orThrow(s.context());
            std::atomic<bool> go{false};
            std::thread closing([&] {
                while (!go) {}
                spin(i * 10);
                const auto gone = std::move(c);
            });
            std::thread asking([&, other = orThrow(s.context())]() mutable {
                while (!go) {}
                static_cast<void>(other.subscribe("x"));
                static_cast<void>(other.send("x"));
                const int e = code(other.receive());
                assert(e == NNG_ECLOSED || e == NNG_ESTATE || e == NNG_ETIMEDOUT);
            });
            go = true;
            spin(i * 20);
            s.close();
            closing.join();
            asking.join();
        }
        ++progress;
    }
}

// Operations with a time limit, of NNG too (Surveyor), while their contexts or socket go away. C uses freed memory here.
void timeoutRaces()
{
    for (int i = 0; i < 90; ++i) {
        Settings s;
        const bool survey = i % 3 == 2;
        if (survey)
            s.surveyTime = 5ms;
        std::vector<std::future<Result<Message>>> futures;
        {
            auto socket = open(i % 3 == 0 ? Protocol::Pull : survey ? Protocol::Surveyor : Protocol::Sub, s);
            std::vector<Context> contexts;
            for (int n = 0; n < 100; ++n) {
                if (i % 3 == 0) {
                    futures.push_back(socket.receiveAsync(5ms));
                    continue;
                }
                contexts.push_back(orThrow(socket.context()));
                if (survey)
                    orThrow(contexts.back().send("?"));
                futures.push_back(contexts.back().receiveAsync(survey ? forever : Timeout(5)));
            }
            std::thread waits([&] {
                for (Result<Message> r; r || r.error().code != errc::closed;)
                    r = socket.receive(survey ? 0ms : 1ms);
            });
            futures[static_cast<std::size_t>(i)].wait();
            if (i % 2)
                contexts.clear(); // before the socket
            socket.close();
            waits.join();
        }
        for (auto& f : futures) {
            const int e = code(f.get());
            assert(e == NNG_ETIMEDOUT || e == NNG_ECLOSED || (survey && e == NNG_ESTATE));
        }
    }
}

// A client that asks again as soon as it has the answer: no answer may be refused.
void quickAnswers()
{
    for (const std::string& url : {tcp, inproc()}) {
        auto rep = open(Protocol::Rep);
        Raw req(nng_req0_open);
        req.dial(orThrow(rep.listen(url)));
        std::thread asks([&] {
            for (int i = 0; i < 5000; ++i)
                assert(req.send("?") == 0 && req.recv() == "!");
        });
        std::vector<std::future<Result<void>>> answers;
        for (int i = 0; i < 5000; ++i) {
            orThrow(rep.receive());
            answers.push_back(rep.sendAsync(Message("!")));
            if (answers.back().wait_for(0s) == std::future_status::ready) {
                orThrow(answers.back().get());
                answers.pop_back();
            }
        }
        for (auto& f : answers)
            orThrow(f.get());
        asks.join();
        ++progress;
    }
}

// A dial that waits for a server that never says a word.
void destroyedDuringADial()
{
    nng_stream_listener* mute = nullptr;
    nng_aio* aio = nullptr;
    int port = 0;
    assert(nng_stream_listener_alloc(&mute, tcp.c_str()) == 0 && nng_stream_listener_listen(mute) == 0);
    assert(nng_stream_listener_get_int(mute, NNG_OPT_BOUND_PORT, &port) == 0 && nng_aio_alloc(&aio, nullptr, nullptr) == 0);
    auto s = std::make_unique<Socket>(open(Protocol::Pair));
    std::thread dialing([p = s.get(), port] {
        assert(p->dial("tcp://127.0.0.1:" + std::to_string(port)).error().code == errc::closed);
    });
    nng_stream_listener_accept(mute, aio);
    nng_aio_wait(aio);
    assert(nng_aio_result(aio) == 0);
    s.reset();
    dialing.join();
    nng_stream_free(static_cast<nng_stream*>(nng_aio_get_output(aio, 0)));
    nng_aio_free(aio);
    nng_stream_listener_free(mute);
}

void destroyedDuringAWait()
{
    // A second receive() on a Rep gives `state` while another waits: so we know that it does.
    auto rep = std::make_unique<Socket>(open(Protocol::Rep));
    std::thread waiting([p = rep.get()] {
        auto r = p->receive();
        while (r.error().code == errc::state) // our question below was first
            r = p->receive();
        assert(r.error().code == errc::closed);
    });
    until([&] { return rep->receive(1ms).error().code == errc::state; });
    rep.reset();
    waiting.join();

    auto req = std::make_unique<Socket>(open(Protocol::Rep));
    auto context = std::make_unique<Context>(orThrow(req->context()));
    std::thread inContext([p = context.get()] {
        auto r = p->receive();
        while (r.error().code == errc::state)
            r = p->receive();
        assert(r.error().code == errc::closed);
    });
    until([&] { return context->receive(1ms).error().code == errc::state; });
    context.reset();
    inContext.join();

    for (int i = 0; i < 20; ++i)
        destroyedDuringADial();
}

void futures()
{
    auto a = open(Protocol::Pair);
    auto b = open(Protocol::Pair);
    orThrow(b.dial(orThrow(a.listen(inproc()))));
    std::vector<std::future<Result<Message>>> received;
    std::vector<std::future<Result<void>>> sent;
    for (int i = 0; i < 200; ++i)
        received.push_back(b.receiveAsync());
    for (int i = 0; i < 200; ++i)
        sent.push_back(a.sendAsync(Message(std::to_string(i))));
    int sum = 0;
    for (auto& f : received)
        sum += std::stoi(std::string(orThrow(f.get()).text()));
    for (auto& f : sent)
        orThrow(f.get());
    assert(sum == 199 * 200 / 2);

    assert(b.receiveAsync(0ms).get().error().code == errc::timed_out);
    assert(b.receiveAsync(5ms).get().error().code == errc::timed_out);
    auto pull = open(Protocol::Pull);
    assert(pull.sendAsync(Message("x")).get().error().code == errc::not_supported);

    static_cast<void>(b.receiveAsync()); // nobody will look at it
    auto pending = b.receiveAsync(std::chrono::hours(24 * 365));
    { const auto gone = std::move(b); }
    assert(pending.get().error().code == errc::closed);
    assert(b.receiveAsync().get().error().code == errc::closed && b.sendAsync(Message("x")).get().error().code == errc::closed);
    a.close();
    assert(a.receiveAsync().get().error().code == errc::closed && a.sendAsync(Message("x")).get().error().code == errc::closed);
}

void messagesAndMoves()
{
    auto a = open(Protocol::Pair);
    auto b = open(Protocol::Pair);
    orThrow(b.dial(orThrow(a.listen(inproc()))));
    auto& self = a;
    a = std::move(self);
    orThrow(a.send("after a self-move", 100h));
    assert(orThrow(b.receive(24h * 365)).size() == 17); // longer than NNG can count
    Socket moved = std::move(a);
    assert(a.send("x").error().code == errc::closed && a.receive().error().code == errc::closed);
    assert(a.listen(tcp).error().code == errc::closed && a.dial(tcp).error().code == errc::closed);
    assert(a.dialInBackground(tcp).error().code == errc::closed && a.subscribe("").error().code == errc::closed);
    assert(a.connections().made == 0);
    a.close();
    orThrow(moved.send("y"));
    assert(orThrow(b.receive()).text() == "y");
    moved = open(Protocol::Pair); // closes the one it had
    until([&] { return b.connections().ended == 1; });

    Message m("abc"), n;
    assert(n.size() == 0 && n.text().empty() && n.bytes().empty() && m.bytes()[1] == 'b');
    n = std::move(m);
    auto& same = n;
    n = std::move(same);
    assert(n.text() == "abc" && m.text().empty());
    assert(Message(Input()).size() == 0 && Message(std::vector<std::uint8_t>{1, 2}).size() == 2);
}

// dialInBackground: the listener may come later.
void background()
{
    Settings quick;
    quick.reconnectMin = 5ms;
    auto pull = open(Protocol::Pull, quick);
    const std::string url = inproc();
    orThrow(pull.dialInBackground(url));
    Raw push(nng_push0_open);
    push.listen(url);
    assert(push.send("found") == 0);
    assert(orThrow(pull.receive()).text() == "found");
}

void errors()
{
    for (int c = 0; c < 1100; ++c)
        assert(category().message(c) == nng_strerror(static_cast<nng_err>(c)));
    assert(category().message(NNG_ESYSERR | 5) == nng_strerror(static_cast<nng_err>(NNG_ESYSERR | 5)));
    const std::error_code timeout = errc::timed_out;
    assert(timeout == std::errc::timed_out && timeout != std::errc::address_in_use && timeout.category() == category());
    assert(std::error_code(errc::closed) != std::errc::bad_file_descriptor && std::string(category().name()) == "nng");
    try {
        orThrow(open(Protocol::Sub).send("x"));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == errc::not_supported && std::string(e.what()) == "Not supported");
    }
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    std::set_terminate([] { // orThrow outside a try: say what it was
        try {
            if (const auto e = std::current_exception())
                std::rethrow_exception(e);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "exception: %s\n", e.what());
        }
        std::abort();
    });
    std::thread([] { // a wait that never ends must not hang the build
        for (int last = -1; last != progress; std::this_thread::sleep_for(5min))
            last = progress;
        std::fprintf(stderr, "no progress for 5 minutes\n");
        std::abort();
    }).detach();

    assert(Message("before any socket").size() == 17);
    nng_init_params spoil{}; // what NNG has freed it must not use again
#ifdef _WIN32 // any use of it ends the program: the address is not given out again and has no memory
    spoil.malloc_fn = [](std::size_t size) { return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); };
    spoil.calloc_fn = [](std::size_t n, std::size_t size) { // comes zeroed
        return VirtualAlloc(nullptr, n * size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    };
    spoil.free_fn = [](void* p, std::size_t) {
        if (p)
            VirtualFree(p, 0, MEM_DECOMMIT);
    };
#else // ASan sees it
    spoil.malloc_fn = std::malloc;
    spoil.calloc_fn = std::calloc;
    spoil.free_fn = [](void* p, std::size_t size) {
        if (p)
            std::memset(p, 0xDD, size);
        std::free(p);
    };
#endif
    assert(nng_init(&spoil) == 0);
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {{"errors", errors}, {"sameMessages", sameMessages}, {"sameErrors", sameErrors}, {"addresses", addresses},
                 {"settings", settings}, {"pubSub", pubSub}, {"contexts", contexts}, {"failedSends", failedSends},
                 {"forwarding", forwarding}, {"hostilePeers", hostilePeers}, {"deafPeers", deafPeers}, {"tooBig", tooBig}, {"peerLeaves", peerLeaves},
                 {"closeRaces", closeRaces}, {"contextRaces", contextRaces}, {"timeoutRaces", timeoutRaces}, {"quickAnswers", quickAnswers}, {"destroyedDuringAWait", destroyedDuringAWait}, {"futures", futures},
                 {"messagesAndMoves", messagesAndMoves}, {"background", background}};
    for (const auto& t : tests) { // nng_test <name> runs only that one
        if (argc > 1 && std::string(argv[1]) != t.name)
            continue;
        const auto begin = std::chrono::steady_clock::now();
        t.run();
        ++progress;
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - begin;
        std::printf("%-22s ok %6.2f s\n", t.name, took.count());
        std::fflush(stdout);
    }
}
