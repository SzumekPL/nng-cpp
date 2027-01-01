#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break nng.hpp
#endif
#include <nng.hpp>

int main()
{
    auto rep = nng::Socket::open(nng::Protocol::Rep);
    auto req = nng::Socket::open(nng::Protocol::Req);
    if (!rep || !req)
        return 1;
    const auto url = rep->listen("tcp://127.0.0.1:0");
    if (!url || !req->dial(*url) || !req->send("ping"))
        return 1;
    const auto question = rep->receive();
    if (!question || question->text() != "ping" || !rep->send("pong"))
        return 1;
    const auto answer = req->receive();
    return answer && answer->text() == "pong" ? 0 : 1;
}
