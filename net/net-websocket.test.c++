// Copyright (c) 2025-2026 Kaius Ruokonen. All rights reserved.
// SPDX-License-Identifier: MIT
// See the LICENSE file in the project root for full license text.

module net;
import :endpointbuf;
import :endpointstream;
import :http_server_middlewares;
import :posix;
import :socket;
import :websocket;
import :websocket_frame;
import tester;
import std;

using namespace net;
using namespace net::websocket;
using namespace std::string_literals;
using namespace std::string_view_literals;

namespace {

using tester::assertions::check_eq;
using tester::assertions::check_false;
using tester::assertions::check_true;
using tester::assertions::check_contains;
using tester::assertions::require_true;

inline bool network_tests_enabled()
{
    if(const auto* v = std::getenv("NET_DISABLE_NETWORK_TESTS"))
        return std::string_view{v} != "1";
    return true;
}

// std::thread::~thread calls terminate if still joinable — any require_* throw
// before an explicit join would abort the whole --jobs>1 run. Stop + join here.
struct joining_server_thread
{
    std::shared_ptr<http::server> server;
    std::thread thread;

    joining_server_thread() = default;
    joining_server_thread(std::shared_ptr<http::server> s, std::thread t)
        : server{std::move(s)}
        , thread{std::move(t)}
    {
    }

    joining_server_thread(joining_server_thread&& other) noexcept
        : server{std::move(other.server)}
        , thread{std::move(other.thread)}
    {
    }

    joining_server_thread& operator=(joining_server_thread&& other) noexcept
    {
        if(this != &other)
        {
            stop_and_join();
            server = std::move(other.server);
            thread = std::move(other.thread);
        }
        return *this;
    }

    ~joining_server_thread() { stop_and_join(); }

    joining_server_thread(const joining_server_thread&) = delete;
    joining_server_thread& operator=(const joining_server_thread&) = delete;

    bool joinable() const noexcept { return thread.joinable(); }

    void join()
    {
        if(thread.joinable())
            thread.join();
    }

private:
    void stop_and_join() noexcept
    {
        if(server)
        {
            try { server->stop(); } catch(...) {}
        }
        if(thread.joinable())
        {
            try { thread.join(); } catch(...) {}
        }
    }
};

// Bind 127.0.0.1:0. Uses a shared promise so a late listen callback cannot
// set_value on a destroyed stack promise (std::terminate under --jobs>1).
inline std::pair<joining_server_thread, std::uint16_t> listen_ephemeral(const std::shared_ptr<http::server>& server)
{
    using namespace std::chrono_literals;
    auto port = std::make_shared<std::uint16_t>(0);
    auto bound = std::make_shared<std::promise<void>>();
    auto bound_future = bound->get_future();
    std::thread t{[server, port, bound]
    {
        try
        {
            server->listen("127.0.0.1"sv, "0"sv, [server, port, bound]
            {
                *port = server->bound_port();
                try { bound->set_value(); } catch(...) {}
            });
        }
        catch(...)
        {
            try { bound->set_value(); } catch(...) {}
        }
    }};
    if(bound_future.wait_for(3s) != std::future_status::ready)
        return {joining_server_thread{server, std::move(t)}, 0};
    return {joining_server_thread{server, std::move(t)}, *port};
}

inline frame make_masked_text(std::string_view text, std::uint32_t key = 0x01020304u)
{
    auto f = make_text_frame(text);
    f.masked = true;
    f.masking_key = key;
    return f;
}

inline frame make_masked_close(std::uint32_t key = 0x01020304u)
{
    auto f = make_close_frame();
    f.masked = true;
    f.masking_key = key;
    return f;
}

inline frame make_masked_ping(std::string_view payload, std::uint32_t key = 0x01020304u)
{
    auto f = frame{};
    f.op = opcode::ping;
    f.masked = true;
    f.masking_key = key;
    f.payload.resize(payload.size());
    if(not payload.empty())
        std::memcpy(f.payload.data(), payload.data(), payload.size());
    return f;
}

inline frame make_masked_pong(std::uint32_t key = 0x01020304u)
{
    auto f = frame{};
    f.op = opcode::pong;
    f.masked = true;
    f.masking_key = key;
    return f;
}

// In-memory duplex stream: reads consume a prepared input buffer, writes are
// captured separately so run_text_session responses can be inspected without a
// socket. Keeping the two directions apart avoids the reader looping over freshly
// written response bytes (which a single shared buffer would do).
class duplex_buf : public std::streambuf
{
public:

    explicit duplex_buf(std::string input) : m_in{std::move(input)}
    {
        auto* base = m_in.data();
        setg(base, base, base + m_in.size());
    }

    const std::string& output() const noexcept { return m_out; }

protected:

    int_type overflow(int_type ch) override
    {
        if(ch != traits_type::eof())
            m_out.push_back(static_cast<char>(ch));
        return ch;
    }

    std::streamsize xsputn(const char* s, std::streamsize n) override
    {
        m_out.append(s, static_cast<std::size_t>(n));
        return n;
    }

private:

    std::string m_in;
    std::string m_out;
};

class duplex_stream : public std::iostream
{
public:

    explicit duplex_stream(std::string input) : std::iostream{nullptr}, m_buf{std::move(input)}
    {
        rdbuf(&m_buf);
    }

    const std::string& output() const noexcept { return m_buf.output(); }

private:

    duplex_buf m_buf;
};

// Encode a frame to bytes for use as duplex_stream input.
inline std::string frame_bytes(const frame& f)
{
    auto oss = std::ostringstream{};
    write_frame(oss, f);
    return oss.str();
}

} // namespace

