<p align="center">
  <img width="387" src="docs/logo.svg" alt="nng-cpp: messaging for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-a855f7?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/NNG-2.1.0-38bdf8?style=flat-square" alt="NNG 2.1.0">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 24 lines in C, 7 with nng-cpp">

**The NNG you know, without the pain of C.**

A small C++17/C++23 wrapper for [NNG](https://nng.nanomsg.org/) 2.1.0 (nanomsg-next-gen), the C library that sends whole messages between programs, threads and computers in ready patterns: question and answer, publish and subscribe, a queue of tasks, a pair, a survey, a bus. There is no server in the middle.

- **Easy:** a message is a `std::string` or bytes, a time is `5s`.
- **Safe:** sockets, contexts and messages free themselves, and you can close a socket from any thread.
- **Clear:** errors are values (`std::expected`), or exceptions with `nng::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(nng-cpp)
target_link_libraries(my_app PRIVATE nng_cpp::nng_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(nng_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE nng_cpp::nng_cpp)
```

The install puts `nng.h`, the library and the two C++17 headers in `nng_cpp` subfolders, so it does not overwrite the files of a system NNG.

</details>

### Step 2. Use it

```cpp
#include <nng.hpp>
#include <iostream>
#include <thread>

int main()
{
    auto server = nng::orThrow(nng::Socket::open(nng::Protocol::Rep));
    const std::string url = nng::orThrow(server.listen("tcp://127.0.0.1:0")); // the system chooses the port

    std::thread worker([&] {
        while (auto question = server.receive()) // ends when somebody closes the socket
            nng::orThrow(server.send("Hello, " + std::string(question->text()) + "!"));
    });

    auto client = nng::orThrow(nng::Socket::open(nng::Protocol::Req));
    nng::orThrow(client.dial(url));
    nng::orThrow(client.send("Anna"));
    if (auto answer = client.receive(std::chrono::seconds(5)))
        std::cout << answer->text() << '\n'; // Hello, Anna!
    else
        std::cerr << answer.error().message << '\n'; // e.g. "Timed out"

    server.close(); // wakes up receive() in the other thread
    worker.join();
}
```

Publish and subscribe:

```cpp
#include <nng.hpp>
#include <iostream>
#include <thread>

int main()
{
    auto pub = nng::orThrow(nng::Socket::open(nng::Protocol::Pub));
    nng::orThrow(pub.listen("inproc://weather"));

    nng::Settings settings;
    settings.receiveBuffer = 1000; // this many messages can wait, the rest is lost
    auto sub = nng::orThrow(nng::Socket::open(nng::Protocol::Sub, settings));
    nng::orThrow(sub.subscribe("temp ")); // the start of a message; without a subscription nothing comes
    nng::orThrow(sub.dial("inproc://weather"));

    while (pub.connections().made == 0) // who comes late does not get earlier messages
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    nng::orThrow(pub.send("wind 12"));
    nng::orThrow(pub.send("temp 21.5"));
    std::cout << nng::orThrow(sub.receive()).text() << '\n'; // temp 21.5
}
```

Many questions at the same time on one socket, and answers through `std::future`:

```cpp
#include <nng.hpp>
#include <iostream>
#include <thread>
#include <vector>

int main()
{
    auto server = nng::orThrow(nng::Socket::open(nng::Protocol::Rep));
    auto client = nng::orThrow(nng::Socket::open(nng::Protocol::Req));
    nng::orThrow(client.dial(nng::orThrow(server.listen("inproc://squares"))));
    std::thread worker([&] {
        while (auto question = server.receive()) {
            const int n = std::stoi(std::string(question->text()));
            nng::orThrow(server.send(std::to_string(n * n)));
        }
    });

    std::vector<nng::Context> questions;
    std::vector<std::future<nng::Result<nng::Message>>> answers;
    for (int i = 1; i <= 3; ++i) {
        questions.push_back(nng::orThrow(client.context())); // a separate conversation
        nng::orThrow(questions.back().send(std::to_string(i)));
        answers.push_back(questions.back().receiveAsync());
    }
    for (auto& answer : answers)
        std::cout << nng::orThrow(answer.get()).text() << '\n'; // 1, 4, 9
    server.close();
    worker.join();
}
```

## 📖 API

| Call | What it does |
|---|---|
| `nng::Socket::open(protocol, settings = {})` | Opens a socket. Protocols: `Pair`, `Pub`, `Sub`, `Req`, `Rep`, `Push`, `Pull`, `Bus`, `Surveyor`, `Respondent`. The first call starts the library. |
| `socket.listen(url)` | Waits for connections and returns the address, for port 0 with the port from the system. |
| `socket.dial(url)` | Connects and waits for the result of the first try. After that NNG connects again by itself. |
| `socket.dialInBackground(url)` | The same without waiting: it tries until somebody starts listening. |
| `x.send(data, timeout = forever)` | Sends a copy of the data as one message. It waits when the other side is too slow (except for `Pub`, `Bus` and `Surveyor`). `data` is a `std::string`, a literal, a `std::vector<std::uint8_t>`. |
| `x.send(std::move(message), timeout)` | The same without a copy. After an error the message is still yours. |
| `x.receive(timeout = forever)` | Waits for one message and returns all of it, whatever its size. |
| `x.sendAsync(std::move(message), timeout)`, `x.receiveAsync(timeout)` | The same without waiting, the result comes through `std::future`. |
| `x.subscribe(prefix)`, `x.unsubscribe(prefix)` | Only `Sub`. `""` is all messages. |
| `x.close()` | Ends every waiting with the error `closed`, from any thread. The destructor does the same. |
| `socket.context()` | A separate conversation on the same socket (`Req`, `Rep`, `Sub`, `Surveyor`, `Respondent`). In `Sub` it has its own subscriptions. |
| `socket.connections()` | How many connections were made (`made`) and how many ended (`ended`). |
| `nng::Message` | The owner of a message: `bytes()`, `text()`, `size()`. You can move it, but not copy it. |
| `nng::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

`x` is a `Socket` or a `Context`. Addresses: `tcp://host:port`, `ipc:///path/to/file` (on Windows `ipc://C:/Temp/name`, also a file), `inproc://name`. **`tcp://:5555` without a host is open on all network cards.** NNG does not encrypt and does not ask for a password.

| `nng::Settings` | What it sets |
|---|---|
| `maxMessageSize` | The biggest message that is accepted, 64 MiB by default (1 GiB in C). Who sends a bigger one is disconnected. It does not work for `inproc`. |
| `receiveBuffer`, `sendBuffer` | How many messages can wait. Receiving: `Pair`, `Sub`, `Bus`. Sending: `Pair`, `Pub`, `Push`, `Bus`. |
| `reconnectMin`, `reconnectMax` | The break before connecting again. |
| `resendTime` | `Req`: how often to ask again; the first time after this time or at most two times longer (in NNG after 60 s, then every second). `forever`: never. |
| `surveyTime` | `Surveyor`: how long to accept answers (in NNG 1 s). |
| `preferNew` | `Sub`: a full buffer loses the oldest message (`true`, as in NNG) or the new one. |

A setting that the protocol does not have is an error of `open()`, not silence.

<details>
<summary><b>Good to know: time, threads, late answers</b></summary>
<br>

- **Time** is `std::chrono::milliseconds`. `0ms`: only what is possible at once. `nng::forever`: without a limit.
- **Threads.** You can use one socket from many threads, and also close or destroy it while another thread waits on it. You can move it only when nobody uses it. Your code never runs in an NNG thread: this is why the asynchronous form is `std::future` and not a callback function.
- **`receive()` in `Req` and `Surveyor`** that ends with `timed_out` also ends the question: a late answer is lost, and the next `receive()` returns `state`. You must ask again. Only `0ms` leaves the question open.
- **A `Req` that waits in `receive()` before its `send()` has succeeded**: when that `send()` ends with `timed_out`, the question is gone, but the `receive()` still waits, and without a time limit it waits forever. In a Debug build NNG then ends the whole program. Call `receive()` after a successful `send()`.
- **`Rep`**: after a `send()` that ended with `timed_out` you can no longer answer this question. On one `Rep` or `Respondent` object one answer can wait to be sent. A second one gets `state` at once, and you can send it later. For many at the same time: a separate `Context` for each.

</details>

## 🤷 What NNG does not promise

**`send()` without an error only means "NNG accepted the message"**, not "somebody got it". A message can get lost:

- **`Pub`, `Bus` and `Surveyor` wait for nobody.** When nobody is connected, `send()` also succeeds.
- **A late subscriber** gets nothing from before the connection. You can wait for the first one with `connections()`.
- **A slow subscriber** loses messages when its buffer (128 in NNG) or the queue on the side of `Pub` (16) is full. NNG counts them only in statistics, which this wrapper does not have. If you must know, number the messages.
- **A broken connection** loses what was on the way, also in `Push` and `Pair`. You can then see that `connections().ended` grows. `Req` then asks again, so `Rep` can get the same question twice. If this does harm, set `resendTime = nng::forever`: `receive()` returns `connection_reset`.
- **`close()` and the destructor** lose what NNG has not sent yet. Before you close the program, wait for an answer.
- **A too big message** disconnects the sender, who got "OK". After connecting, `Req` sends it once more and is disconnected again.
- **`dial()` to a socket of another protocol** also succeeds, but the connection disappears at once (`ended` grows, `made` does not).

Who needs to be sure uses `Req` and `Rep` and waits for the answer.

## 🚨 Errors

`result.error()` is `nng::Error { std::error_code code; std::string message; }`. The codes have the category `"nng"`, and the text comes from `nng_strerror`. You can compare those that mean the same as in the system with `std::errc`:

```cpp
if (e.code == std::errc::timed_out) ...
if (e.code == std::errc::connection_refused) ...
if (e.code == nng::errc::closed) ...
```

| `nng::errc` | When |
|---|---|
| `timed_out` | the time ran out; the end of a survey |
| `closed` | the socket was closed, destroyed or moved |
| `state` | a wrong order: an answer without a question, `receive()` without a question, two `receive()` or two `send()` at the same time on `Rep` |
| `not_supported` | this protocol cannot do it (`send` in `Sub`, `receive` in `Pub`); an unknown kind of address; a setting that is not for this protocol |
| `connection_refused`, `address_in_use`, `address_invalid`, `invalid` | nobody listens; the port is in use; a wrong address; a wrong argument |
| `connection_reset` | `Req` with `resendTime = forever`: the connection broke before the answer |
| `canceled` | `Req`: a new question replaced the one that was still waiting to be sent |

When there is no memory for the content of a message, `send(data)` and `Message(data)` throw `std::bad_alloc`.

## 🔍 Differences from the C API

The test connects the wrapper with raw NNG in both directions, over TCP, ipc and inproc, in all protocols, and compares messages and error codes. Only this is different on purpose:

<details>
<summary><b>Show all 11 differences</b></summary>
<br>

- **Closing in the middle.** In C an `nng_recv`, `nng_send` or `nng_dial` that meets an `nng_socket_close` in another thread can wait without end (`Pair`, `Push`, `Pull`, `Bus`, every `dial`), and a context or a new listening address can be used after it was freed. Here an operation starts fully before the closing or not at all.
- **The time limit and closing.** In C the NNG clock can reach a context or a socket that was already freed, also when the result of the operation is known and when NNG itself set the limit (`Surveyor`). Here `close()` and the destructor first end all operations and wait until NNG forgets about them.
- **A client that asks and does not read the answers** can end the whole server process in C (`abort`), when two answers wait on one `Rep` or `Respondent`. Here the second one gets `state`.
- **`0ms`** is `timed_out`; in C `NNG_FLAG_NONBLOCK` gives `NNG_EAGAIN`. In C `Bus` and `Respondent` with time 0 never send anything, and `Surveyor` waits until the end of the survey. Here they work: the first two have up to 1 ms for this.
- **A message from `Pair` sent on** through `Push` or `Pub` has 4 foreign bytes at the start in C. Here they are not there.
- **An address with a NUL byte** is `address_invalid`. C would stop reading at this byte.
- **`surveyTime = forever`** is 24 days. In C "without end" ends the survey at once.
- **You set `resendTime` only when opening.** In C a change during a question can free it twice.
- **`maxMessageSize`** is 64 MiB and not 1 GiB, and 0 (in C: without a limit) is an error.
- **`ipc://` works on Windows.** The CMake of NNG 2.1.0 loses the result of its own check and turns it off; ours repairs this.
- **`nng_fini` is not called.** It waits for the NNG threads, which may no longer exist at the end of a program or a DLL.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads NNG (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the static library, without tools, tests, statistics, HTTP, TLS, WebSocket and UDP. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

One test from the program: `nng_test closeRaces`.

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer NNG release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow). It skips alpha, beta and rc releases.

</details>

## 🚧 Limits

- Not supported: TLS, HTTP, WebSocket, UDP, "raw" sockets, `nng_device`, statistics and your own allocators.
- `dial()` has no time limit: the system ends one try, or `close()` from another thread. Who does not want to wait uses `dialInBackground()`.
- `listen()` with a host name in place of a number waits until the name is found, and `close()` of this socket waits with it.
- Somebody who connects and sends garbage stops the accepting of new connections for 0.1 s each time. NNG works like this. Do not open a socket to the internet.

## 📄 License

NNG uses the MIT license and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
