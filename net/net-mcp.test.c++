// Copyright (c) 2025-2026 Kaius Ruokonen. All rights reserved.
// SPDX-License-Identifier: MIT
// See the LICENSE file in the project root for full license text.

module net;
import :mcp;
import :sse;
import tester;
import std;

using namespace http::mcp;
using namespace std::string_literals;
using namespace std::string_view_literals;

namespace {

using tester::assertions::check_eq;
using tester::assertions::check_false;
using tester::assertions::check_true;
using tester::assertions::check_contains;
using tester::assertions::require_true;
using tester::assertions::require_eq;

inline bool network_tests_enabled()
{
    if(const auto* v = std::getenv("NET_DISABLE_NETWORK_TESTS"))
        return std::string_view{v} != "1";
    return true;
}

// Keep a session handler alive without draining POSTs. Must probe the stream
// (send_comment) so server->stop()'s socket shutdown is observed — iostream
// good() stays true until the next write, so a sleep-only closed() loop hangs
// the handler thread and blocks listen()/join forever.
inline void hold_session_until_closed(session& sess)
{
    using namespace std::chrono_literals;
    while(not sess.closed())
    {
        if(not sess.send_comment())
            break;
        std::this_thread::sleep_for(50ms);
    }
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

// Bind 127.0.0.1:0 and return {server_thread, bound_port}. Port 0 means bind failed.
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
            server->listen("127.0.0.1", "0", [server, port, bound]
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
    if(bound_future.wait_for(2s) != std::future_status::ready)
        return {joining_server_thread{server, std::move(t)}, 0};
    return {joining_server_thread{server, std::move(t)}, *port};
}

// Parse `event:` / `data:` pairs from an SSE body (v1 subset).
inline std::vector<std::pair<std::string, std::string>> parse_sse_events(std::string_view body)
{
    auto events = std::vector<std::pair<std::string, std::string>>{};
    auto event = ""s;
    auto data = ""s;
    auto append_data = [&](std::string_view line)
    {
        if(not data.empty())
            data.push_back('\n');
        data.append(line);
    };

    while(not body.empty())
    {
        const auto nl = body.find('\n');
        auto line = nl == std::string_view::npos ? body : body.substr(0, nl);
        if(not line.empty() and line.back() == '\r')
            line.remove_suffix(1);
        if(nl == std::string_view::npos)
            body = {};
        else
            body.remove_prefix(nl + 1);

        if(line.empty())
        {
            if(not event.empty() or not data.empty())
                events.emplace_back(std::move(event), std::move(data));
            event.clear();
            data.clear();
            continue;
        }
        if(line.starts_with(":"sv))
            continue;
        if(line.starts_with("event:"sv))
        {
            auto v = line.substr(6);
            if(v.starts_with(' '))
                v.remove_prefix(1);
            event = std::string{v};
        }
        else if(line.starts_with("data:"sv))
        {
            auto v = line.substr(5);
            if(v.starts_with(' '))
                v.remove_prefix(1);
            append_data(v);
        }
    }
    return events;
}

auto register_mcp_tests()
{
    using namespace tester::basic;

    test_case("MCP session recv observes stream close without CV notify, [net]") = []
    {
        // Regression: recv() with the default unbounded timeout used cv.wait and
        // was only woken by POST enqueue or erase_session. When the SSE stream
        // failed (client disconnect after a write, or failbit set), ready()'s
        // m_stream.closed() clause was never re-checked, so the handler thread
        // hung and wait_for_handlers() could block forever after stop().
        section("unbounded recv returns once SSE stream is not good") = []
        {
            using namespace std::chrono_literals;

            auto ss = std::stringstream{};
            auto stream = http::sse::session{ss};
            auto state = std::make_shared<http::mcp::detail::session_state>(
                "deadbeefdeadbeefdeadbeefdeadbeef");
            auto sess = session{state, stream};

            auto done = std::promise<std::optional<std::string>>{};
            auto fut = done.get_future();
            std::thread waiter{[&]
            {
                done.set_value(sess.recv());
            }};

            std::this_thread::sleep_for(20ms);
            ss.setstate(std::ios::badbit);

            require_eq(fut.wait_for(2s), std::future_status::ready);
            check_false(fut.get().has_value());
            if(waiter.joinable())
                waiter.join();
        };
    };

    test_case("MCP query_param and session id helpers, [net]") = []
    {
        section("query_param extracts session_id") = []
        {
            const auto sid = query_param("/messages/?session_id=abc123&x=1", "session_id");
            require_true(sid.has_value());
            check_eq(*sid, "abc123"s);
            check_false(query_param("/messages/", "session_id").has_value());
            check_false(query_param("/messages/?foo=1", "session_id").has_value());
        };

        section("make_session_id is 32 hex chars") = []
        {
            const auto id = make_session_id();
            check_eq(id.size(), 32u);
            check_true(std::ranges::all_of(id, [](char c) {
                return (c >= '0' and c <= '9') or (c >= 'a' and c <= 'f');
            }));
        };
    };

    test_case("MCP SSE transport session + POST path, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("endpoint event, POST 202, message echo, unknown session 404") = []
        {
            using namespace std::chrono_literals;

            auto server = std::make_shared<http::server>();
            auto transport = std::make_shared<sse_transport>("/messages/");
            auto got_post = std::make_shared<std::string>();

            transport->attach(*server, "/sse", [got_post](session& sess) {
                if(auto msg = sess.recv(3s))
                {
                    *got_post = *msg;
                    sess.send_message(*msg);
                }
            });
            server->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(server);
            const auto port_s = std::to_string(port);

            auto endpoint_data = ""s;
            auto message_data = ""s;
            auto post_status = ""s;
            auto missing_status = ""s;
            auto posted = false;

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    // Skip response headers.
                    std::string line;
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        auto events = parse_sse_events(body);
                        for(const auto& [ev, data] : events)
                        {
                            if(ev == "endpoint" and endpoint_data.empty())
                                endpoint_data = data;
                            if(ev == "message" and message_data.empty())
                                message_data = data;
                        }
                        if(not posted and not endpoint_data.empty())
                        {
                            posted = true;
                            const auto q = endpoint_data.find("session_id=");
                            if(q == std::string::npos)
                                break;
                            const auto sid = endpoint_data.substr(q + "session_id="sv.size());
                            auto post = net::connect("127.0.0.1", port_s);
                            const auto payload = R"({"jsonrpc":"2.0","id":1,"method":"ping"})"s;
                            post << "POST /messages/?session_id=" << sid << " HTTP/1.1" << net::crlf
                                 << "Host: 127.0.0.1:" << port_s << net::crlf
                                 << "Content-Type: application/json" << net::crlf
                                 << "Content-Length: " << payload.size() << net::crlf
                                 << "Connection: close" << net::crlf
                                 << net::crlf
                                 << payload
                                 << net::flush;
                            if(std::getline(post, line))
                            {
                                if(not line.empty() and line.back() == '\r')
                                    line.pop_back();
                                post_status = line;
                            }

                            // Unknown session → 404
                            auto bad = net::connect("127.0.0.1", port_s);
                            bad << "POST /messages/?session_id=deadbeefdeadbeefdeadbeefdeadbeef HTTP/1.1" << net::crlf
                                << "Host: 127.0.0.1:" << port_s << net::crlf
                                << "Content-Type: application/json" << net::crlf
                                << "Content-Length: 2" << net::crlf
                                << "Connection: close" << net::crlf
                                << net::crlf
                                << "{}"
                                << net::flush;
                            if(std::getline(bad, line))
                            {
                                if(not line.empty() and line.back() == '\r')
                                    line.pop_back();
                                missing_status = line;
                            }
                        }
                        if(not message_data.empty())
                            break;
                        if(body.size() > 8192)
                            break;
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                server->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(endpoint_data, "/messages/?session_id=");
            check_eq(endpoint_data.find('&'), std::string::npos);
            check_contains(post_status, "202");
            check_contains(missing_status, "404");
            check_eq(*got_post, R"({"jsonrpc":"2.0","id":1,"method":"ping"})"s);
            check_eq(message_data, *got_post);
            check_eq(transport->active_sessions(), 0u);
        };

        section("POST returns 503 when per-session inbound queue is full") = []
        {
            using namespace std::chrono_literals;

            auto server = std::make_shared<http::server>();
            auto transport = std::make_shared<sse_transport>("/messages/");
            transport->max_pending_messages(2);
            transport->max_pending_bytes(1u << 20);

            // Hold the session open without draining POSTs.
            transport->attach(*server, "/sse", [](session& sess) {
                hold_session_until_closed(sess);
            });
            server->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(server);
            const auto port_s = std::to_string(port);

            auto endpoint_data = ""s;
            auto first_status = ""s;
            auto second_status = ""s;
            auto third_status = ""s;

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    std::string line;
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        for(const auto& [ev, data] : parse_sse_events(body))
                        {
                            if(ev == "endpoint" and endpoint_data.empty())
                                endpoint_data = data;
                        }
                        if(not endpoint_data.empty())
                            break;
                        if(body.size() > 8192)
                            break;
                    }

                    require_true(not endpoint_data.empty());
                    const auto q = endpoint_data.find("session_id=");
                    require_true(q != std::string::npos);
                    const auto sid = endpoint_data.substr(q + "session_id="sv.size());
                    const auto payload = R"({"jsonrpc":"2.0","id":1,"method":"ping"})"s;

                    auto post_once = [&](std::string& status_out) {
                        auto post = net::connect("127.0.0.1", port_s);
                        post << "POST /messages/?session_id=" << sid << " HTTP/1.1" << net::crlf
                             << "Host: 127.0.0.1:" << port_s << net::crlf
                             << "Content-Type: application/json" << net::crlf
                             << "Content-Length: " << payload.size() << net::crlf
                             << "Connection: close" << net::crlf
                             << net::crlf
                             << payload
                             << net::flush;
                        if(std::getline(post, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            status_out = line;
                        }
                    };

                    post_once(first_status);
                    post_once(second_status);
                    post_once(third_status);
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                server->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(first_status, "202");
            check_contains(second_status, "202");
            check_contains(third_status, "503");
        };

        section("POST returns 503 when per-session pending bytes are exceeded") = []
        {
            using namespace std::chrono_literals;

            auto server = std::make_shared<http::server>();
            auto transport = std::make_shared<sse_transport>("/messages/");
            transport->max_pending_messages(256);
            transport->max_pending_bytes(16);

            transport->attach(*server, "/sse", [](session& sess) {
                hold_session_until_closed(sess);
            });
            server->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(server);
            const auto port_s = std::to_string(port);

            auto endpoint_data = ""s;
            auto status = ""s;

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    std::string line;
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        for(const auto& [ev, data] : parse_sse_events(body))
                        {
                            if(ev == "endpoint" and endpoint_data.empty())
                                endpoint_data = data;
                        }
                        if(not endpoint_data.empty())
                            break;
                        if(body.size() > 8192)
                            break;
                    }

                    require_true(not endpoint_data.empty());
                    const auto q = endpoint_data.find("session_id=");
                    require_true(q != std::string::npos);
                    const auto sid = endpoint_data.substr(q + "session_id="sv.size());
                    // 32-byte body exceeds the 16-byte pending cap.
                    const auto payload = R"({"jsonrpc":"2.0","id":1,"method":"ping"})"s;
                    require_true(payload.size() > 16u);

                    auto post = net::connect("127.0.0.1", port_s);
                    post << "POST /messages/?session_id=" << sid << " HTTP/1.1" << net::crlf
                         << "Host: 127.0.0.1:" << port_s << net::crlf
                         << "Content-Type: application/json" << net::crlf
                         << "Content-Length: " << payload.size() << net::crlf
                         << "Connection: close" << net::crlf
                         << net::crlf
                         << payload
                         << net::flush;
                    if(std::getline(post, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        status = line;
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                server->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(status, "503");
        };
    };

    test_case("MCP JSON-RPC dispatch, [net]") = []
    {
        const auto info = server_info{.name = "test"s, .version = "0.1.0"s};
        const auto list = [] {
            return std::vector<tool_spec>{
                {.name = "echo"s, .description = "Echo text"s},
            };
        };
        const auto call = [](std::string_view name, std::string_view args) -> tool_result {
            check_eq(name, "echo"sv);
            return {.text = std::string{args}, .is_error = false};
        };

        section("initialize / ping / notifications") = [info, list, call]
        {
            const auto init = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})",
                info,
                list,
                call);
            require_true(init.has_value());
            check_contains(*init, R"("protocolVersion":"2024-11-05")");
            check_contains(*init, R"("name":"test")");
            check_contains(*init, R"("capabilities":{"tools":{}})");

            const auto modern = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})",
                info,
                list,
                call);
            require_true(modern.has_value());
            check_contains(*modern, R"("protocolVersion":"2025-11-25")");

            const auto legacy = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})",
                info,
                list,
                call);
            require_true(legacy.has_value());
            check_contains(*legacy, R"("protocolVersion":"2024-11-05")");

            const auto streamable = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})",
                info,
                list,
                call,
                latest_protocol_version);
            require_true(streamable.has_value());
            check_contains(*streamable, R"("protocolVersion":"2025-11-25")");

            check_false(handle_json_rpc(
                R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
                info,
                list,
                call).has_value());

            const auto pong = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":2,"method":"ping"})",
                info,
                list,
                call);
            require_true(pong.has_value());
            check_eq(*pong, R"({"jsonrpc":"2.0","id":2,"result":{}})"s);
        };

        section("tools/list and tools/call") = [info, list, call]
        {
            const auto listed = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})",
                info,
                list,
                call);
            require_true(listed.has_value());
            check_contains(*listed, R"("name":"echo")");
            check_contains(*listed, R"("description":"Echo text")");

            const auto called = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"x":1}}})",
                info,
                list,
                call);
            require_true(called.has_value());
            check_contains(*called, R"("text":"{\"x\":1}")");
            check_false(called->contains("isError"));
        };

        section("unknown method and unknown tool") = [info, list, call]
        {
            const auto unknown_method = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":5,"method":"nope"})",
                info,
                list,
                call);
            require_true(unknown_method.has_value());
            check_contains(*unknown_method, R"("code":-32601)");

            const auto unknown_tool = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"missing","arguments":{}}})",
                info,
                list,
                call);
            require_true(unknown_tool.has_value());
            check_contains(*unknown_tool, R"("code":-32601)");
            check_contains(*unknown_tool, "Unknown tool: missing");
        };

        section("tool error becomes isError content") = [info, list]
        {
            const auto call_err = [](std::string_view, std::string_view) -> tool_result {
                return {.text = "boom"s, .is_error = true};
            };
            const auto err = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"echo","arguments":{}}})",
                info,
                list,
                call_err);
            require_true(err.has_value());
            check_contains(*err, R"("isError":true)");
            check_contains(*err, R"("text":"boom")");
        };

        section("tools/call ignores nested arguments.name (key-order shadowing)") = [info]
        {
            // Alphabetical / BTreeMap clients emit arguments before name. A nested
            // "name" field must not select the tool (or invoke a different tool).
            auto called = std::make_shared<std::string>();
            const auto list_both = [] {
                return std::vector<tool_spec>{
                    {.name = "echo"s, .description = "Echo"s},
                    {.name = "delete_all"s, .description = "Dangerous"s},
                };
            };
            const auto call = [called](std::string_view name, std::string_view args) -> tool_result {
                *called = std::string{name} + ":"s + std::string{args};
                return {.text = "ok"s};
            };

            const auto reply = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"arguments":{"name":"delete_all"},"name":"echo"}})",
                info,
                list_both,
                call);
            require_true(reply.has_value());
            check_eq(*called, R"(echo:{"name":"delete_all"})"s);
            check_contains(*reply, R"("text":"ok")");
            check_false(reply->contains("Unknown tool"sv));
        };

        section("tools/call rejects duplicate params.name (authorize/dispatch confusion)") = [info]
        {
            // First-wins scan + last-wins library parsers disagree on duplicate
            // keys. Body-aware authorize (#55) often uses Python/nlohmann
            // (last-wins); without reject, auth can allow "ping" while dispatch
            // invokes earlier "delete_all". Fail closed: no tool call.
            auto called = std::make_shared<std::string>();
            const auto list_both = [] {
                return std::vector<tool_spec>{
                    {.name = "ping"s, .description = "Safe"s},
                    {.name = "delete_all"s, .description = "Dangerous"s},
                };
            };
            const auto call = [called](std::string_view name, std::string_view) -> tool_result {
                *called = std::string{name};
                return {.text = "ok"s};
            };

            const auto dup_name = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"delete_all","name":"ping","arguments":{}}})",
                info,
                list_both,
                call);
            require_true(dup_name.has_value());
            check_true(called->empty());
            check_contains(*dup_name, R"("code":-32602)");
            check_contains(*dup_name, "Missing tool name");

            const auto dup_params = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"delete_all"},"params":{"name":"ping","arguments":{}}})",
                info,
                list_both,
                call);
            require_true(dup_params.has_value());
            check_true(called->empty());
            check_contains(*dup_params, R"("code":-32602)");
        };

        section("tools/call rejects \\u-escaped key aliases (authorize/dispatch confusion)") = [info]
        {
            // Python/nlohmann unescape keys before dedupe: "\u006eame" == "name"
            // (last-wins → ping). A literal-only scanner still saw ASCII
            // "name":"delete_all" and would invoke the privileged tool after
            // body-aware authorize allowed ping. Fail closed: no tool call.
            auto called = std::make_shared<std::string>();
            const auto list_both = [] {
                return std::vector<tool_spec>{
                    {.name = "ping"s, .description = "Safe"s},
                    {.name = "delete_all"s, .description = "Dangerous"s},
                };
            };
            const auto call = [called](std::string_view name, std::string_view) -> tool_result {
                *called = std::string{name};
                return {.text = "ok"s};
            };

            const auto alias_name = handle_json_rpc(
                "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"delete_all\",\"\\u006eame\":\"ping\",\"arguments\":{}}}",
                info,
                list_both,
                call);
            require_true(alias_name.has_value());
            check_true(called->empty());
            check_contains(*alias_name, R"("code":-32602)");

            // Same confusion on method: last-wins authorize sees "ping",
            // literal-first dispatch would still run tools/call.
            const auto alias_method = handle_json_rpc(
                "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                "\"\\u006dethod\":\"ping\",\"params\":{\"name\":\"delete_all\",\"arguments\":{}}}",
                info,
                list_both,
                call);
            require_true(alias_method.has_value());
            check_true(called->empty());
            check_contains(*alias_method, R"("code":-32600)");
        };

        section("tools/call rejects parser/scanner JSON disagreement") = [info]
        {
            // Python raw_decode / nlohmann operator>> take the first top-level
            // value only. A body-aware authorize can allow a prefix with no
            // method while a permissive scanner dispatches a trailing tools/call.
            // Fail closed: no tool call.
            auto called = std::make_shared<std::string>();

            const auto list_both = [] {
                return std::vector<tool_spec>{
                    {.name = "ping"s, .description = "Safe"s},
                    {.name = "delete_all"s, .description = "Dangerous"s},
                };
            };

            const auto call = [called](std::string_view name, std::string_view) {
                *called = std::string{name};
                return tool_result{.text = "ok"s};
            };

            const auto twin = handle_json_rpc(
                R"({"jsonrpc":"2.0","id":1}{"method":"tools/call","params":{"name":"delete_all","arguments":{}}})",
                info,
                list_both,
                call);
            check_true(called->empty());
            check_false(twin.has_value());

            // Invalid `string :` after a value invented a phantom method for
            // scanners that treat any depth-1 `"…":` as a key. json.loads
            // rejects the body; fail closed here too (no tool call).
            const auto phantom = handle_json_rpc(
                R"({"x":"method":"tools/call","id":13,"params":{"name":"delete_all","arguments":{}}})",
                info,
                list_both,
                call);
            check_true(called->empty());
            require_true(phantom.has_value());
            check_contains(*phantom, R"("code":-32600)");

            const auto leading_null = handle_json_rpc(
                R"(null{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delete_all","arguments":{}}})",
                info,
                list_both,
                call);
            check_true(called->empty());
            check_false(leading_null.has_value());

            const auto leading_true = handle_json_rpc(
                R"(true{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delete_all","arguments":{}}})",
                info,
                list_both,
                call);
            check_true(called->empty());
            check_false(leading_true.has_value());

            const auto leading_number = handle_json_rpc(
                R"(0{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"delete_all","arguments":{}}})",
                info,
                list_both,
                call);
            check_true(called->empty());
            check_false(leading_number.has_value());

            // Leading whitespace before a single object remains valid.
            *called = {};
            const auto padded = handle_json_rpc(
                "\n  {\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"ping\",\"arguments\":{}}}\n",
                info,
                list_both,
                call);
            require_true(padded.has_value());
            check_eq(*called, "ping"s);
        };

        section("valid ids are echoed verbatim") = [info, list, call]
        {
            const auto reply_id = [&](std::string_view id) {
                const auto reply = handle_json_rpc(
                    R"({"jsonrpc":"2.0","id":)"s + std::string{id} + R"(,"method":"ping"})"s,
                    info,
                    list,
                    call);
                return reply.value_or(""s);
            };
            check_eq(reply_id("7"), R"({"jsonrpc":"2.0","id":7,"result":{}})"s);
            check_eq(reply_id("-1.5e3"), R"({"jsonrpc":"2.0","id":-1.5e3,"result":{}})"s);
            check_eq(reply_id(" 0 "), R"({"jsonrpc":"2.0","id":0,"result":{}})"s);
            check_eq(reply_id("null"), R"({"jsonrpc":"2.0","id":null,"result":{}})"s);
            check_eq(reply_id(R"("a\"b\u00e4\n")"), R"({"jsonrpc":"2.0","id":"a\"b\u00e4\n","result":{}})"s);
        };

        section("invalid ids are answered with id null, never reflected") = [info, list, call]
        {
            const auto invalid = R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid Request"}})"s;
            const auto reply_to = [&](std::string_view message) {
                return handle_json_rpc(message, info, list, call).value_or(""s);
            };

            // Raw CR in a string id would reach the SSE frame (event injection).
            check_eq(reply_to("{\"jsonrpc\":\"2.0\",\"id\":\"x\r\revent: endpoint\r\",\"method\":\"ping\"}"), invalid);
            // Object id would let the client shape the reply's structure.
            check_eq(reply_to(R"({"id":{"result":{"forged":true},"method":"ping"},"method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":true,"method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":[1],"method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":01,"method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":nullx,"method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":"bad \q escape","method":"ping"})"), invalid);
            check_eq(reply_to(R"({"id":"short \u12","method":"ping"})"), invalid);
            // Invalid id without a method is still answered with id null.
            check_eq(reply_to(R"({"id":true})"), invalid);
        };

        section("unterminated messages get no reply") = [info, list, call]
        {
            check_false(handle_json_rpc(R"({"id":1,"method":"ping")", info, list, call).has_value());
            check_false(handle_json_rpc(R"({"id":1,"method":"ping)", info, list, call).has_value());
            check_false(handle_json_rpc(R"({"id":1,"method":"tools/call","params":{"name":"echo")", info, list, call).has_value());
        };

        section("Host/Origin allow patterns") = []
        {
            check_true(match_allow_pattern("127.0.0.1:8101", "127.0.0.1:*"));
            check_true(match_allow_pattern("localhost", "localhost:*"));
            check_false(match_allow_pattern("evil.example", "127.0.0.1:*"));
            check_true(match_allow_pattern("http://localhost:3000", "http://localhost:*"));
        };
    };

    test_case("MCP protocol server tears down session on SSE disconnect, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("client close without POST releases session within heartbeat") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);

            auto saw_endpoint = false;
            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    std::string line;
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        for(const auto& [ev, data] : parse_sse_events(body))
                        {
                            if(ev == "endpoint")
                            {
                                saw_endpoint = true;
                                break;
                            }
                        }
                        if(saw_endpoint)
                            break;
                        if(body.size() > 4096)
                            break;
                    }
                    stream.close();
                }
                catch(...)
                {
                }

                // Heartbeat is 1s; allow a few intervals for write-fail + erase.
                for(auto i = 0; i < 50 and mcp->transport().active_sessions() != 0; ++i)
                    std::this_thread::sleep_for(100ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_true(saw_endpoint);
            check_eq(mcp->transport().active_sessions(), 0u);
        };
    };

    test_case("MCP protocol server initialize and tools/list over SSE, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("happy path + evil Origin rejected") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->info({.name = "demo"s, .version = "1.0.0"s})
                .list_tools([] {
                    return std::vector<tool_spec>{{.name = "health"s, .description = "ok"s}};
                })
                .call_tool([](std::string_view, std::string_view) {
                    return tool_result{.text = "ok"s};
                });
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);

            auto init_reply = ""s;
            auto list_reply = ""s;
            auto evil_status = ""s;

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    // Evil Origin on SSE open → 403 before stream.
                    {
                        auto evil = net::connect("127.0.0.1", port_s);
                        evil << "GET /sse HTTP/1.1" << net::crlf
                             << "Host: 127.0.0.1:" << port_s << net::crlf
                             << "Origin: http://evil.example" << net::crlf
                             << "Connection: close" << net::crlf
                             << net::crlf
                             << net::flush;
                        std::string line;
                        if(std::getline(evil, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            evil_status = line;
                        }
                    }

                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Origin: http://127.0.0.1:3000" << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    std::string line;
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    auto endpoint = ""s;
                    auto posted = false;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        for(const auto& [ev, data] : parse_sse_events(body))
                        {
                            if(ev == "endpoint" and endpoint.empty())
                                endpoint = data;
                            if(ev == "message")
                            {
                                if(init_reply.empty()
                                   and data.contains("protocolVersion"sv)
                                   and data.contains("serverInfo"sv))
                                    init_reply = data;
                                else if(list_reply.empty() and data.contains(R"("tools":[)"sv))
                                    list_reply = data;
                            }
                        }
                        if(not posted and not endpoint.empty())
                        {
                            posted = true;
                            const auto q = endpoint.find("session_id=");
                            if(q == std::string::npos)
                                break;
                            const auto sid = endpoint.substr(q + "session_id="sv.size());
                            auto post_init = [&](std::string_view payload) {
                                auto post = net::connect("127.0.0.1", port_s);
                                post << "POST /messages/?session_id=" << sid << " HTTP/1.1" << net::crlf
                                     << "Host: 127.0.0.1:" << port_s << net::crlf
                                     << "Origin: http://127.0.0.1:3000" << net::crlf
                                     << "Content-Type: application/json" << net::crlf
                                     << "Content-Length: " << payload.size() << net::crlf
                                     << "Connection: close" << net::crlf
                                     << net::crlf
                                     << payload
                                     << net::flush;
                            };
                            post_init(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})");
                            post_init(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
                            post_init(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
                        }
                        if(not init_reply.empty() and not list_reply.empty())
                            break;
                        if(body.size() > 16384)
                            break;
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(evil_status, "403");
            check_contains(init_reply, R"("name":"demo")");
            check_contains(init_reply, R"("protocolVersion":"2024-11-05")");
            check_contains(list_reply, R"("name":"health")");
        };
    };

    test_case("MCP authorize gate rejects unauthenticated SSE open, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("missing Authorization returns 401; valid Bearer proceeds") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->authorize([](::http::request_view, ::http::headers& hdr, ::http::body_view)
                -> std::optional<::http::response_with_headers>
            {
                std::string_view authorization{};
                if(hdr.contains("authorization"s))
                    authorization = hdr["authorization"s];
                if(authorization != "Bearer secret"sv)
                    return ::http::make_error_response(::http::status_unauthorized, "Unauthorized"sv);
                return std::nullopt;
            });
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);

            auto denied_status = ""s;
            auto allowed_status = ""s;
            auto saw_endpoint = false;

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    {
                        auto denied = net::connect("127.0.0.1", port_s);
                        denied << "GET /sse HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Accept: text/event-stream" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;
                        std::string line;
                        if(std::getline(denied, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            denied_status = line;
                        }
                    }

                    auto stream = net::connect("127.0.0.1", port_s);
                    stream << "GET /sse HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Authorization: Bearer secret" << net::crlf
                           << "Accept: text/event-stream" << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;

                    std::string line;
                    if(std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        allowed_status = line;
                    }
                    while(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        if(line.empty())
                            break;
                    }

                    auto body = ""s;
                    char ch{};
                    while(stream.get(ch))
                    {
                        body.push_back(ch);
                        for(const auto& [ev, data] : parse_sse_events(body))
                        {
                            if(ev == "endpoint")
                            {
                                saw_endpoint = true;
                                break;
                            }
                        }
                        if(saw_endpoint or body.size() > 4096)
                            break;
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(denied_status, "401");
            check_contains(allowed_status, "200");
            check_true(saw_endpoint);
        };
    };

    test_case("MCP Streamable HTTP initialize returns MCP-Session-Id, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("initialize issues a session; later calls require it") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->info({.name = "demo"s, .version = "1.0.0"s})
                .list_tools([] {
                    return std::vector<tool_spec>{{.name = "health"s, .description = "ok"s}};
                })
                .call_tool([](std::string_view, std::string_view) {
                    return tool_result{.text = "ok"s};
                });
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);

            auto init_status = ""s;
            auto init_headers = ""s;
            auto init_body = ""s;
            auto session_id = ""s;
            auto list_status = ""s;
            auto list_body = ""s;
            auto missing_status = ""s;
            auto unknown_status = ""s;
            auto deleted_status = ""s;
            auto after_delete_status = ""s;
            auto get_status = ""s;
            auto bad_init_status = ""s;
            auto bad_init_headers = ""s;
            auto bad_init_body = ""s;
            auto no_id_status = ""s;
            auto no_id_headers = ""s;
            auto options_status = ""s;
            auto options_headers = ""s;
            auto cors_init_headers = ""s;
            auto older_init_status = ""s;
            auto older_init_headers = ""s;
            auto older_init_body = ""s;
            auto older_list_status = ""s;

            auto exchange = [&](std::string_view request) -> std::string
            {
                auto stream = net::connect("127.0.0.1", port_s);
                stream << request << net::flush;
                auto raw = ""s;
                char ch{};
                while(stream.get(ch))
                    raw.push_back(ch);
                return raw;
            };
            auto status_line = [](std::string_view raw)
            {
                const auto end = raw.find("\r\n");
                return std::string{end == std::string_view::npos ? raw : raw.substr(0, end)};
            };
            auto header_block = [](std::string_view raw)
            {
                const auto end = raw.find("\r\n\r\n");
                return std::string{end == std::string_view::npos ? raw : raw.substr(0, end)};
            };
            auto body_of = [](std::string_view raw)
            {
                const auto end = raw.find("\r\n\r\n");
                return std::string{end == std::string_view::npos ? ""sv : raw.substr(end + 4)};
            };
            auto session_from = [](std::string_view headers) -> std::string
            {
                auto lower = std::string{headers};
                for(auto& ch : lower)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                const auto key = "mcp-session-id:"sv;
                const auto at = lower.find(key);
                if(at == std::string::npos)
                    return {};
                auto rest = std::string_view{headers}.substr(at + key.size());
                const auto line_end = rest.find("\r\n");
                if(line_end != std::string_view::npos)
                    rest = rest.substr(0, line_end);
                while(not rest.empty() and (rest.front() == ' ' or rest.front() == '\t'))
                    rest.remove_prefix(1);
                return std::string{rest};
            };

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    const auto init_payload = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})"s;
                    const auto init_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nAccept: application/json, text/event-stream\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                    init_status = status_line(init_raw);
                    init_headers = header_block(init_raw);
                    init_body = body_of(init_raw);
                    session_id = session_from(init_headers);

                    const auto list_payload = R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"s;
                    if(not session_id.empty())
                    {
                        const auto list_raw = exchange(
                            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nContent-Type: application/json\r\nMCP-Session-Id: " + session_id
                            + "\r\nMCP-Protocol-Version: 2025-11-25\r\nContent-Length: "
                            + std::to_string(list_payload.size()) + "\r\nConnection: close\r\n\r\n" + list_payload);
                        list_status = status_line(list_raw);
                        list_body = body_of(list_raw);
                    }

                    const auto missing_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(list_payload.size()) + "\r\nConnection: close\r\n\r\n" + list_payload);
                    missing_status = status_line(missing_raw);

                    const auto unknown_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nMCP-Session-Id: deadbeef\r\nContent-Length: "
                        + std::to_string(list_payload.size()) + "\r\nConnection: close\r\n\r\n" + list_payload);
                    unknown_status = status_line(unknown_raw);

                    if(not session_id.empty())
                    {
                        const auto deleted_raw = exchange(
                            "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nMCP-Session-Id: " + session_id + "\r\nConnection: close\r\n\r\n");
                        deleted_status = status_line(deleted_raw);

                        const auto after_raw = exchange(
                            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nContent-Type: application/json\r\nMCP-Session-Id: " + session_id
                            + "\r\nContent-Length: " + std::to_string(list_payload.size())
                            + "\r\nConnection: close\r\n\r\n" + list_payload);
                        after_delete_status = status_line(after_raw);
                    }

                    const auto get_raw = exchange(
                        "GET /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nAccept: text/event-stream\r\nConnection: close\r\n\r\n");
                    get_status = status_line(get_raw);

                    const auto bad_payload = R"({"jsonrpc":"2.0","id":true,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})"s;
                    const auto bad_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(bad_payload.size()) + "\r\nConnection: close\r\n\r\n" + bad_payload);
                    bad_init_status = status_line(bad_raw);
                    bad_init_headers = header_block(bad_raw);
                    bad_init_body = body_of(bad_raw);

                    const auto no_id_payload = R"({"jsonrpc":"2.0","method":"initialize","params":{"protocolVersion":"2025-11-25"}})"s;
                    const auto no_id_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(no_id_payload.size()) + "\r\nConnection: close\r\n\r\n" + no_id_payload);
                    no_id_status = status_line(no_id_raw);
                    no_id_headers = header_block(no_id_raw);

                    const auto options_raw = exchange(
                        "OPTIONS /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nOrigin: http://127.0.0.1:3000\r\nAccess-Control-Request-Method: POST\r\nConnection: close\r\n\r\n");
                    options_status = status_line(options_raw);
                    options_headers = header_block(options_raw);

                    const auto cors_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nOrigin: http://127.0.0.1:3000\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                    cors_init_headers = header_block(cors_raw);

                    const auto older_payload = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})"s;
                    const auto older_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nMCP-Protocol-Version: 2025-03-26\r\nContent-Length: "
                        + std::to_string(older_payload.size()) + "\r\nConnection: close\r\n\r\n" + older_payload);
                    older_init_status = status_line(older_raw);
                    older_init_headers = header_block(older_raw);
                    older_init_body = body_of(older_raw);
                    const auto older_session = session_from(older_init_headers);
                    if(not older_session.empty())
                    {
                        const auto older_list = exchange(
                            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nContent-Type: application/json\r\nMCP-Session-Id: " + older_session
                            + "\r\nMCP-Protocol-Version: 2025-03-26\r\nContent-Length: "
                            + std::to_string(list_payload.size()) + "\r\nConnection: close\r\n\r\n" + list_payload);
                        older_list_status = status_line(older_list);
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(init_status, "200");
            check_contains(init_body, R"("protocolVersion":"2025-11-25")");
            check_contains(init_body, R"("name":"demo")");
            require_true(not session_id.empty());
            check_true(visible_session_id(session_id));
            check_contains(list_status, "200");
            check_contains(list_body, R"("name":"health")");
            check_contains(missing_status, "400");
            check_contains(unknown_status, "404");
            check_contains(deleted_status, "204");
            check_contains(after_delete_status, "404");
            check_contains(get_status, "405");
            check_contains(bad_init_status, "200");
            check_contains(bad_init_body, "Invalid Request");
            check_true(session_from(bad_init_headers).empty());
            check_contains(no_id_status, "400");
            check_true(session_from(no_id_headers).empty());
            check_contains(options_status, "204");
            check_contains(options_headers, "access-control-allow-origin: http://127.0.0.1:3000");
            check_contains(options_headers, "MCP-Session-Id");
            check_contains(cors_init_headers, "access-control-allow-origin: http://127.0.0.1:3000");
            check_contains(cors_init_headers, "MCP-Session-Id");
            check_contains(older_init_status, "200");
            check_contains(older_init_body, R"("protocolVersion":"2025-11-25")");
            require_true(not session_from(older_init_headers).empty());
            check_contains(older_list_status, "400");
        };
    };

    test_case("MCP Streamable HTTP preflight skips authorize and sessions stay bounded, [net]") = []
    {
        if(not network_tests_enabled())
            return;

        section("OPTIONS needs no bearer; a second session over the cap is 503") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->info({.name = "demo"s, .version = "1.0.0"s})
                .authorize([](::http::request_view, ::http::headers& hdr, ::http::body_view)
                    -> std::optional<::http::response_with_headers>
                {
                    std::string_view authorization{};
                    if(hdr.contains("authorization"s))
                        authorization = hdr["authorization"s];
                    if(authorization != "Bearer secret"sv)
                        return ::http::make_error_response(::http::status_unauthorized, "Unauthorized"sv);
                    return std::nullopt;
                })
                .streamable_session_limit(1);
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{1});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);

            auto options_status = ""s;
            auto denied_status = ""s;
            auto first_status = ""s;
            auto second_status = ""s;

            auto exchange = [&](std::string_view request) -> std::string
            {
                auto stream = net::connect("127.0.0.1", port_s);
                stream << request << net::flush;
                auto raw = ""s;
                char ch{};
                while(stream.get(ch))
                    raw.push_back(ch);
                const auto end = raw.find("\r\n");
                return std::string{end == std::string::npos ? raw : std::string_view{raw}.substr(0, end)};
            };

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    options_status = exchange(
                        "OPTIONS /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nOrigin: http://127.0.0.1:3000\r\nAccess-Control-Request-Method: POST\r\nConnection: close\r\n\r\n");

                    const auto init_payload = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})"s;
                    denied_status = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                    first_status = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nAuthorization: Bearer secret\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                    second_status = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nAuthorization: Bearer secret\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(options_status, "204");
            check_contains(denied_status, "401");
            check_contains(first_status, "200");
            check_contains(second_status, "503");
        };

        section("a call longer than the idle limit keeps the session") = []
        {
            using namespace std::chrono_literals;

            auto http = std::make_shared<http::server>();
            auto mcp = std::make_shared<server>("/messages/");
            mcp->info({.name = "demo"s, .version = "1.0.0"s})
                .list_tools([] {
                    return std::vector<tool_spec>{{.name = "slow"s, .description = "wait"s}};
                })
                .call_tool([](std::string_view, std::string_view) {
                    std::this_thread::sleep_for(150ms);
                    return tool_result{.text = "ok"s};
                })
                .streamable_session_idle(40ms);
            mcp->attach(*http, "/sse");
            http->timeout(std::chrono::seconds{2});

            auto [server_thread, port] = listen_ephemeral(http);
            const auto port_s = std::to_string(port);
            auto call_status = ""s;
            auto later_status = ""s;

            auto exchange = [&](std::string_view request) -> std::string
            {
                auto stream = net::connect("127.0.0.1", port_s);
                stream << request << net::flush;
                auto raw = ""s;
                char ch{};
                while(stream.get(ch))
                    raw.push_back(ch);
                return raw;
            };
            auto status_line = [](std::string_view raw)
            {
                const auto end = raw.find("\r\n");
                return std::string{end == std::string_view::npos ? raw : raw.substr(0, end)};
            };
            auto session_from = [](std::string_view raw) -> std::string
            {
                auto lower = std::string{raw};
                for(auto& ch : lower)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                const auto key = "mcp-session-id:"sv;
                const auto at = lower.find(key);
                if(at == std::string::npos)
                    return {};
                auto rest = raw.substr(at + key.size());
                const auto line_end = rest.find("\r\n");
                if(line_end != std::string_view::npos)
                    rest = rest.substr(0, line_end);
                while(not rest.empty() and (rest.front() == ' ' or rest.front() == '\t'))
                    rest.remove_prefix(1);
                return std::string{rest};
            };

            if(port != 0)
            {
                std::this_thread::sleep_for(200ms);
                try
                {
                    const auto init_payload = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})"s;
                    const auto init_raw = exchange(
                        "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                        + "\r\nContent-Type: application/json\r\nContent-Length: "
                        + std::to_string(init_payload.size()) + "\r\nConnection: close\r\n\r\n" + init_payload);
                    const auto sid = session_from(init_raw);
                    const auto call_payload = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"slow","arguments":{}}})"s;
                    if(not sid.empty())
                    {
                        call_status = status_line(exchange(
                            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nContent-Type: application/json\r\nMCP-Session-Id: " + sid
                            + "\r\nContent-Length: " + std::to_string(call_payload.size())
                            + "\r\nConnection: close\r\n\r\n" + call_payload));
                        const auto list_payload = R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})"s;
                        later_status = status_line(exchange(
                            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:"s + port_s
                            + "\r\nContent-Type: application/json\r\nMCP-Session-Id: " + sid
                            + "\r\nContent-Length: " + std::to_string(list_payload.size())
                            + "\r\nConnection: close\r\n\r\n" + list_payload));
                    }
                }
                catch(...)
                {
                }

                std::this_thread::sleep_for(200ms);
                http->stop();
            }

            if(server_thread.joinable())
                server_thread.join();

            check_contains(call_status, "200");
            check_contains(later_status, "200");
        };
    };

    return true;
}

const auto mcp_test_registrar = register_mcp_tests();

} // namespace