auto register_websocket_tests()
{
    tester::bdd::scenario("sec_websocket_accept matches RFC 6455 example, [net]") = [] {
        // RFC 6455 §1.3
        const auto accept = sec_websocket_accept("dGhlIHNhbXBsZSBub25jZQ=="sv);
        check_eq(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="s);
    };

    tester::bdd::scenario("websocket frame round-trip with client mask, [net]") = [] {
        auto oss = std::ostringstream{};
        require_true(write_frame(oss, make_masked_text("hello"sv)));

        auto iss = std::istringstream{oss.str()};
        auto decoded = frame{};
        require_true(read_frame(iss, decoded) == frame_read::ok);
        check_eq(decoded.op, opcode::text);
        check_true(decoded.fin);
        check_eq(payload_as_string(decoded), "hello"s);
    };

    tester::bdd::scenario("websocket frame supports 16-bit extended length, [net]") = [] {
        const auto payload = std::string(200, 'x');
        auto oss = std::ostringstream{};
        require_true(write_frame(oss, make_masked_text(payload)));

        auto iss = std::istringstream{oss.str()};
        auto decoded = frame{};
        require_true(read_frame(iss, decoded) == frame_read::ok);
        check_eq(payload_as_string(decoded), payload);
    };

    tester::bdd::scenario("websocket unmasked server frame round-trip, [net]") = [] {
        auto oss = std::ostringstream{};
        require_true(write_frame(oss, make_text_frame("server-say"sv)));

        auto iss = std::istringstream{oss.str()};
        auto decoded = frame{};
        require_true(read_frame(iss, decoded) == frame_read::ok);
        check_true(not decoded.masked);
        check_eq(decoded.op, opcode::text);
        check_eq(payload_as_string(decoded), "server-say"s);
    };

    tester::bdd::scenario("websocket frame supports 64-bit extended length, [net]") = [] {
        // > 0xFFFF forces the 8-byte length encoding, still under the 1 MiB cap.
        const auto payload = std::string(70000, 'y');
        auto oss = std::ostringstream{};
        require_true(write_frame(oss, make_masked_text(payload)));

        auto iss = std::istringstream{oss.str()};
        auto decoded = frame{};
        require_true(read_frame(iss, decoded) == frame_read::ok);
        check_eq(decoded.payload.size(), payload.size());
        check_eq(payload_as_string(decoded), payload);
    };

    tester::bdd::scenario("websocket read_frame rejects oversized payload, [net]") = [] {
        // Hand-craft a header that claims > 1 MiB via the 64-bit length field.
        auto header = std::string{};
        header.push_back(static_cast<char>(0x81)); // FIN + text
        header.push_back(static_cast<char>(0x7F)); // 127 => 64-bit length, unmasked
        const auto len = std::uint64_t{(1u << 20) + 1};
        for(int shift = 56; shift >= 0; shift -= 8)
            header.push_back(static_cast<char>((len >> shift) & 0xFFu));

        auto iss = std::istringstream{header};
        auto decoded = frame{};
        check_eq(read_frame(iss, decoded), frame_read::message_too_big);
    };

    tester::bdd::scenario("websocket read_frame fails on truncated payload, [net]") = [] {
        // Announce 5 bytes but only provide 2.
        auto oss = std::ostringstream{};
        require_true(write_frame(oss, make_masked_text("hello"sv)));
        auto truncated = oss.str().substr(0, oss.str().size() - 3);

        auto iss = std::istringstream{truncated};
        auto decoded = frame{};
        check_true(read_frame(iss, decoded) != frame_read::ok);
    };

    tester::bdd::scenario("run_text_session echoes text via handler, [net]") = [] {
        auto stream = duplex_stream{frame_bytes(make_masked_text("hello"sv))};
        run_text_session(stream, [](std::string_view msg) {
            return text_reply{std::string{msg} + "!"};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_true(not reply.masked);
        check_eq(reply.op, opcode::text);
        check_eq(payload_as_string(reply), "hello!"s);
    };

    tester::bdd::scenario("run_text_session suppresses reply when handler returns nullopt, [net]") = [] {
        auto stream = duplex_stream{frame_bytes(make_masked_text("quiet"sv))};
        run_text_session(stream, [](std::string_view) {
            return text_reply{};
        });
        check_true(stream.output().empty());
    };

    tester::bdd::scenario("run_text_session answers ping with pong, [net]") = [] {
        auto stream = duplex_stream{frame_bytes(make_masked_ping("hb"sv))};
        run_text_session(stream, nullptr);

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(reply.op, opcode::pong);
        check_eq(payload_as_string(reply), "hb"s);
    };

    tester::bdd::scenario("run_text_session ignores pong frames, [net]") = [] {
        auto stream = duplex_stream{frame_bytes(make_masked_pong())};
        run_text_session(stream, nullptr);
        check_true(stream.output().empty());
    };

    tester::bdd::scenario("run_text_session replies to close and ends, [net]") = [] {
        // A close frame followed by a text frame: the session must stop after the
        // close and never echo the trailing text.
        auto input = frame_bytes(make_masked_close());
        input += frame_bytes(make_masked_text("after-close"sv));

        auto stream = duplex_stream{input};
        run_text_session(stream, [](std::string_view msg) {
            return text_reply{std::string{msg}};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(reply.op, opcode::close);

        auto extra = frame{};
        check_true(read_frame(out, extra) != frame_read::ok); // nothing echoed after close
    };

    tester::bdd::scenario("run_text_session rejects unmasked client frame with 1002, [net]") = [] {
        // RFC 6455 §5.1: client frames must be masked. An unmasked text frame must
        // be rejected with a protocol-error close and the handler must not run.
        auto handler_ran = std::make_shared<bool>(false);
        auto stream = duplex_stream{frame_bytes(make_text_frame("nomask"sv))};
        run_text_session(stream, [handler_ran](std::string_view msg) {
            *handler_ran = true;
            return text_reply{std::string{msg}};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(reply.op, opcode::close);
        check_eq(close_code(reply), close_protocol_error);
        check_true(not *handler_ran);

        auto extra = frame{};
        check_true(read_frame(out, extra) != frame_read::ok); // session ended after the close
    };

    tester::bdd::scenario("is_valid_utf8 accepts text and rejects illegal bytes, [net]") = [] {
        check_true(is_valid_utf8("hello"sv));
        check_true(is_valid_utf8("äö€"sv)); // multi-byte OK
        check_true(is_valid_utf8(""sv));

        const auto overlong = std::array{std::byte{0xC0}, std::byte{0x80}}; // U+0000 overlong
        check_true(not is_valid_utf8(std::span<const std::byte>{overlong}));

        const auto bad = std::array{std::byte{0xFFu}};
        check_true(not is_valid_utf8(std::span<const std::byte>{bad}));

        const auto truncated = std::array{std::byte{0xE2}, std::byte{0x82}}; // incomplete €
        check_true(not is_valid_utf8(std::span<const std::byte>{truncated}));
    };

    tester::bdd::scenario("read_frame rejects RSV bits and oversized control, [net]") = [] {
        // FIN + text with RSV1 set.
        auto rsv = std::string{};
        rsv.push_back(static_cast<char>(0xC1)); // FIN|RSV1|text
        rsv.push_back(static_cast<char>(0x80)); // masked, len 0
        rsv.append("\x01\x02\x03\x04", 4);
        auto iss = std::istringstream{rsv};
        auto decoded = frame{};
        check_eq(read_frame(iss, decoded), frame_read::protocol_error);

        // Control payload must be ≤ 125: claim 126 via 16-bit length on ping.
        auto ctrl = std::string{};
        ctrl.push_back(static_cast<char>(0x89)); // FIN + ping
        ctrl.push_back(static_cast<char>(0xFE)); // masked + 126
        ctrl.push_back(static_cast<char>(0x00));
        ctrl.push_back(static_cast<char>(0x7E)); // 126 bytes
        auto iss2 = std::istringstream{ctrl};
        check_eq(read_frame(iss2, decoded), frame_read::protocol_error);
    };

    tester::bdd::scenario("run_text_session rejects fragmented text with 1003, [net]") = [] {
        auto frag = make_masked_text("part"sv);
        frag.fin = false;
        auto handler_ran = std::make_shared<bool>(false);
        auto stream = duplex_stream{frame_bytes(frag)};
        run_text_session(stream, [handler_ran](std::string_view) {
            *handler_ran = true;
            return text_reply{};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(reply.op, opcode::close);
        check_eq(close_code(reply), close_unsupported_data);
        check_true(not *handler_ran);
    };

    tester::bdd::scenario("run_text_session rejects continuation and binary with 1003, [net]") = [] {
        auto cont = frame{};
        cont.op = opcode::continuation;
        cont.fin = true;
        cont.masked = true;
        cont.masking_key = 0x01020304u;

        auto stream = duplex_stream{frame_bytes(cont)};
        run_text_session(stream, nullptr);
        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(close_code(reply), close_unsupported_data);

        auto bin = frame{};
        bin.op = opcode::binary;
        bin.masked = true;
        bin.masking_key = 0x01020304u;
        bin.payload = {std::byte{0x01}};
        auto stream2 = duplex_stream{frame_bytes(bin)};
        run_text_session(stream2, nullptr);
        auto out2 = std::istringstream{stream2.output()};
        require_true(read_frame(out2, reply) == frame_read::ok);
        check_eq(close_code(reply), close_unsupported_data);
    };

    tester::bdd::scenario("run_text_session rejects invalid UTF-8 with 1007, [net]") = [] {
        auto bad = make_masked_text("x"sv);
        bad.payload = {std::byte{0xFFu}};
        auto handler_ran = std::make_shared<bool>(false);
        auto stream = duplex_stream{frame_bytes(bad)};
        run_text_session(stream, [handler_ran](std::string_view) {
            *handler_ran = true;
            return text_reply{};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(close_code(reply), close_invalid_payload);
        check_true(not *handler_ran);
    };

    tester::bdd::scenario("run_text_session rejects oversized frame with 1009, [net]") = [] {
        // Header only: length > 1 MiB; session must close 1009 without running handler.
        auto header = std::string{};
        header.push_back(static_cast<char>(0x81)); // FIN + text
        header.push_back(static_cast<char>(0xFF)); // masked + 127
        const auto len = std::uint64_t{(1u << 20) + 1};
        for(int shift = 56; shift >= 0; shift -= 8)
            header.push_back(static_cast<char>((len >> shift) & 0xFFu));
        header.append("\x01\x02\x03\x04", 4); // masking key; no payload bytes

        auto handler_ran = std::make_shared<bool>(false);
        auto stream = duplex_stream{std::move(header)};
        run_text_session(stream, [handler_ran](std::string_view) {
            *handler_ran = true;
            return text_reply{};
        });

        auto out = std::istringstream{stream.output()};
        auto reply = frame{};
        require_true(read_frame(out, reply) == frame_read::ok);
        check_eq(close_code(reply), close_message_too_big);
        check_true(not *handler_ran);
    };

    tester::bdd::scenario("run_text_session pings a silent peer, then closes with 1001, [net]") = [] {
        int fds[2] = {-1, -1};
        require_true(posix::socketpair(posix::af_unix, posix::sock_stream, 0, fds) == 0);
        auto server_side = endpointstream{new tcp_endpointbuf{socket{fds[0]}}};
        auto peer = endpointstream{new tcp_endpointbuf{socket{fds[1]}}};
        peer.read_timeout(std::chrono::milliseconds{2000});

        using namespace std::chrono_literals;
        const auto start = std::chrono::steady_clock::now();
        auto session = std::thread{[&] {
            run_text_session(server_side, nullptr, session_limits{.ping_interval = 150ms, .frame_timeout = 0ms});
        }};

        auto first = frame{};
        const auto first_status = read_frame(peer, first);
        auto second = frame{};
        const auto second_status = read_frame(peer, second);
        session.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;

        check_eq(first_status, frame_read::ok);
        check_eq(first.op, opcode::ping);
        check_eq(second_status, frame_read::ok);
        check_eq(second.op, opcode::close);
        check_eq(close_code(second), close_going_away);
        check_true(elapsed >= 250ms);
        check_true(elapsed < 2s);
    };

    tester::bdd::scenario("run_text_session keeps a peer that answers ping, [net]") = [] {
        int fds[2] = {-1, -1};
        require_true(posix::socketpair(posix::af_unix, posix::sock_stream, 0, fds) == 0);
        auto server_side = endpointstream{new tcp_endpointbuf{socket{fds[0]}}};
        auto peer = endpointstream{new tcp_endpointbuf{socket{fds[1]}}};
        peer.read_timeout(std::chrono::milliseconds{2000});

        using namespace std::chrono_literals;
        auto session = std::thread{[&] {
            run_text_session(server_side, [](std::string_view msg) {
                return text_reply{std::string{msg}};
            }, session_limits{.ping_interval = 100ms, .frame_timeout = 0ms});
        }};

        auto pings_answered = 0;
        for(auto i = 0; i < 3; ++i)
        {
            auto ping = frame{};
            if(read_frame(peer, ping) != frame_read::ok or ping.op != opcode::ping)
                break;
            auto pong = make_pong_frame(ping.payload);
            pong.masked = true;
            pong.masking_key = 0x01020304u;
            if(not write_frame(peer, pong))
                break;
            ++pings_answered;
        }

        require_true(write_frame(peer, make_masked_text("still here"sv)));
        auto echo = frame{};
        const auto echo_status = read_frame(peer, echo);
        require_true(write_frame(peer, make_masked_close()));
        session.join();

        check_eq(pings_answered, 3);
        check_eq(echo_status, frame_read::ok);
        check_eq(payload_as_string(echo), "still here"s);
    };

    tester::bdd::scenario("run_text_session frame_timeout drops a frame that stalls mid-way, [net]") = [] {
        int fds[2] = {-1, -1};
        require_true(posix::socketpair(posix::af_unix, posix::sock_stream, 0, fds) == 0);
        auto server_side = endpointstream{new tcp_endpointbuf{socket{fds[0]}}};
        auto peer = endpointstream{new tcp_endpointbuf{socket{fds[1]}}};

        // Header for a 100-byte masked text frame, then nothing.
        const auto bytes = frame_bytes(make_masked_text(std::string(100, 'x')));
        peer.write(bytes.data(), 2);
        peer.flush();

        using namespace std::chrono_literals;
        auto handler_ran = std::make_shared<bool>(false);
        const auto start = std::chrono::steady_clock::now();
        run_text_session(server_side, [handler_ran](std::string_view) {
            *handler_ran = true;
            return text_reply{};
        }, session_limits{.ping_interval = 5s, .frame_timeout = 200ms});
        const auto elapsed = std::chrono::steady_clock::now() - start;

        check_true(not *handler_ran);
        check_true(server_side.read_timed_out());
        check_true(elapsed >= 150ms);
        check_true(elapsed < 2s);
    };

    tester::bdd::scenario("http server websocket echo upgrade, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/echo").ws([](std::string_view msg) {
            return text_reply{std::string{msg}};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto client = net::connect("127.0.0.1", port_s);
        client << "GET /echo HTTP/1.1" << net::crlf
               << "Host: 127.0.0.1:" << port_s << net::crlf
               << "Upgrade: websocket" << net::crlf
               << "Connection: Upgrade" << net::crlf
               << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
               << "Sec-WebSocket-Version: 13" << net::crlf
               << net::crlf << net::flush;

        auto version = ""s;
        auto status_code = ""s;
        auto reason = ""s;
        client >> version >> status_code;
        std::getline(client, reason);
        check_eq(status_code, "101"s);

        auto hs = http::headers{};
        client >> hs >> net::crlf;
        check_true(hs.contains("sec-websocket-accept"));
        check_eq(hs["sec-websocket-accept"], "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="s);

        require_true(write_frame(client, make_masked_text("ping-me"sv)));
        auto reply = frame{};
        require_true(read_frame(client, reply) == frame_read::ok);
        check_eq(reply.op, opcode::text);
        check_eq(payload_as_string(reply), "ping-me"s);

        require_true(write_frame(client, make_masked_close()));
        auto close_reply = frame{};
        require_true(read_frame(client, close_reply) == frame_read::ok);
        check_eq(close_reply.op, opcode::close);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    // A Content-Length body on the upgrade used to stay unread through 101, so
    // run_text_session parsed those octets as the first client frames.
    tester::bdd::scenario("http server rejects WebSocket upgrade with Content-Length body, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        auto seen = std::make_shared<std::atomic<bool>>(false);
        server->ws("/echo").ws([seen](std::string_view) {
            seen->store(true);
            return text_reply{};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        const auto injected = frame_bytes(make_masked_text("INJECTED"sv));
        auto client = net::connect("127.0.0.1", port_s);
        client << "GET /echo HTTP/1.1" << net::crlf
               << "Host: 127.0.0.1:" << port_s << net::crlf
               << "Upgrade: websocket" << net::crlf
               << "Connection: Upgrade" << net::crlf
               << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
               << "Sec-WebSocket-Version: 13" << net::crlf
               << "Content-Length: " << injected.size() << net::crlf
               << net::crlf
               << injected << net::flush;

        auto version = ""s;
        auto status_code = ""s;
        auto reason = ""s;
        client >> version >> status_code;
        std::getline(client, reason);
        check_eq(status_code, "400"s);
        check_false(seen->load());

        auto client0 = net::connect("127.0.0.1", port_s);
        client0 << "GET /echo HTTP/1.1" << net::crlf
                << "Host: 127.0.0.1:" << port_s << net::crlf
                << "Upgrade: websocket" << net::crlf
                << "Connection: Upgrade" << net::crlf
                << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
                << "Sec-WebSocket-Version: 13" << net::crlf
                << "Content-Length: 0" << net::crlf
                << net::crlf << net::flush;

        version.clear();
        status_code.clear();
        reason.clear();
        client0 >> version >> status_code;
        std::getline(client0, reason);
        check_eq(status_code, "101"s);
        auto hs = http::headers{};
        client0 >> hs >> net::crlf;

        require_true(write_frame(client0, make_masked_close()));
        auto close_reply = frame{};
        require_true(read_frame(client0, close_reply) == frame_read::ok);
        check_eq(close_reply.op, opcode::close);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket handler and gate receive the request, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws(R"(/rooms/(\w+))")
            .gate([](const http::request& req, http::headers&) -> std::optional<http::response_with_headers> {
                if(req.capture(1) == "closed"sv)
                    return http::make_error_response(http::status_forbidden, "closed"sv);
                return std::nullopt;
            })
            .ws([](const http::request& req, std::string_view msg) {
                return text_reply{std::format("{} {} {}", req.capture(1), req.query("user"sv).value_or("-"sv), msg)};
            });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto upgrade = [&](std::string_view target) {
            auto client = net::connect("127.0.0.1", port_s);
            client.read_timeout(2s);
            client << "GET " << target << " HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "Upgrade: websocket" << net::crlf
                   << "Connection: Upgrade" << net::crlf
                   << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
                   << "Sec-WebSocket-Version: 13" << net::crlf
                   << net::crlf << net::flush;
            auto version = ""s;
            auto status_code = ""s;
            auto reason = ""s;
            client >> version >> status_code;
            std::getline(client, reason);
            return std::pair{std::move(client), status_code};
        };

        auto [closed, closed_status] = upgrade("/rooms/closed");
        check_eq(closed_status, "403"s);

        auto [client, status_code] = upgrade("/rooms/lobby?user=ann");
        require_true(status_code == "101"s);
        auto hs = http::headers{};
        client >> hs >> net::crlf;

        require_true(write_frame(client, make_masked_text("hello"sv)));
        auto reply = frame{};
        require_true(read_frame(client, reply) == frame_read::ok);
        check_eq(payload_as_string(reply), "lobby ann hello"s);

        require_true(write_frame(client, make_masked_close()));
        auto close_reply = frame{};
        require_true(read_frame(client, close_reply) == frame_read::ok);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket gate rejects a missing or foreign Origin, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/echo")
            .gate([](http::request_view, http::headers& hs) -> std::optional<http::response_with_headers> {
                if(hs.contains("origin"s) and hs["origin"s] == "https://app.example"s)
                    return std::nullopt;
                return http::make_error_response(http::status_forbidden, "Invalid Origin"sv);
            })
            .ws([](std::string_view) {
                return text_reply{};
            });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto status_of = [&](std::string_view origin) {
            auto client = net::connect("127.0.0.1", port_s);
            client.read_timeout(2s);
            client << "GET /echo HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "Upgrade: websocket" << net::crlf
                   << "Connection: Upgrade" << net::crlf
                   << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
                   << "Sec-WebSocket-Version: 13" << net::crlf;
            if(not origin.empty())
                client << "Origin: " << origin << net::crlf;
            client << net::crlf << net::flush;

            auto version = ""s;
            auto status_code = ""s;
            client >> version >> status_code;
            return status_code;
        };

        check_eq(status_of(""), "403"s);
        check_eq(status_of("https://evil.example"), "403"s);
        check_eq(status_of("https://app.example"), "101"s);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("origin_gate guards a websocket route, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/echo")
            .gate(http::middleware::origin_gate({"http://localhost:*"s}))
            .ws([](std::string_view) {
                return text_reply{};
            });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto exchange = [&](std::string_view origin) {
            auto client = net::connect("127.0.0.1", port_s);
            client.read_timeout(2s);
            client << "GET /echo HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "Upgrade: websocket" << net::crlf
                   << "Connection: Upgrade" << net::crlf
                   << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
                   << "Sec-WebSocket-Version: 13" << net::crlf;
            if(not origin.empty())
                client << "Origin: " << origin << net::crlf;
            client << net::crlf << net::flush;

            auto status_line = ""s;
            std::getline(client, status_line);
            if(not status_line.empty() and status_line.back() == '\r')
                status_line.pop_back();
            auto status_code = ""s;
            if(const auto space1 = status_line.find(' '); space1 != std::string::npos)
            {
                const auto rest = status_line.substr(space1 + 1);
                const auto space2 = rest.find(' ');
                status_code = space2 == std::string::npos ? rest : rest.substr(0, space2);
            }
            auto headers_raw = ""s;
            auto line = ""s;
            while(client and std::getline(client, line))
            {
                if(not line.empty() and line.back() == '\r')
                    line.pop_back();
                if(line.empty())
                    break;
                headers_raw += line;
                headers_raw += '\n';
            }
            auto body = ""s;
            if(status_code == "403")
            {
                while(client and std::getline(client, line))
                {
                    body += line;
                    body += '\n';
                }
            }
            return std::tuple{status_code, headers_raw, body};
        };

        const auto [missing_status, missing_headers, missing_body] = exchange("");
        const auto [foreign_status, foreign_headers, foreign_body] = exchange("http://localhost.evil.example");
        const auto [allowed_status, allowed_headers, allowed_body] = exchange("http://localhost:3000");
        check_eq(missing_status, "403"s);
        check_eq(foreign_status, "403"s);
        check_eq(allowed_status, "101"s);
        check_contains(missing_headers, "Content-Type: application/problem+json");
        check_false(missing_headers.contains("Content-Type: text/plain"sv));
        auto content_type_lines = 0;
        for(const auto line : std::string_view{missing_headers} | std::views::split('\n'))
        {
            if(std::string_view{line}.starts_with("Content-Type:"))
                ++content_type_lines;
        }
        check_eq(content_type_lines, 1);
        check_contains(missing_body, R"("type":"forbidden")");
        check_contains(foreign_headers, "Content-Type: application/problem+json");
        check_contains(foreign_body, R"("detail":"Invalid Origin header")");

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket gate denial with CR in Content-Type is 500, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/echo")
            .gate([](const http::request&, http::headers&) {
                http::headers h;
                h.set("content-type"sv, "text/plain\r\nX-Injected: yes"sv);
                return std::optional{http::make_response(http::status_forbidden, "denied"s, std::make_optional(std::move(h)))};
            })
            .ws([](std::string_view) {
                return text_reply{};
            });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto client = net::connect("127.0.0.1", port_s);
        client.read_timeout(2s);
        client << "GET /echo HTTP/1.1" << net::crlf
               << "Host: 127.0.0.1:" << port_s << net::crlf
               << "Upgrade: websocket" << net::crlf
               << "Connection: Upgrade" << net::crlf
               << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
               << "Sec-WebSocket-Version: 13" << net::crlf
               << net::crlf << net::flush;

        auto headers_raw = ""s;
        auto line = ""s;
        auto line_count = 0;
        while(line_count < 40 and client and std::getline(client, line))
        {
            headers_raw += line + "\n";
            ++line_count;
            if(line.empty() or line == "\r")
                break;
        }

        check_contains(headers_raw, "500");
        check_false(headers_raw.contains("X-Injected"sv));
        check_contains(headers_raw, "Content-Type: text/plain; charset=utf-8");

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    // Regression: Upgrade/Connection substring tokens must not switch protocols.
    tester::bdd::scenario("http server rejects substring WebSocket upgrade tokens, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        auto upgraded = std::make_shared<std::atomic<bool>>(false);
        server->ws("/echo").ws([upgraded](std::string_view) {
            upgraded->store(true);
            return text_reply{};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto client = net::connect("127.0.0.1", port_s);
        client << "GET /echo HTTP/1.1" << net::crlf
               << "Host: 127.0.0.1:" << port_s << net::crlf
               << "Upgrade: websocketx" << net::crlf
               << "Connection: upgradeable" << net::crlf
               << "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==" << net::crlf
               << "Sec-WebSocket-Version: 13" << net::crlf
               << net::crlf << net::flush;

        auto version = ""s;
        auto status_code = ""s;
        auto reason = ""s;
        client >> version >> status_code;
        std::getline(client, reason);
        check_true(status_code != "101"s);
        check_false(upgraded->load());

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket::connect send/recv/close echo, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/events").ws([](std::string_view msg) {
            return text_reply{std::string{msg}};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto ws = websocket::connect("127.0.0.1"sv, port_s, "/events"sv);
        require_true(static_cast<bool>(ws));
        require_true(ws.send("hello"sv));
        auto reply = ws.recv();
        require_true(reply.has_value());
        check_eq(*reply, "hello"s);
        ws.close();
        check_true(not ws);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket::connect uri overload echo, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/events").ws([](std::string_view msg) {
            return text_reply{std::string{msg}};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto ws = websocket::connect(net::uri{"ws://127.0.0.1:"s + port_s + "/events"s});
        require_true(static_cast<bool>(ws));
        require_true(ws.send("via-uri"sv));
        auto reply = ws.recv();
        require_true(reply.has_value());
        check_eq(*reply, "via-uri"s);
        ws.close();

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    // Regression: substring match treated Upgrade: websocketx and
    // Connection: upgradeable as a WebSocket handshake (proxy desync risk).
    tester::bdd::scenario("is_websocket_upgrade requires exact header tokens, [net]") = [] {
        auto make = [](std::string_view upgrade, std::string_view connection) {
            http::headers hs;
            hs.set("upgrade", std::string{upgrade});
            hs.set("connection", std::string{connection});
            return hs;
        };

        check_true(is_websocket_upgrade(make("websocket"sv, "Upgrade"sv)));
        check_true(is_websocket_upgrade(make("WebSocket"sv, "keep-alive, Upgrade"sv)));
        check_true(is_websocket_upgrade(make(" websocket "sv, "Upgrade"sv)));

        check_false(is_websocket_upgrade(make("websocketx"sv, "Upgrade"sv)));
        check_false(is_websocket_upgrade(make("xwebsocket"sv, "Upgrade"sv)));
        check_false(is_websocket_upgrade(make("not-websocket"sv, "Upgrade"sv)));
        check_false(is_websocket_upgrade(make("websocket"sv, "upgradeable"sv)));
        check_false(is_websocket_upgrade(make("websocket"sv, "keep-alive, upgradeable"sv)));
    };

    // Regression: default-port URI overload used getaddrinfo service "http" as
    // the Host suffix (Host: example.com:http), which violates RFC 6455 §4.1.
    tester::bdd::scenario("websocket::connect Host header omits service names, [net]") = [] {
        check_eq(net::websocket::detail::host_header("example.com"sv, "http"sv), "example.com"s);
        check_eq(net::websocket::detail::host_header("example.com"sv, "80"sv), "example.com:80"s);
        check_eq(net::websocket::detail::host_header("127.0.0.1"sv, "18093"sv), "127.0.0.1:18093"s);
        check_eq(net::websocket::detail::host_header("[::1]"sv, "http"sv), "[::1]"s);
        check_eq(net::websocket::detail::host_header("[::1]"sv, "8080"sv), "[::1]:8080"s);
    };

    // Regression: bare IPv6 host/port produced Host: ::1:8080 (illegal). RFC 7230
    // uri-host for IPv6 is an IP-literal and requires brackets: [::1]:8080.
    tester::bdd::scenario("websocket::connect Host brackets bare IPv6 literals, [net]") = [] {
        check_eq(net::websocket::detail::host_header("::1"sv, "8080"sv), "[::1]:8080"s);
        check_eq(net::websocket::detail::host_header("::1"sv, "http"sv), "[::1]"s);
        check_eq(
            net::websocket::detail::host_header("2001:db8::1"sv, "443"sv),
            "[2001:db8::1]:443"s);
        // Already-bracketed hosts (URI authority form) must not be double-wrapped.
        check_eq(net::websocket::detail::host_header("[::1]"sv, "8080"sv), "[::1]:8080"s);
        check_eq(net::websocket::detail::host_header("[::1]"sv, "http"sv), "[::1]"s);
    };

    tester::bdd::scenario("websocket::connect uri Host uses numeric port only, [net]") = [] {
        if(not network_tests_enabled())
            return;

        using namespace std::chrono_literals;

        auto acc = net::acceptor{"127.0.0.1", "0"};
        const auto port = std::to_string(acc.bound_port());
        auto peer_ready = std::promise<void>{};
        auto peer_ready_future = peer_ready.get_future();
        auto seen_host = std::promise<std::string>{};
        auto seen_host_future = seen_host.get_future();

        std::thread peer_thread{[&] {
            try
            {
                peer_ready.set_value();
                auto [stream, client, client_port] = acc.accept();
                auto method = ""s;
                auto target = ""s;
                auto version = ""s;
                stream >> method >> target >> version;
                auto discard = ""s;
                std::getline(stream, discard);
                auto hs = http::headers{};
                stream >> hs >> net::crlf;
                seen_host.set_value(hs.contains("host") ? hs["host"] : ""s);
            }
            catch(...)
            {
                try { peer_ready.set_value(); } catch(...) {}
                try { seen_host.set_value(""s); } catch(...) {}
            }
        }};

        require_true(peer_ready_future.wait_for(3s) == std::future_status::ready);

        auto threw = false;
        try
        {
            auto ws = websocket::connect(
                net::uri{"ws://127.0.0.1:" + port + "/events"}, 300ms);
            (void)ws;
        }
        catch(const std::runtime_error&)
        {
            // Peer never completes the upgrade; connect may throw after sending.
            threw = true;
        }
        (void)threw;

        require_true(seen_host_future.wait_for(3s) == std::future_status::ready);
        check_eq(seen_host_future.get(), "127.0.0.1:" + port);

        if(peer_thread.joinable())
            peer_thread.join();
    };

    tester::bdd::scenario("websocket::connect rejects CR LF in host or path, [net]") = [] {
        using namespace std::chrono_literals;

        auto threw_host = false;
        try
        {
            (void)websocket::connect("127.0.0.1\r\nX: y"sv, "9"sv, "/"sv, 100ms);
        }
        catch(const std::runtime_error& e)
        {
            threw_host = std::string_view{e.what()}.contains("CR, LF, or NUL"sv);
        }
        check_true(threw_host);

        auto threw_path = false;
        try
        {
            (void)websocket::connect("127.0.0.1"sv, "9"sv, "/x\r\nX: y"sv, 100ms);
        }
        catch(const std::runtime_error& e)
        {
            threw_path = std::string_view{e.what()}.contains("CR, LF, or NUL"sv);
        }
        check_true(threw_path);
    };

    // Regression: connect() used to block forever on the upgrade response after
    // TCP succeeded. A peer that accepts then stays silent must time out.
    tester::bdd::scenario("websocket::connect times out on silent upgrade peer, [net]") = [] {
        if(not network_tests_enabled())
            return;

        using namespace std::chrono_literals;

        auto acc = net::acceptor{"127.0.0.1", "0"};
        const auto port = std::to_string(acc.bound_port());
        auto peer_ready = std::promise<void>{};
        auto peer_ready_future = peer_ready.get_future();
        auto stop_peer = std::atomic<bool>{false};

        std::thread peer_thread{[&] {
            try
            {
                peer_ready.set_value();
                auto [stream, client, client_port] = acc.accept();
                // Accept TCP but never send an HTTP upgrade response.
                while(not stop_peer.load())
                    std::this_thread::sleep_for(20ms);
            }
            catch(...)
            {
                try { peer_ready.set_value(); } catch(...) {}
            }
        }};

        require_true(peer_ready_future.wait_for(3s) == std::future_status::ready);

        auto threw = false;
        auto timed_out = false;
        const auto started = std::chrono::steady_clock::now();
        try
        {
            auto ws = websocket::connect("127.0.0.1"sv, port, "/"sv, 300ms);
            (void)ws;
        }
        catch(const std::runtime_error& e)
        {
            threw = true;
            timed_out = std::string_view{e.what()}.contains("handshake timeout"sv);
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;

        check_true(threw);
        check_true(timed_out);
        check_true(elapsed < 2s);
        check_true(elapsed >= 200ms);

        stop_peer = true;
        if(peer_thread.joinable())
            peer_thread.join();
    };

    // Regression: waiting only for the first readable byte still hung in
    // blocking >>/getline when the peer sent a truncated status line/headers.
    tester::bdd::scenario("websocket::connect times out on truncated upgrade response, [net]") = [] {
        if(not network_tests_enabled())
            return;

        using namespace std::chrono_literals;

        auto acc = net::acceptor{"127.0.0.1", "0"};
        const auto port = std::to_string(acc.bound_port());
        auto peer_ready = std::promise<void>{};
        auto peer_ready_future = peer_ready.get_future();
        auto stop_peer = std::atomic<bool>{false};

        std::thread peer_thread{[&] {
            try
            {
                peer_ready.set_value();
                auto [stream, client, client_port] = acc.accept();

                auto method = ""s;
                auto target = ""s;
                auto version = ""s;
                stream >> method >> target >> version;
                auto discard = ""s;
                std::getline(stream, discard);
                auto hs = http::headers{};
                stream >> hs >> net::crlf;

                // Partial 101 response: enough for wait_for to succeed once,
                // but never the terminating blank line that ends HTTP headers.
                stream << "HTTP/1.1 101 Switching Protocols" << net::crlf
                       << "Upgrade: websocket" << net::crlf
                       << net::flush;

                while(not stop_peer.load())
                    std::this_thread::sleep_for(20ms);
            }
            catch(...)
            {
                try { peer_ready.set_value(); } catch(...) {}
            }
        }};

        require_true(peer_ready_future.wait_for(3s) == std::future_status::ready);

        auto threw = false;
        auto timed_out = false;
        const auto started = std::chrono::steady_clock::now();
        try
        {
            auto ws = websocket::connect("127.0.0.1"sv, port, "/"sv, 300ms);
            (void)ws;
        }
        catch(const std::runtime_error& e)
        {
            threw = true;
            timed_out = std::string_view{e.what()}.contains("handshake timeout"sv);
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;

        check_true(threw);
        check_true(timed_out);
        check_true(elapsed < 2s);
        check_true(elapsed >= 200ms);

        stop_peer = true;
        if(peer_thread.joinable())
            peer_thread.join();
    };

    // Regression: close() used to drain forever waiting for a peer close frame.
    // A peer that completes the upgrade but never replies must not hang the client.
    tester::bdd::scenario("websocket::connect close times out on silent peer, [net]") = [] {
        if(not network_tests_enabled())
            return;

        using namespace std::chrono_literals;

        auto acc = net::acceptor{"127.0.0.1", "0"};
        const auto port = std::to_string(acc.bound_port());
        auto peer_ready = std::promise<void>{};
        auto peer_ready_future = peer_ready.get_future();
        auto stop_peer = std::atomic<bool>{false};

        std::thread peer_thread{[&] {
            try
            {
                peer_ready.set_value();
                auto [stream, client, client_port] = acc.accept();

                auto method = ""s;
                auto target = ""s;
                auto version = ""s;
                stream >> method >> target >> version;
                auto discard = ""s;
                std::getline(stream, discard);
                auto hs = http::headers{};
                stream >> hs >> net::crlf;
                if(not hs.contains("sec-websocket-key"))
                    return;
                const auto accept = sec_websocket_accept(hs["sec-websocket-key"]);

                stream << "HTTP/1.1 101 Switching Protocols" << net::crlf
                       << "Upgrade: websocket" << net::crlf
                       << "Connection: Upgrade" << net::crlf
                       << "Sec-WebSocket-Accept: " << accept << net::crlf
                       << net::crlf << net::flush;

                // Stay open without answering the client's close frame.
                while(not stop_peer.load())
                    std::this_thread::sleep_for(20ms);
            }
            catch(...)
            {
                try { peer_ready.set_value(); } catch(...) {}
            }
        }};

        require_true(peer_ready_future.wait_for(3s) == std::future_status::ready);

        auto ws = websocket::connect("127.0.0.1"sv, port, "/"sv);
        require_true(static_cast<bool>(ws));

        const auto started = std::chrono::steady_clock::now();
        ws.close(close_normal, 300ms);
        const auto elapsed = std::chrono::steady_clock::now() - started;

        check_true(not ws);
        // Must return near the drain budget, not hang on blocking recv.
        check_true(elapsed < 2s);
        check_true(elapsed >= 200ms);

        stop_peer = true;
        if(peer_thread.joinable())
            peer_thread.join();
    };

    // Regression: bounding only wait_for still hung in read_frame when the peer
    // sent a truncated frame (first byte readable, rest never arrives).
    tester::bdd::scenario("websocket::connect close times out on truncated peer frame, [net]") = [] {
        if(not network_tests_enabled())
            return;

        using namespace std::chrono_literals;

        auto acc = net::acceptor{"127.0.0.1", "0"};
        const auto port = std::to_string(acc.bound_port());
        auto peer_ready = std::promise<void>{};
        auto peer_ready_future = peer_ready.get_future();
        auto stop_peer = std::atomic<bool>{false};

        std::thread peer_thread{[&] {
            try
            {
                peer_ready.set_value();
                auto [stream, client, client_port] = acc.accept();

                auto method = ""s;
                auto target = ""s;
                auto version = ""s;
                stream >> method >> target >> version;
                auto discard = ""s;
                std::getline(stream, discard);
                auto hs = http::headers{};
                stream >> hs >> net::crlf;
                if(not hs.contains("sec-websocket-key"))
                    return;
                const auto accept = sec_websocket_accept(hs["sec-websocket-key"]);

                stream << "HTTP/1.1 101 Switching Protocols" << net::crlf
                       << "Upgrade: websocket" << net::crlf
                       << "Connection: Upgrade" << net::crlf
                       << "Sec-WebSocket-Accept: " << accept << net::crlf
                       << net::crlf << net::flush;

                // One header byte of a text frame — wait_for succeeds, but the
                // second header byte / payload never arrives.
                stream.put(static_cast<char>(0x81));
                stream.flush();

                while(not stop_peer.load())
                    std::this_thread::sleep_for(20ms);
            }
            catch(...)
            {
                try { peer_ready.set_value(); } catch(...) {}
            }
        }};

        require_true(peer_ready_future.wait_for(3s) == std::future_status::ready);

        auto ws = websocket::connect("127.0.0.1"sv, port, "/"sv);
        require_true(static_cast<bool>(ws));

        const auto started = std::chrono::steady_clock::now();
        ws.close(close_normal, 300ms);
        const auto elapsed = std::chrono::steady_clock::now() - started;

        check_true(not ws);
        check_true(elapsed < 2s);
        check_true(elapsed >= 200ms);

        stop_peer = true;
        if(peer_thread.joinable())
            peer_thread.join();
    };

    // Large text frames exercise istream::read via endpointbuf::xsgetn's bulk path
    // (payload > tcp_buffer_size). A short recv must not abort the frame.
    tester::bdd::scenario("websocket::connect echoes large text payload, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->ws("/big").ws([](std::string_view msg) {
            return text_reply{std::string{msg}};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto payload = std::string(tcp_buffer_size + 2048, 'W');
        for(std::size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<char>('A' + static_cast<int>(i % 26));

        auto ws = websocket::connect("127.0.0.1"sv, port_s, "/big"sv);
        require_true(ws.send(payload));
        auto reply = ws.recv();
        require_true(reply.has_value());
        check_eq(*reply, payload);
        ws.close();

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    tester::bdd::scenario("websocket::connect read_loop collects text, [net]") = [] {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        auto count = std::make_shared<int>(0);
        server->ws("/events").ws([count](std::string_view msg) {
            ++(*count);
            return text_reply{std::string{msg} + "-" + std::to_string(*count)};
        });

        using namespace std::chrono_literals;
        auto [server_thread, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        std::this_thread::sleep_for(50ms);

        auto ws = websocket::connect("127.0.0.1"sv, port_s, "/events"sv);
        require_true(ws.send("a"sv));
        require_true(ws.send("b"sv));

        auto seen = std::vector<std::string>{};
        ws.read_loop([&](std::string_view msg) {
            seen.emplace_back(msg);
            if(seen.size() == 2u)
                ws.close();
        });
        require_true(seen.size() == 2u);
        check_eq(seen[0], "a-1"s);
        check_eq(seen[1], "b-2"s);

        server->stop();
        if(server_thread.joinable())
            server_thread.join();
    };

    return true;
}

const auto _ = register_websocket_tests();
