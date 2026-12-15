// Copyright (c) 2025-2026 Kaius Ruokonen. All rights reserved.
// SPDX-License-Identifier: MIT
// See the LICENSE file in the project root for full license text.

module net;
import tester;
import std;

using namespace net;

namespace {
using namespace std::string_literals;
using namespace std::string_view_literals;
using namespace std::chrono_literals;
using tester::basic::test_case;
using tester::assertions::require_eq;
using tester::assertions::require_true;
using tester::assertions::require_throws;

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

inline std::pair<joining_server_thread, std::uint16_t> listen_ephemeral(
    const std::shared_ptr<http::server>& server)
{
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

} // namespace

auto register_http_client_tests()
{
    test_case("http client round-trip GET and POST, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->get("/ping").json(R"({"ok":true})"s);
        server->post("/echo").response(
            "application/json"sv,
            [](auto, auto body, auto&)
            {
                return http::make_response(http::status_ok, std::string{body});
            });

        auto [listener, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);

        {
            auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/ping"sv);
            require_true(res.ok());
            require_eq(res.status_code, 200);
            require_true(res.body.contains("ok"sv));
        }

        {
            auto hdrs = http::headers{};
            hdrs.set("authorization"s, "Basic Zm9vOmJhcg=="s);
            auto res = http::client::request(
                "127.0.0.1"sv, port_s, "POST"sv, "/echo"sv, hdrs, R"({"n":1})"sv);
            require_true(res.ok());
            require_eq(res.body, R"({"n":1})"s);
        }
    };

    test_case("http client reuses a connection and opens another after the peer closes it, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->read_timeout(200ms);
        auto ports = std::vector<std::string>{};
        auto peers_mutex = std::mutex{};
        server->get("/ping").response(
            "application/json"sv,
            [&](http::request req, auto, auto&)
            {
                auto lock = std::lock_guard{peers_mutex};
                ports.emplace_back(req.peer_port);
                return http::make_response(http::status_ok, R"({"ok":true})"s);
            });

        auto [listener, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);

        const auto first = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/ping"sv);
        require_true(first.ok());
        require_true(first.headers.value_or("connection"sv, ""s).contains("keep-alive"sv));
        require_true(http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/ping"sv).ok());
        std::this_thread::sleep_for(400ms);
        require_true(http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/ping"sv).ok());
        require_eq(ports.size(), 3uz);
        require_true(not ports[0].empty());
        require_eq(ports[0], ports[1]);
        require_true(ports[0] != ports[2]);
    };

    test_case("http client fail-fast on bad args and missing peer, [net][http-client]") = []
    {
        require_throws([]
        {
            (void)http::client::request(""sv, "80"sv, "GET"sv, "/"sv);
        });
        if(not network_tests_enabled())
            return;
        require_throws([]
        {
            (void)http::client::request(
                "127.0.0.1"sv, "1"sv, "GET"sv, "/"sv, {}, {}, 200ms);
        });
    };

    test_case("http client io_timeout bounds the wait for the response, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->get("/slow").response(
            "application/json"sv,
            [](auto, auto, auto&)
            {
                std::this_thread::sleep_for(600ms);
                return http::make_response(http::status_ok, R"({"ok":true})"s);
            });

        auto [listener, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);

        // Gives up before the server answers.
        {
            const auto start = std::chrono::steady_clock::now();
            auto error = ""s;
            try
            {
                (void)http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/slow"sv, {}, {}, 1s, 150ms);
            }
            catch(const std::runtime_error& e)
            {
                error = e.what();
            }
            require_true(error.contains("timed out"sv));
            require_true(std::chrono::steady_clock::now() - start < 500ms);
        }

        // A longer io_timeout, or none, waits for the answer.
        require_true(http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/slow"sv, {}, {}, 1s, 3s).ok());
        require_true(http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/slow"sv).ok());
    };

    test_case("http client sends traceparent only from the current scope, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        auto server = std::make_shared<http::server>();
        server->get("/trace").response(
            "text/plain"sv,
            [](auto, auto, auto& hdr)
            {
                const auto inbound = hdr.try_get("traceparent"sv).value_or(""sv);
                return http::make_response(http::status_ok, std::string{inbound});
            });

        auto [listener, port] = listen_ephemeral(server);
        require_true(port != 0);
        const auto port_s = std::to_string(port);
        const auto known = "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01"s;

        {
            auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/trace"sv);
            require_true(res.ok());
            require_eq(res.body, ""s);
            const auto echoed = res.headers.try_get("traceresponse"sv).value_or(""sv);
            require_true(trace::parse_traceparent(echoed).has_value());
        }

        {
            const auto scope = trace::scope{trace::adopt(known, {})};
            auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/trace"sv);
            require_true(res.ok());
            const auto sent = trace::parse_traceparent(res.body);
            require_true(sent.has_value());
            require_eq(sent->trace_id, "0af7651916cd43dd8448eb211c80319c"s);
            const auto echoed = trace::parse_traceparent(res.headers.try_get("traceresponse"sv).value_or(""sv));
            require_true(echoed.has_value());
            require_eq(echoed->trace_id, sent->trace_id);
            require_true(echoed->span_id != sent->span_id);
        }

        {
            auto hdrs = http::headers{};
            hdrs.set("traceparent"s, "not-a-trace"s);
            auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/trace"sv, hdrs);
            require_true(res.ok());
            require_eq(res.body, "not-a-trace"s);
            const auto echoed = trace::parse_traceparent(res.headers.try_get("traceresponse"sv).value_or(""sv));
            require_true(echoed.has_value());
            require_true(echoed->trace_id != "not-a-trace"s);
        }
    };

    test_case("http client refuses an oversized head, an oversized body, and Transfer-Encoding, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        auto ask = [](std::string payload, std::size_t max_head, std::size_t max_body)
        {
            auto door = net::acceptor{"127.0.0.1"sv, "0"sv};
            door.timeout(2s);
            auto thread = std::thread{[&door, payload]
            {
                try
                {
                    auto [stream, host, port] = door.accept();
                    static_cast<void>(host);
                    static_cast<void>(port);
                    stream << payload << net::flush;
                }
                catch(...) {}
            }};
            auto joined = false;
            auto finish = [&]
            {
                if(joined)
                    return;
                door.close();
                if(thread.joinable())
                    thread.join();
                joined = true;
            };
            auto error = ""s;
            auto body = ""s;
            try
            {
                const auto port_s = std::to_string(door.bound_port());
                auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/"sv, {}, {}, 1s, 500ms, max_head, max_body);
                body = std::move(res.body);
            }
            catch(const std::runtime_error& e)
            {
                error = e.what();
            }
            finish();
            return std::pair{error, body};
        };

        const auto huge_head = "HTTP/1.1 200 OK\r\nX-Padding: "s + std::string(80, 'a') + "\r\n\r\n"s;
        const auto [head_error, head_body] = ask(huge_head, 32, 1024);
        static_cast<void>(head_body);
        require_true(head_error.contains("headers too large"sv));

        const auto [body_error, body_text] = ask("HTTP/1.1 200 OK\r\nContent-Length: 64\r\n\r\n"s, 1024, 8);
        static_cast<void>(body_text);
        require_true(body_error.contains("body too large"sv));

        const auto [te_error, te_body] = ask("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"s, 1024, 1024);
        static_cast<void>(te_body);
        require_true(te_error.contains("Transfer-Encoding"sv));

        const auto [ok_error, ok_body] = ask("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nping"s, 1024, 1024);
        require_eq(ok_error, ""s);
        require_eq(ok_body, "ping"s);

        const auto [eof_error, eof_body] = ask("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello"s, 1024, 1024);
        require_eq(eof_error, ""s);
        require_eq(eof_body, "hello"s);
    };

    test_case("http client skips an interim 1xx and keeps 101, [net][http-client]") = []
    {
        if(not network_tests_enabled())
            return;

        struct answer
        {
            std::string error;
            int status = 0;
            std::string body;
        };
        auto ask = [](std::string payload)
        {
            auto door = net::acceptor{"127.0.0.1"sv, "0"sv};
            door.timeout(2s);
            auto thread = std::thread{[&door, payload]
            {
                try
                {
                    auto [stream, host, port] = door.accept();
                    static_cast<void>(host);
                    static_cast<void>(port);
                    stream << payload << net::flush;
                }
                catch(...) {}
            }};
            auto joined = false;
            auto finish = [&]
            {
                if(joined)
                    return;
                door.close();
                if(thread.joinable())
                    thread.join();
                joined = true;
            };
            auto result = answer{};
            try
            {
                const auto port_s = std::to_string(door.bound_port());
                auto res = http::client::request("127.0.0.1"sv, port_s, "GET"sv, "/"sv, {}, {}, 1s, 500ms);
                result.status = res.status_code;
                result.body = std::move(res.body);
            }
            catch(const std::runtime_error& e)
            {
                result.error = e.what();
            }
            finish();
            return result;
        };

        const auto continued = ask("HTTP/1.1 100 Continue\r\nContent-Length: 4\r\n\r\nHTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nping"s);
        require_eq(continued.error, ""s);
        require_eq(continued.status, 200);
        require_eq(continued.body, "ping"s);

        const auto switching = ask("HTTP/1.1 101 Switching Protocols\r\nContent-Length: 0\r\n\r\n"s);
        require_eq(switching.error, ""s);
        require_eq(switching.status, 101);
        require_eq(switching.body, ""s);

        auto flood = ""s;
        for(auto n = 0; n < 9; ++n)
            flood += "HTTP/1.1 100 Continue\r\n\r\n"s;
        flood += "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"s;
        const auto too_many = ask(flood);
        require_true(too_many.error.contains("interim"sv));
    };

    return 0;
}

const auto _ = register_http_client_tests();
