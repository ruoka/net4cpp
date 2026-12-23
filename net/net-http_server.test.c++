// Copyright (c) 2025-2026 Kaius Ruokonen. All rights reserved.
// SPDX-License-Identifier: MIT
// See the LICENSE file in the project root for full license text.

module net;
import :posix;
import tester;
import std;

using namespace net;

namespace net::test {

void publish_slog_capture(std::shared_ptr<std::ostream> sink)
{
    std::lock_guard lock{structured_log_stream::process_mutex()};
    structured_log_stream::process_config().redirect_holder = std::move(sink);
}

void clear_slog_capture()
{
    std::lock_guard lock{structured_log_stream::process_mutex()};
    structured_log_stream::process_config().redirect_holder.reset();
}

} // namespace net::test

namespace {
using namespace std::string_literals;
using namespace std::string_view_literals;
using tester::assertions::check_eq;
using tester::assertions::check_throws_as;
using tester::assertions::check_true;
using tester::assertions::check_false;
using tester::assertions::check_contains;
using tester::assertions::check_nothrow;

inline bool network_tests_enabled()
{
    if(const auto* v = std::getenv("NET_DISABLE_NETWORK_TESTS"))
        return std::string_view{v} != "1";
    return true;
}

// recursive: slog_capture may already hold this while listen_ephemeral locks again.
inline std::recursive_mutex& slog_capture_mutex()
{
    static std::recursive_mutex mutex;
    return mutex;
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

// Serialize HTTP listen windows under --jobs>1 so a published slog capture is
// not polluted by other servers, and fixed-port races stay gone with :0 binds.
inline std::tuple<joining_server_thread, std::uint16_t, std::shared_ptr<std::unique_lock<std::recursive_mutex>>>
listen_ephemeral(const std::shared_ptr<http::server>& server)
{
    using namespace std::chrono_literals;
    auto gate = std::make_shared<std::unique_lock<std::recursive_mutex>>(slog_capture_mutex());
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
        return {joining_server_thread{server, std::move(t)}, 0, std::move(gate)};
    return {joining_server_thread{server, std::move(t)}, *port, std::move(gate)};
}

struct slog_capture
{
    explicit slog_capture(std::shared_ptr<std::stringstream> os)
        : lock{slog_capture_mutex()}
        , out{std::move(os)}
    {
        slog.app_name("httptest")
            .log_level(syslog::severity::debug)
            .format(log_format::jsonl)
            .sd_id("http")
            .redirect(*out);
        test::publish_slog_capture(out);
    }

    ~slog_capture()
    {
        test::clear_slog_capture();
        slog.redirect(std::clog);
    }

    std::lock_guard<std::recursive_mutex> lock;
    std::shared_ptr<std::stringstream> out;
};

namespace view {
const auto index = "<!DOCTYPE html><html><body><h1>Test</h1></body></html>";
const auto get = "<p>GET response</p>";
const auto json = "{\"foo\" : 1, \"bar\" : false}";
}

} // namespace

auto register_server_tests()
{
    tester::bdd::scenario("Route registration and rendering, [net]") = [] {
        tester::bdd::given("An HTTP server with registered routes") = [] {
    auto handler = [](std::string_view request,
                      std::string_view,
                      const http::headers&)
        {return http::make_response("200 OK"s, "<p>" + std::string{request} + "</p>"s);};

            auto server = std::make_shared<http::server>();
            server->get("/").html(view::index);
            server->get("/vk").html(view::get);
            server->get("/json").json(view::json);
            server->get("/[a-z]*").response("text/html", handler);
            server->get("/[a-z]+/[0-9]+").response("text/html", handler);
            server->get("/foo/123").text("<p>/foo/123</p>");

            tester::bdd::when("Routes are rendered") = [server] {
    http::headers hs{};
                auto [s1, c1, t1, h1] = server->get("/").render("/", "", hs);
                auto [s2, c2, t2, h2] = server->get("/json").render("/json", "", hs);
                auto [s3, c3, t3, h3] = server->get("/foo/123").render("/foo/123", "", hs);

                tester::bdd::then("Routes return correct status and content type") = [s1, t1, s2, t2, s3, c3] {
    check_eq(s1, "200 OK");
    check_eq(t1, "text/html");
    check_eq(s2, "200 OK");
    check_eq(t2, "application/json");
    check_eq(s3, "200 OK");
    check_eq(c3, "<p>/foo/123</p>");
                };
            };
        };
    };

    // Regression: a flat_map router relocated controllers on insert, so a
    // controller& from get()/post() dangled after the next registration.
    tester::bdd::scenario("Controller references survive later registrations, [net]") = [] {
        tester::bdd::given("A controller reference held across many registrations") = [] {
            auto server = http::server{};
            auto& held = server.get("/held");
            for(auto i = 0; i < 64; ++i)
            {
                server.get("/r" + std::to_string(i)).text("x");
                server.post("/held");
                server.put("/r" + std::to_string(i));
            }
            held.text("still here");

            tester::bdd::then("The reference still names the registered controller") = [&server, &held] {
                check_true(&server.get("/held") == &held);
                auto hs = http::headers{};
                auto [s, c, t, h] = server.get("/held").render("/held", "", hs);
                check_eq(c, "still here"s);
            };
        };
    };

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    tester::bdd::scenario("Deprecated handler registration names still work, [net]") = [] {
        tester::bdd::given("Handlers registered through each deprecated name") = [] {
            auto server = http::server{};
            auto make = [](std::string body) -> http::callback_with_headers {
                return [body](auto, auto, auto&) { return http::make_response(http::status_ok, body); };
            };
            server.get("/a").response_handler("text/plain", make("a"));
            server.get("/b").response_with_headers_handler("text/plain", make("b"));
            server.get("/c").response_with_headers("text/plain", make("c")).cors([](std::string_view) { return true; });

            tester::bdd::then("Each renders like response()") = [&server] {
                auto hs = http::headers{};
                for(const auto& [path, body] : {std::pair{"/a"s, "a"s}, {"/b"s, "b"s}, {"/c"s, "c"s}})
                {
                    auto [s, c, t, h] = server.get(path).render(path, "", hs);
                    check_eq(c, body);
                    check_eq(t, "text/plain"s);
                }
            };
        };
    };
#pragma clang diagnostic pop

    tester::bdd::scenario("Setters chain and a route without a handler is 404, [net]") = [] {
        tester::bdd::given("A server configured in one expression") = [] {
            auto server = http::server{};
            server.timeout(std::chrono::seconds{1})
                  .read_timeout(std::chrono::milliseconds{500})
                  .max_connections(8)
                  .frame_options(false)
                  .server_token("demo");
            server.get("/page").html("<p>x</p>").cors([](std::string_view) { return true; });
            server.post("/page");

            tester::bdd::then("Settings, content and the empty route are as configured") = [&server] {
                check_eq(server.timeout(), std::chrono::seconds{1});
                check_eq(server.max_connections(), std::size_t{8});
                check_false(server.frame_options());
                check_eq(server.server_token(), "demo"sv);
                check_true(server.get("/page").has_cors_origin());

                auto hs = http::headers{};
                auto [s, c, t, h] = server.post("/page").render("/page", "", hs);
                check_eq(s, http::status_not_found);
                check_eq(t, std::string{http::error_content_type});
            };
        };
    };

    tester::bdd::scenario("http::request parses path, query and captures on demand, [net]") = [] {
        tester::bdd::given("A request matched by a route with two groups") = [] {
            const auto route = std::regex{R"(/orders/([0-9]+)/(\w+)(\?.*)?)"};
            const auto req = http::request{.method = "GET"sv, .target = "/orders/42/items?sort=asc&flag&q=a%20b"sv, .route = &route};

            tester::bdd::then("Accessors return views into the target") = [&req] {
                check_eq(req.path(), "/orders/42/items"sv);
                check_eq(req.query(), "sort=asc&flag&q=a%20b"sv);
                check_eq(req.query("sort").value_or("-"), "asc"sv);
                check_eq(req.query("flag").value_or("-"), ""sv);
                check_eq(req.query("q").value_or("-"), "a%20b"sv);
                check_false(req.query("missing").has_value());
                check_eq(req.capture(1), "42"sv);
                check_eq(req.capture(2), "items"sv);
                check_eq(req.capture(9), ""sv);
            };
            tester::bdd::then("No route or no query gives empty views") = [] {
                const auto bare = http::request{.target = "/plain"sv};
                check_eq(bare.query(), ""sv);
                check_false(bare.query("x").has_value());
                check_eq(bare.capture(0), ""sv);
            };
        };
    };

    tester::bdd::scenario("response() accepts both handler shapes, [net]") = [] {
        tester::bdd::given("Old-style, generic and request handlers") = [] {
            auto server = http::server{};
            server.get("/old").response("text/plain", [](http::request_view target, http::body_view, http::headers&) {
                return http::make_response(http::status_ok, std::string{target});
            });
            // A generic lambda keeps the old shape: std::string{target} needs a string_view.
            server.get("/generic").response("text/plain", [](auto target, auto, auto&) {
                return http::make_response(http::status_ok, std::string{target});
            });
            server.get("/new").response("text/plain", [](const http::request& req, http::body_view, http::headers&) {
                return http::make_response(http::status_ok, std::format("{} {}", req.method, req.path()));
            });

            tester::bdd::then("Each handler gets the shape it asked for") = [&server] {
                auto hs = http::headers{};
                const auto req = [](std::string_view target) { return http::request{.method = "GET"sv, .target = target}; };
                check_eq(std::get<1>(server.get("/old").render(req("/old?a=1"), "", hs)), "/old?a=1"s);
                check_eq(std::get<1>(server.get("/generic").render(req("/generic"), "", hs)), "/generic"s);
                check_eq(std::get<1>(server.get("/new").render(req("/new?a=1"), "", hs)), "GET /new"s);
            };
        };
    };

    tester::bdd::scenario("Request handlers see method, peer and route captures, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A request handler on a route with a capture group") = [] {
            auto server = std::make_shared<http::server>();
            server->put("/items/([0-9]+)").response("text/plain", [](const http::request& req, http::body_view body, http::headers&) {
                return http::make_response(http::status_ok, std::format("{}|{}|{}|{}", req.method, req.peer, req.capture(1), body));
            });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client PUTs /items/7") = [server] {
                auto response = std::make_shared<std::string>();
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        const auto port_s = std::to_string(port);
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "PUT /items/7 HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 2" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << "hi" << net::flush;
                        auto c = ' ';
                        while(stream and stream.get(c))
                            response->push_back(c);
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("The body echoes method, peer, capture and body") = [response] {
                    check_contains(*response, "HTTP/1.1 200 OK"s);
                    check_contains(*response, "PUT|127.0.0.1|7|hi"s);
                };
            };
        };
    };

    tester::bdd::scenario("Invalid route regex fails at registration, [net]") = [] {
        tester::bdd::given("A server") = [] {
            auto server = http::server{};
            tester::bdd::then("Registering an unbalanced pattern throws regex_error") = [&server] {
                check_throws_as<std::regex_error>([&server] { server.get("/broken/(["); });
            };
        };
    };

    // Regression: a sorted router tried "/[a-z]+" before "/foo" because '[' < 'f',
    // whatever the registration order.
    tester::bdd::scenario("Overlapping routes match in registration order, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A specific route registered before a wider one") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/foo").json(R"({"route":"foo"})");
            server->get("/[a-z]+").text("wide");
            server->timeout(std::chrono::seconds{1});

            auto read_headers = [](std::uint16_t port, std::string_view path) {
                auto headers = ""s;
                const auto port_s = std::to_string(port);
                auto stream = connect("127.0.0.1", port_s);
                stream << "GET " << path << " HTTP/1.1" << net::crlf
                       << "Host: 127.0.0.1:" << port_s << net::crlf
                       << "Connection: close" << net::crlf
                       << net::crlf
                       << net::flush;
                std::string line;
                auto line_count = 0;
                while(line_count < 30 and stream and std::getline(stream, line))
                {
                    headers += line + "\n";
                    line_count++;
                    if(line.empty() or line == "\r") break;
                }
                return headers;
            };

            tester::bdd::when("A client GETs /foo and /bar") = [server, read_headers] {
                auto foo_headers = std::make_shared<std::string>();
                auto bar_headers = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        *foo_headers = read_headers(port, "/foo");
                        *bar_headers = read_headers(port, "/bar");
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("/foo hits the first route and /bar the wider one") = [foo_headers, bar_headers] {
                    check_contains(*foo_headers, "Content-Type: application/json"s);
                    check_contains(*bar_headers, "Content-Type: text/plain"s);
                };
            };
        };
    };

    tester::bdd::scenario("capture() is empty when the route regex gives up, [net]") = [] {
        tester::bdd::given("A request on an ambiguous route and a near-miss target") = [] {
            const auto route = std::regex{R"(/(\w+/?)+)"};
            const auto target = "/" + std::string(40, 'a') + "~";
            const auto req = http::request{.target = target, .route = &route};

            tester::bdd::then("capture() returns an empty view instead of throwing") = [&req] {
                check_nothrow([&req] { (void)req.capture(1); });
                check_eq(req.capture(1), ""sv);
            };
        };
    };

    tester::bdd::scenario("A route whose regex gives up does not hide later routes, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An ambiguous route registered before a simple one") = [] {
            auto server = std::make_shared<http::server>();
            server->get(R"(/(\w+/?)+)").text("ambiguous");
            server->get("/[a-z]+!").text("later");
            server->timeout(std::chrono::seconds{1});

            auto read_response = [](std::uint16_t port, std::string_view path) {
                auto response = ""s;
                const auto port_s = std::to_string(port);
                auto stream = connect("127.0.0.1", port_s);
                stream << "GET " << path << " HTTP/1.1" << net::crlf
                       << "Host: 127.0.0.1:" << port_s << net::crlf
                       << "Connection: close" << net::crlf
                       << net::crlf
                       << net::flush;
                auto c = ' ';
                while(stream and stream.get(c))
                    response.push_back(c);
                return response;
            };

            tester::bdd::when("Near-miss targets of 40 characters arrive") = [server, read_response] {
                auto later = std::make_shared<std::string>();
                auto unmatched = std::make_shared<std::string>();
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        *later = read_response(port, "/" + std::string(40, 'a') + "!");
                        *unmatched = read_response(port, "/" + std::string(40, 'a') + "~");
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("The later route answers and an unmatched target is 404") = [later, unmatched] {
                    check_contains(*later, "HTTP/1.1 200 OK"s);
                    check_contains(*later, "later"s);
                    check_contains(*unmatched, "HTTP/1.1 404 Not Found"s);
                };
            };
        };
    };

    tester::bdd::scenario("Server start and stop sequence, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a route") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");

            tester::bdd::when("Server is started and stopped") = [server] {
                auto [t, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (t.joinable()) t.join();

                tester::bdd::then("Server is stopped") = [server] {
                    check_true(server->stopped());
                };
            };
        };
    };

    tester::bdd::scenario("stop wakes accept wait promptly with no client, [net]") = [] {
        if(not network_tests_enabled()) return;

        using namespace std::chrono_literals;
        auto server = std::make_shared<http::server>();
        server->get("/").text("OK");
        // Without listen-fd close, stop would wait up to this accept poll.
        server->timeout(std::chrono::seconds{30});

        auto bound = std::make_shared<std::promise<void>>();
        auto bound_future = bound->get_future();
        auto t = joining_server_thread{server, std::thread{[server, bound]
        {
            try
            {
                server->listen("127.0.0.1", "0", [bound]
                {
                    try { bound->set_value(); } catch(...) {}
                });
            }
            catch(...)
            {
                try { bound->set_value(); } catch(...) {}
            }
        }}};

        check_true(bound_future.wait_for(2s) == std::future_status::ready);
        std::this_thread::sleep_for(50ms);
        const auto start = std::chrono::steady_clock::now();
        server->stop();
        if(t.joinable())
            t.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;

        check_true(server->stopped());
        // Bound proves wake (not the 30s accept timeout); allow scheduler noise.
        check_true(elapsed < 2s);
    };

    // Regression: detached handle() threads used to outlive listen()'s return, so
    // callers that destroyed route/MCP state right after joining the listen
    // thread hit heap-use-after-free (YarDB --jobs>2 flaky SIGSEGV).
    tester::bdd::scenario("listen join waits for in-flight handlers, [net]") = [] {
        if(not network_tests_enabled()) return;

        using namespace std::chrono_literals;
        auto server = std::make_shared<http::server>();
        auto handler_done = std::make_shared<std::atomic<bool>>(false);
        server->get("/slow").response(
            "text/plain"sv,
            [handler_done](std::string_view, std::string_view, http::headers&)
            {
                std::this_thread::sleep_for(200ms);
                handler_done->store(true);
                return http::make_response(http::status_ok, "done"s);
            });
        server->timeout(std::chrono::seconds{1});

        auto [t, port, _http_listen_gate] = listen_ephemeral(server);
        check_true(port != 0);

        try
        {
            auto stream = net::connect("127.0.0.1", std::to_string(port));
            stream << "GET /slow HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1" << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf << net::flush;
            // Do not wait for the response body — stop while handle() is still in
            // the 200ms sleep, then require join not to return early.
            std::this_thread::sleep_for(20ms);
        }
        catch(...)
        {
        }

        server->stop();
        if(t.joinable())
            t.join();

        check_true(handler_done->load());
        check_true(server->stopped());
    };

    // Regression: waiting for handlers without shutdown() left idle keep-alive
    // connections (e.g. yarproxy→yardb pools) blocking forever on SIGTERM.
    tester::bdd::scenario("stop unblocks idle keep-alive handlers, [net]") = [] {
        if(not network_tests_enabled()) return;

        using namespace std::chrono_literals;
        auto server = std::make_shared<http::server>();
        server->get("/").text("OK");
        server->timeout(std::chrono::seconds{1});

        auto [t, port, _http_listen_gate] = listen_ephemeral(server);
        check_true(port != 0);

        // Open a connection and leave it idle in handle()'s request read.
        auto idle = std::optional<net::endpointstream>{};
        try
        {
            idle = net::connect("127.0.0.1", std::to_string(port));
            std::this_thread::sleep_for(50ms);
        }
        catch(...)
        {
        }

        const auto start = std::chrono::steady_clock::now();
        server->stop();
        if(t.joinable())
            t.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;

        check_true(server->stopped());
        check_true(elapsed < 2s);
        idle.reset();
    };

    // Regression: stop()'s shutdown pass can run after accept()/fetch_add but
    // before the detached handler reaches register_client_stream. Those handlers
    // are still counted in m_active_handlers; without a late self-shutdown they
    // park forever in read_request_head and listen join never returns (Docker
    // SIGTERM / rest_api_server destructor).
    tester::bdd::scenario("stop joins when clients register after shutdown pass, [net]") = [] {
        if(not network_tests_enabled()) return;

        using namespace std::chrono_literals;

        // Stress the accept→register window: flood idle connects and stop with
        // no settle delay. Join must stay bounded even when some handlers miss
        // the first shutdown_client_streams() pass.
        for(int round = 0; round < 40; ++round)
        {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");
            server->timeout(std::chrono::seconds{1});

            auto [t, port, _http_listen_gate] = listen_ephemeral(server);
            check_true(port != 0);

            constexpr int connectors = 8;
            std::vector<std::thread> clients;
            clients.reserve(connectors);
            for(int i = 0; i < connectors; ++i)
            {
                clients.emplace_back([port] {
                    try
                    {
                        auto stream = net::connect("127.0.0.1", std::to_string(port));
                        // Stay connected without sending a request so handle()
                        // blocks in read_request_head if not woken.
                        std::this_thread::sleep_for(500ms);
                        stream.close();
                    }
                    catch(...)
                    {
                    }
                });
            }

            // No sleep: maximize overlap between accept and stop's shutdown pass.
            const auto start = std::chrono::steady_clock::now();
            server->stop();
            if(t.joinable())
                t.join();
            const auto elapsed = std::chrono::steady_clock::now() - start;

            check_true(server->stopped());
            check_true(elapsed < 2s);

            for(auto& c : clients)
            {
                if(c.joinable())
                    c.join();
            }
        }
    };

    // Regression: accept() EMFILE used to rethrow out of listen() and permanently
    // stop the server. After FD pressure clears, the server must accept again.
    // Soft-retry also covers post-accept std::thread EAGAIN and bad_alloc (same
    // permanent-stop class; harder to force reliably in CI than EMFILE).
    tester::bdd::scenario("listen survives transient accept EMFILE, [net]") = [] {
        if(not network_tests_enabled()) return;

        using namespace std::chrono_literals;
        auto server = std::make_shared<http::server>();
        server->get("/").text("alive");
        server->timeout(std::chrono::seconds{1});

        auto port = std::make_shared<std::uint16_t>(0);
        auto bound = std::make_shared<std::promise<void>>();
        auto bound_future = bound->get_future();
        auto listen_error = std::make_shared<std::exception_ptr>();
        auto listen_error_mutex = std::make_shared<std::mutex>();

        auto t = joining_server_thread{server, std::thread{[server, bound, port, listen_error, listen_error_mutex]
        {
            try
            {
                server->listen("127.0.0.1", "0", [server, bound, port]
                {
                    *port = server->bound_port();
                    try { bound->set_value(); } catch(...) {}
                });
            }
            catch(...)
            {
                {
                    std::lock_guard lock{*listen_error_mutex};
                    *listen_error = std::current_exception();
                }
                try { bound->set_value(); } catch(...) {}
            }
        }}};

        check_true(bound_future.wait_for(2s) == std::future_status::ready);
        check_true(*port != 0);

        auto previous = net::posix::rlimit{};
        check_true(net::posix::getrlimit(net::posix::rlimit_nofile, &previous) == 0);
        auto limited = previous;
        limited.rlim_cur = 32;
        check_true(net::posix::setrlimit(net::posix::rlimit_nofile, &limited) == 0);

        auto held = std::vector<int>{};
        held.reserve(64);
        while(held.size() < 64)
        {
            const auto fd = net::posix::socket(net::posix::af_inet, net::posix::sock_stream, 0);
            if(fd < 0)
                break;
            held.push_back(fd);
        }

        // Pending connect while accept is starved of FDs → EMFILE in the listen loop.
        {
            const auto client = net::posix::socket(net::posix::af_inet, net::posix::sock_stream, 0);
            if(client >= 0)
            {
                net::posix::sockaddr_in addr{};
                addr.sin_family = net::posix::af_inet;
                addr.sin_port = net::posix::htons(*port);
                addr.sin_addr.s_addr = net::posix::htonl(net::posix::inaddr_loopback);
                (void)net::posix::connect(
                    client, reinterpret_cast<net::posix::sockaddr*>(&addr), sizeof addr);
                std::this_thread::sleep_for(50ms);
                net::posix::close(client);
            }
        }

        for(auto fd : held)
            net::posix::close(fd);
        held.clear();
        check_true(net::posix::setrlimit(net::posix::rlimit_nofile, &previous) == 0);
        std::this_thread::sleep_for(150ms);

        {
            std::lock_guard lock{*listen_error_mutex};
            check_true(*listen_error == nullptr);
        }
        check_true(not server->stopped());

        auto stream = net::connect("127.0.0.1", std::to_string(*port));
        stream << "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n" << net::flush;
        auto status_line = std::string{};
        std::getline(stream, status_line);
        check_contains(status_line, "200");

        server->stop();
        if(t.joinable())
            t.join();
        check_true(server->stopped());
    };

    tester::bdd::scenario("Structured logging fields in HTTP requests, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
    auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("An HTTP request is made with headers") = [server, captured_output] {
    auto capture = slog_capture{captured_output};
    auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
    const auto port_s = std::to_string(port);

    using namespace std::chrono_literals;
    if (port != 0) {
                    std::this_thread::sleep_for(200ms);

        try {
            auto stream = connect("127.0.0.1", port_s);
            stream << "GET /test HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "User-Agent: TestAgent/1.0" << net::crlf
                   << "Content-Type: application/json" << net::crlf
                   << "Accept: text/plain, application/json" << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf
                   << net::flush;

            std::string response;
            std::string line;
            int line_count = 0;
            while(line_count < 20 and stream and std::getline(stream, line)) {
                response += line + "\n";
                line_count++;
                if(line.empty() or line == "\r") break;
            }
        } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
    }

    if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Logs contain structured fields") = [captured_output] {
    std::string output = captured_output->str();
    
    check_contains(output, "\"msg_id\":\"HTTP_REQUEST\"");
    check_contains(output, "\"request_id\"");
    check_contains(output, "\"msg_id\":\"HTTP_RESPONSE\"");
    check_contains(output, "\"duration_ms\"");
    check_contains(output, "\"msg_id\":\"HTTP_REQUEST_HEADERS\"");
    check_contains(output, "\"user_agent\":\"TestAgent/1.0\"");
    check_contains(output, "\"content_type\":\"application/json\"");
    check_contains(output, "\"accept\":\"text/plain, application/json\"");
    check_contains(output, "\"msg_id\":\"HTTP_CONN_CLOSED\"");
    check_contains(output, "\"connection_duration_ms\"");
    
                    // Verify request_id correlation
    std::istringstream iss(output);
    std::string line;
    std::string request_id_value;
    while(std::getline(iss, line)) {
        if(line.find("\"msg_id\":\"HTTP_REQUEST\"") != std::string::npos) {
            auto pos = line.find("\"request_id\":\"");
            if(pos != std::string::npos) {
                                pos += 14;
                auto end_pos = line.find("\"", pos);
                if(end_pos != std::string::npos) {
                    request_id_value = line.substr(pos, end_pos - pos);
                    break;
                }
            }
        }
    }
    
    if(not request_id_value.empty()) {
        check_contains(output, "\"request_id\":\"" + request_id_value + "\"");
    }
                };
            };
        };
    };

    tester::bdd::scenario("Request duration tracking in HTTP responses, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a slow endpoint") = [] {
    auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/slow").response("text/plain", [](auto&&, auto&&, auto&&) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return http::make_response("200 OK"s, "Slow response"s);
    });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made to the slow endpoint") = [server, captured_output] {
    auto capture = slog_capture{captured_output};
    auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
    const auto port_s = std::to_string(port);

    using namespace std::chrono_literals;
    if (port != 0) {
        std::this_thread::sleep_for(200ms);

        try {
            auto stream = connect("127.0.0.1", port_s);
            stream << "GET /slow HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf
                   << net::flush;

            std::string response;
            std::string line;
            int line_count = 0;
            while(line_count < 20 and stream and std::getline(stream, line)) {
                response += line + "\n";
                line_count++;
                if(line.empty() or line == "\r") break;
            }
        } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
    }

    if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Duration is logged and is at least 50ms") = [captured_output] {
    std::string output = captured_output->str();
    check_contains(output, "\"msg_id\":\"HTTP_RESPONSE\"");
    check_contains(output, "\"duration_ms\"");

    // Under --jobs>1 other HTTP servers may briefly share the process redirect;
    // require that at least one HTTP_RESPONSE reflects the 50ms handler sleep.
    auto found_slow = false;
    std::istringstream iss(output);
    std::string line;
    while(std::getline(iss, line)) {
        if(line.find("\"msg_id\":\"HTTP_RESPONSE\"") == std::string::npos)
            continue;
        auto pos = line.find("\"duration_ms\":");
        if(pos == std::string::npos)
            continue;
        pos += 14;
        auto end_pos = line.find_first_of(",}", pos);
        if(end_pos == std::string::npos)
            continue;
        try {
            if(std::stoll(line.substr(pos, end_pos - pos)) >= 50)
                found_slow = true;
        } catch(...) {}
    }
    check_true(found_slow);
                };
            };
        };
    };

    tester::bdd::scenario("HTTP headers logging when no headers present, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
    auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made without tracked headers") = [server, captured_output] {
    auto capture = slog_capture{captured_output};
    auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
    const auto port_s = std::to_string(port);

    using namespace std::chrono_literals;
    if (port != 0) {
        std::this_thread::sleep_for(200ms);

        try {
            auto stream = connect("127.0.0.1", port_s);
            stream << "GET /test HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf
                   << net::flush;

            std::string response;
            std::string line;
            int line_count = 0;
            while(line_count < 20 and stream and std::getline(stream, line)) {
                response += line + "\n";
                line_count++;
                if(line.empty() or line == "\r") break;
            }
        } catch(...) {}

        std::this_thread::sleep_for(200ms);
                    server->stop();
    }

    if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("HTTP_REQUEST_HEADERS is not logged") = [captured_output] {
    std::string output = captured_output->str();
                    check_contains(output, "\"msg_id\":\"HTTP_REQUEST\"");
                    check_contains(output, "\"msg_id\":\"HTTP_RESPONSE\"");
    check_true(output.find("\"msg_id\":\"HTTP_REQUEST_HEADERS\"") == std::string::npos);
                };
            };
        };
    };

    tester::bdd::scenario("HTTP headers logging with partial headers, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
    auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made with only User-Agent header") = [server, captured_output] {
    auto capture = slog_capture{captured_output};
    auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
    const auto port_s = std::to_string(port);

    using namespace std::chrono_literals;
    if (port != 0) {
        std::this_thread::sleep_for(200ms);

        try {
            auto stream = connect("127.0.0.1", port_s);
            stream << "GET /test HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                   << "User-Agent: PartialTest/1.0" << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf
                   << net::flush;

            std::string response;
            std::string line;
            int line_count = 0;
            while(line_count < 20 and stream and std::getline(stream, line)) {
                response += line + "\n";
                line_count++;
                if(line.empty() or line == "\r") break;
            }
        } catch(...) {}

        std::this_thread::sleep_for(200ms);
                    server->stop();
    }

    if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("HTTP_REQUEST_HEADERS is logged with user_agent") = [captured_output] {
    std::string output = captured_output->str();
    check_contains(output, "\"msg_id\":\"HTTP_REQUEST_HEADERS\"");
    check_contains(output, "\"user_agent\":\"PartialTest/1.0\"");
    check_contains(output, "\"content_type\"");
    check_contains(output, "\"accept\"");
                };
            };
        };
    };

    tester::bdd::scenario("HTTP headers logging with empty header values, [net]") = [] {
    if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
    auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made with empty header values") = [server, captured_output] {
    auto capture = slog_capture{captured_output};
    auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
    const auto port_s = std::to_string(port);

    using namespace std::chrono_literals;
    if (port != 0) {
        std::this_thread::sleep_for(200ms);

        try {
            auto stream = connect("127.0.0.1", port_s);
            stream << "GET /test HTTP/1.1" << net::crlf
                   << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "User-Agent: " << net::crlf
                               << "Content-Type: " << net::crlf
                               << "Accept: " << net::crlf
                   << "Connection: close" << net::crlf
                   << net::crlf
                   << net::flush;

            std::string response;
            std::string line;
            int line_count = 0;
            while(line_count < 20 and stream and std::getline(stream, line)) {
                response += line + "\n";
                line_count++;
                if(line.empty() or line == "\r") break;
            }
        } catch(...) {}

        std::this_thread::sleep_for(200ms);
                    server->stop();
    }

    if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("HTTP_REQUEST_HEADERS is not logged") = [captured_output] {
    std::string output = captured_output->str();
                    check_contains(output, "\"msg_id\":\"HTTP_REQUEST\"");
    check_true(output.find("\"msg_id\":\"HTTP_REQUEST_HEADERS\"") == std::string::npos);
                };
            };
        };
    };

    tester::bdd::scenario("X-Correlation-ID generation when missing, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
            auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made without X-Correlation-ID header") = [server, captured_output] {
                auto capture = slog_capture{captured_output};
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string response;
                        std::string line;
                        int line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line)) {
                            response += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Request is processed successfully") = [captured_output] {
                    std::string output = captured_output->str();
                    // Correlation ID is now handled by middleware, not at server level
                    // Server-level logging removed - middleware handles correlation ID generation
                    check_contains(output, "\"msg_id\":\"HTTP_REQUEST\"");
                    
                    // Note: Correlation ID generation is now done by middleware, not server
                    // The server no longer logs CORRELATION_ID_GENERATED
                    auto pos = output.find("\"correlation_id\":\"");
                    if(pos != std::string::npos) {
                        pos += 18;
                        auto end_pos = output.find("\"", pos);
                        if(end_pos != std::string::npos) {
                            std::string correlation_id = output.substr(pos, end_pos - pos);
                            check_eq(correlation_id.size(), 36u);
                            check_eq(correlation_id[8], '-');
                            check_eq(correlation_id[13], '-');
                            check_eq(correlation_id[18], '-');
                            check_eq(correlation_id[23], '-');
                            check_eq(correlation_id[14], '4');
                        }
                    }
                };
            };
        };
    };

    tester::bdd::scenario("X-Correlation-ID preservation when provided, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with logging configured") = [] {
            auto captured_output = std::make_shared<std::stringstream>();

            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request is made with X-Correlation-ID header") = [server, captured_output] {
                auto capture = slog_capture{captured_output};
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        const std::string provided_correlation_id = "550e8400-e29b-41d4-a716-446655440000";
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "X-Correlation-ID: " << provided_correlation_id << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string response;
                        std::string line;
                        int line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line)) {
                            response += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("CORRELATION_ID_GENERATED is not logged") = [captured_output] {
                    std::string output = captured_output->str();
                    check_contains(output, "\"msg_id\":\"HTTP_REQUEST\"");
                    check_true(output.find("\"msg_id\":\"CORRELATION_ID_GENERATED\"") == std::string::npos);
                };
            };
        };
    };

    tester::bdd::scenario("405 Method Not Allowed when route exists but method doesn't, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a GET route registered") = [] {
            auto server = std::make_shared<http::server>();
            // Register POST method by creating a POST route (even if unused)
            // This ensures POST is in m_methods so routing logic can check it
            server->post("/dummy").text("dummy");
            server->get("/test405").text("GET OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST request is made to the GET-only route") = [server] {
                auto response_status = std::make_shared<std::string>("");
                
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test405 HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Accept: */*" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string response;
                        std::string line;
                        int line_count = 0;
                        while(line_count < 5 and stream and std::getline(stream, line)) {
                            response += line + "\n";
                            line_count++;
                            if(line_count == 1) {
                                // First line is status line: "HTTP/1.1 405 Method Not Allowed"
                                // Remove trailing \r if present
                                if(not line.empty() and line.back() == '\r') {
                                    line.pop_back();
                                }
                                auto space1 = line.find(' ');
                                if(space1 != std::string::npos) {
                                    auto space2 = line.find(' ', space1 + 1);
                                    if(space2 != std::string::npos) {
                                        *response_status = line.substr(space1 + 1, space2 - space1 - 1);
                                    } else {
                                        // If no second space, status code is everything after first space
                                        *response_status = line.substr(space1 + 1);
                                    }
                                }
                            }
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 405 Method Not Allowed") = [response_status] {
                    check_eq(*response_status, "405");
                };
            };
        };
    };

    tester::bdd::scenario("404 Not Found when route doesn't exist, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a route registered") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/existing").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET request is made to a non-existent route") = [server] {
                auto response_status = std::make_shared<std::string>("");
                
                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /nonexistent HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Accept: */*" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string response;
                        std::string line;
                        int line_count = 0;
                        while(line_count < 5 and stream and std::getline(stream, line)) {
                            response += line + "\n";
                            line_count++;
                            if(line_count == 1) {
                                // First line is status line: "HTTP/1.0 404 Not Found" or "HTTP/1.1 404 Not Found"
                                // Remove trailing \r if present
                                if(not line.empty() and line.back() == '\r') {
                                    line.pop_back();
                                }
                                auto space1 = line.find(' ');
                                if(space1 != std::string::npos) {
                                    auto space2 = line.find(' ', space1 + 1);
                                    if(space2 != std::string::npos) {
                                        *response_status = line.substr(space1 + 1, space2 - space1 - 1);
                                    } else {
                                        // If no second space, status code is everything after first space
                                        *response_status = line.substr(space1 + 1);
                                    }
                                }
                            }
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 404 Not Found") = [response_status] {
                    check_eq(*response_status, "404");
                };
            };
        };
    };

    // Regression for 626b26f: dispatch matches the full request-target so a
    // query-bearing route regex is also a validity guarantee for the handler.
    tester::bdd::scenario("Router matches full request-target including query pattern, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a query-bearing GET route") = [] {
            auto server = std::make_shared<http::server>();
            server->get(R"(/sell/[A-Z]+/[A-Z]{4}\?qty=[0-9]+&px=[0-9.]+)"s).response(
                "text/plain"sv,
                [](auto, auto, auto&) {
                    return http::make_response(http::status_ok, "sell"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("GET /sell/SAMPO/XHEL?qty=13&px=13.1300 and GET without query") = [server] {
                auto ok_status = std::make_shared<std::string>("");
                auto bad_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                const auto status_of = [&](std::string_view target) {
                    auto stream = connect("127.0.0.1", port_s);
                    stream << "GET " << target << " HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf << net::flush;
                    std::string line;
                    if(stream and std::getline(stream, line))
                    {
                        if(not line.empty() and line.back() == '\r')
                            line.pop_back();
                        auto space1 = line.find(' ');
                        if(space1 != std::string::npos)
                        {
                            auto space2 = line.find(' ', space1 + 1);
                            return space2 != std::string::npos
                                ? line.substr(space1 + 1, space2 - space1 - 1)
                                : line.substr(space1 + 1);
                        }
                    }
                    return std::string{};
                };

                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        *ok_status = status_of("/sell/SAMPO/XHEL?qty=13&px=13.1300"sv);
                        *bad_status = status_of("/sell/SAMPO/XHEL"sv);
                    }
                    catch(...) {}
                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("Valid query matches; missing query is 404") = [ok_status, bad_status] {
                    check_eq(*ok_status, "200");
                    check_eq(*bad_status, "404");
                };
            };
        };
    };

    tester::bdd::scenario("400 Bad Request when Host header is missing, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a route registered") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET request is made without a Host header") = [server] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 400 Bad Request") = [response_status] {
                    check_eq(*response_status, "400");
                };
            };
        };
    };

    tester::bdd::scenario("400 Bad Request when Content-Length is invalid, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a route registered") = [] {
            auto server = std::make_shared<http::server>();
            server->post("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST request has a non-numeric Content-Length") = [server] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: not-a-number" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 400 Bad Request") = [response_status] {
                    check_eq(*response_status, "400");
                };
            };
        };
    };

    // Regression: request-line / header parsing used unbounded operator>> and
    // getline, so a giant header (or URI) could OOM the process before the
    // Content-Length body cap applied. Cap the head and answer 431.
    tester::bdd::scenario("431 when request head exceeds max_request_head_size, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a small request-head limit") = [] {
            auto server = std::make_shared<http::server>();
            server->max_request_head_size(256);
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET sends a header larger than the head limit") = [server] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        const auto filler = std::string(512, 'A');
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "X-Fill: " << filler << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 431 Request Header Fields Too Large") = [response_status] {
                    check_eq(*response_status, "431");
                };
            };
        };
    };

    // Regression: read_request_head originally required "\r\n\r\n" only. LF-only
    // clients (RFC 7230 §3.5 / netcat-style) then blocked forever in get().
    tester::bdd::scenario("LF-only request line endings get a normal response, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a simple GET route") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/lf").text("lf-ok");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET uses bare LF line terminators") = [server] {
                auto response_status = std::make_shared<std::string>("");
                auto response_body = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        // Bare LF (no CR) — must not hang the server handler thread.
                        stream << "GET /lf HTTP/1.1\n"
                               << "Host: 127.0.0.1:8096\n"
                               << "Connection: close\n"
                               << "\n"
                               << std::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                        // Drain headers, then body.
                        while(stream and std::getline(stream, line)) {
                            if(line.empty() or line == "\r")
                                break;
                        }
                        if(stream)
                            std::getline(stream, *response_body);
                        if(not response_body->empty() and response_body->back() == '\r')
                            response_body->pop_back();
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 200 and body is lf-ok") = [response_status, response_body] {
                    check_eq(*response_status, "200");
                    check_eq(*response_body, "lf-ok");
                };
            };
        };
    };

    tester::bdd::scenario("413 when Content-Length exceeds max_request_body_size before allocate, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a 64-byte body limit") = [] {
            auto server = std::make_shared<http::server>();
            server->max_request_body_size(64);
            server->post("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST declares Content-Length above the limit without sending a body") = [server] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 1048576" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response status is 413 Payload Too Large") = [response_status] {
                    check_eq(*response_status, "413");
                };
            };
        };
    };

    tester::bdd::scenario("default max_request_body_size is 1 MiB, [net]") = [] {
        tester::bdd::given("A new HTTP server") = [] {
            auto server = std::make_shared<http::server>();

            tester::bdd::when("The body limit is read") = [server] {
                const auto limit = server->max_request_body_size();

                tester::bdd::then("The default is 1 MiB") = [limit] {
                    check_eq(limit, http::default_max_request_body_size);
                    check_eq(limit, std::size_t{1024 * 1024});
                };
            };
        };
    };

    tester::bdd::scenario("default body limit rejects Content-Length above 1 MiB, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server left on the default body limit") = [] {
            auto server = std::make_shared<http::server>();
            server->post("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST declares Content-Length one byte over 1 MiB and sends no body") = [server] {
                auto response_status = std::make_shared<std::string>("");
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: " << (http::default_max_request_body_size + 1) << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                        int line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line)) {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 413 with a plain-text nosniff error") = [response_status, response_headers] {
                    check_eq(*response_status, "413");
                    check_contains(*response_headers, "Server: net\r");
                    check_contains(*response_headers, "X-Content-Type-Options: nosniff");
                    check_contains(*response_headers, "Content-Type: text/plain; charset=utf-8");
                };
            };
        };
    };

    tester::bdd::scenario("responses send a fixed Server token and nosniff, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with one text route") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/ok").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client GETs the route and an unknown path") = [server] {
                auto ok_headers = std::make_shared<std::string>("");
                auto missing_headers = std::make_shared<std::string>("");

                auto read_headers = [](std::uint16_t port, std::string_view path) {
                    auto headers = ""s;
                    const auto port_s = std::to_string(port);
                    auto stream = connect("127.0.0.1", port_s);
                    stream << "GET " << path << " HTTP/1.1" << net::crlf
                           << "Host: 127.0.0.1:" << port_s << net::crlf
                           << "Connection: close" << net::crlf
                           << net::crlf
                           << net::flush;
                    std::string line;
                    auto line_count = 0;
                    while(line_count < 20 and stream and std::getline(stream, line)) {
                        headers += line + "\n";
                        line_count++;
                        if(line.empty() or line == "\r") break;
                    }
                    return headers;
                };

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);
                    try {
                        *ok_headers = read_headers(port, "/ok");
                        *missing_headers = read_headers(port, "/missing");
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Both responses hide the hostname and set nosniff") = [ok_headers, missing_headers] {
                    check_contains(*ok_headers, "200");
                    check_contains(*ok_headers, "Server: net\r");
                    check_contains(*ok_headers, "X-Content-Type-Options: nosniff");
                    check_contains(*ok_headers, "Referrer-Policy: no-referrer");
                    check_contains(*ok_headers, "X-Frame-Options: DENY");
                    check_contains(*ok_headers, "Permissions-Policy: camera=(), microphone=(), geolocation=()");
                    check_contains(*ok_headers, "Content-Type: text/plain");
                    check_false(ok_headers->contains("Content-Type: */*"sv));

                    check_contains(*missing_headers, "404");
                    check_contains(*missing_headers, "Server: net\r");
                    check_contains(*missing_headers, "X-Content-Type-Options: nosniff");
                    check_contains(*missing_headers, "Referrer-Policy: no-referrer");
                    check_contains(*missing_headers, "X-Frame-Options: DENY");
                    check_contains(*missing_headers, "Permissions-Policy: camera=(), microphone=(), geolocation=()");
                    check_contains(*missing_headers, "Content-Type: text/plain; charset=utf-8");
                    check_false(missing_headers->contains("Content-Type: */*"sv));
                };
            };
        };
    };

    tester::bdd::scenario("server_token replaces the Server header, [net]") = [] {
        tester::bdd::given("A new HTTP server") = [] {
            auto server = std::make_shared<http::server>();

            tester::bdd::when("The token is read, replaced, cleared, and rejected") = [server] {
                tester::bdd::then("The default is net, a product name sticks, and controls are refused") = [server] {
                    check_eq(server->server_token(), http::default_server_token);
                    server->server_token("YarDB"sv);
                    check_eq(server->server_token(), "YarDB"sv);
                    server->server_token(""sv);
                    check_true(server->server_token().empty());
                    check_throws_as<std::invalid_argument>([server] {
                        server->server_token("Yar\rDB"sv);
                    });
                    check_true(server->server_token().empty());
                };
            };
        };
    };

    tester::bdd::scenario("server_token is the only Server header on the wire, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server whose handler also sets Server") = [] {
            auto server = std::make_shared<http::server>();
            server->server_token("YarDB"sv);
            server->get("/ok").response("text/plain",
                [](std::string_view, std::string_view, http::headers&) {
                    auto out = http::headers{};
                    out.set("Server"s, "spoofed"s);
                    out.set("x-mark"s, "1"s);
                    return http::make_response(http::status_ok, "OK"s, std::make_optional(out));
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client GETs the route") = [server] {
                auto headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /ok HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;
                        std::string line;
                        auto line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line))
                        {
                            *headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r")
                                break;
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The wire shows YarDB once and drops the handler token") = [headers] {
                    check_contains(*headers, "Server: YarDB\r");
                    check_false(headers->contains("spoofed"sv));
                    check_contains(*headers, "x-mark: 1");
                    const auto first = headers->find("Server:");
                    check_true(first != std::string::npos);
                    check_eq(headers->find("Server:", first + 1), std::string::npos);
                };
            };
        };
    };

    tester::bdd::scenario("an empty server_token omits Server, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server with an empty token") = [] {
            auto server = std::make_shared<http::server>();
            server->server_token(""sv);
            server->get("/ok").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client GETs the route") = [server] {
                auto headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /ok HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;
                        std::string line;
                        auto line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line))
                        {
                            *headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r")
                                break;
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The response has no Server header") = [headers] {
                    check_contains(*headers, "200");
                    check_eq(headers->find("Server:"), std::string::npos);
                };
            };
        };
    };

    tester::bdd::scenario("default request read timeout is 30s, [net]") = [] {
        tester::bdd::given("A new HTTP server") = [] {
            auto server = std::make_shared<http::server>();

            tester::bdd::when("The request read timeout is read") = [server] {
                const auto limit = server->read_timeout();

                tester::bdd::then("The default is 30 seconds and accept timeout stays separate") = [limit, server] {
                    check_eq(limit, http::default_read_timeout);
                    check_eq(limit.count(), 30'000);
                    check_eq(server->timeout().count(), 0);
                };
            };
        };
    };

    tester::bdd::scenario("partial request head times out with 408, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a 200ms request read timeout") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");
            server->read_timeout(std::chrono::milliseconds{200});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client sends a request line and then stops") = [server] {
                auto response_status = std::make_shared<std::string>("");
                auto elapsed_ms = std::make_shared<long long>(0);

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET / HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1" << net::crlf
                               << net::flush;

                        const auto start = std::chrono::steady_clock::now();
                        std::string line;
                        if(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos)
                            {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                        *elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start).count();
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("Response is 408 before the idle timeout window ends") = [response_status, elapsed_ms] {
                    check_eq(*response_status, "408");
                    check_true(*elapsed_ms >= 150);
                    check_true(*elapsed_ms < 2000);
                };
            };
        };
    };

    tester::bdd::scenario("idle connection with no bytes closes without 408, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a 200ms request read timeout") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");
            server->read_timeout(std::chrono::milliseconds{200});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client connects and sends nothing") = [server] {
                auto saw_bytes = std::make_shared<bool>(false);
                auto elapsed_ms = std::make_shared<long long>(0);

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        const auto start = std::chrono::steady_clock::now();
                        const auto ch = stream.get();
                        *elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start).count();
                        *saw_bytes = ch != std::char_traits<char>::eof();
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The server closes the idle connection") = [saw_bytes, elapsed_ms] {
                    check_true(not *saw_bytes);
                    check_true(*elapsed_ms >= 150);
                    check_true(*elapsed_ms < 2000);
                };
            };
        };
    };

    tester::bdd::scenario("request body times out with 408, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a 200ms request read timeout") = [] {
            auto server = std::make_shared<http::server>();
            server->post("/test").text("OK");
            server->read_timeout(std::chrono::milliseconds{200});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST finishes its headers and never sends the body") = [server] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 4" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos)
                            {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("Response is 408 Request Timeout") = [response_status] {
                    check_eq(*response_status, "408");
                };
            };
        };
    };

    tester::bdd::scenario("a prompt request still succeeds under a short read timeout, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a 200ms request read timeout") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/ok").text("OK");
            server->read_timeout(std::chrono::milliseconds{200});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("The client sends a complete GET immediately") = [server] {
                auto response = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET /ok HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        auto line_count = 0;
                        while(line_count < 30 and stream and std::getline(stream, line))
                        {
                            *response += line;
                            *response += '\n';
                            line_count++;
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("Response is 200 OK") = [response] {
                    check_contains(*response, "200");
                    check_contains(*response, "OK");
                    check_false(response->contains("408"sv));
                };
            };
        };
    };

    tester::bdd::scenario("Connection header is echoed on successful responses, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a route registered") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/test").text("OK");
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET request asks to close the connection") = [server] {
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        int line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line)) {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response includes Connection: close") = [response_headers] {
                    check_contains(*response_headers, "Connection: close");
                };
            };
        };
    };

    // Regression: duplicate Content-Length used to last-wins, so a proxy that
    // honored the first value could desync and smuggle a follow-on request.
    tester::bdd::scenario("400 when Content-Length is duplicated, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a POST route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->post("/test").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST sends two Content-Length headers") = [server, handled] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 4" << net::crlf
                               << "Content-Length: 0" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << "smuggle" << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 400 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "400");
                    check_false(handled->load());
                };
            };
        };
    };

    // Regression: a `\r\r\n` line ended header parsing while the head reader went
    // on, so a Transfer-Encoding after it skipped the TE rejection.
    tester::bdd::scenario("400 when a stray CR line hides Transfer-Encoding, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a POST route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->post("/test").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("Transfer-Encoding follows a line of a lone CR") = [server, handled] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "\r\r\n"
                               << "Transfer-Encoding: chunked" << net::crlf
                               << net::crlf
                               << "0" << net::crlf << net::crlf << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 400 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "400");
                    check_false(handled->load());
                };
            };
        };
    };

    // Regression: duplicate Host used to last-wins, so a proxy that honored the
    // first value could route to the victim while the app saw the attacker Host.
    tester::bdd::scenario("400 when Host is duplicated, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a GET route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->get("/test").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET sends two Host headers") = [server, handled] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: victim.example" << net::crlf
                               << "Host: evil.attacker" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 400 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "400");
                    check_false(handled->load());
                };
            };
        };
    };

    // Regression: Transfer-Encoding was ignored while Content-Length framed the
    // body, which desynchronizes from proxies that decode chunked requests.
    tester::bdd::scenario("400 when Transfer-Encoding is present, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a POST route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->post("/test").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A POST declares Transfer-Encoding: chunked") = [server, handled] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "POST /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Transfer-Encoding: chunked" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << "0" << net::crlf
                               << net::crlf << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 400 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "400");
                    check_false(handled->load());
                };
            };
        };
    };

    // CORS preflight: options() + cors_middleware, or GET wrapped in cors_middleware
    // (OPTIONS falls back to GET; cors short-circuits before the GET body runs).
    tester::bdd::scenario("OPTIONS CORS preflight reaches cors_middleware via options(), [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with POST and OPTIONS wrapped in cors_middleware") = [] {
            auto server = std::make_shared<http::server>();
            auto handler_invoked = std::make_shared<std::atomic<bool>>(false);

            auto allowed_origin = [](std::string_view origin) {
                return origin == "http://localhost:8080"sv;
            };
            auto cors_mw = http::middleware::cors_middleware(
                allowed_origin,
                std::vector<std::string>{"GET"s, "POST"s, "OPTIONS"s},
                std::vector<std::string>{"Content-Type"s, "Authorization"s},
                true,
                std::optional<int>{3600});

            auto post_handler = [handler_invoked](auto&&, auto&&, auto&&){
                handler_invoked->store(true);
                return http::make_response(http::status_created, "Created"s, std::optional<http::headers>{});
            };
            auto wrapped = cors_mw(post_handler);
            server->post("/api/data").response("application/json", wrapped);
            server->options("/api/data").response("application/json", wrapped);
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("Browser-style OPTIONS preflight is sent to the route") = [server, handler_invoked] {
                auto response_status = std::make_shared<std::string>("");
                auto acao = std::make_shared<std::string>("");
                auto acam = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "OPTIONS /api/data HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Origin: http://localhost:8080" << net::crlf
                               << "Access-Control-Request-Method: POST" << net::crlf
                               << "Access-Control-Request-Headers: content-type,authorization" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        int line_count = 0;
                        while(line_count < 30 and stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            ++line_count;
                            if(line_count == 1) {
                                auto space1 = line.find(' ');
                                if(space1 != std::string::npos) {
                                    auto space2 = line.find(' ', space1 + 1);
                                    *response_status = space2 != std::string::npos
                                        ? line.substr(space1 + 1, space2 - space1 - 1)
                                        : line.substr(space1 + 1);
                                }
                            } else if(line.starts_with("access-control-allow-origin:"sv)) {
                                *acao = std::string{utils::trim(std::string_view{line}.substr(line.find(':') + 1))};
                            } else if(line.starts_with("access-control-allow-methods:"sv)) {
                                *acam = std::string{utils::trim(std::string_view{line}.substr(line.find(':') + 1))};
                            }
                            if(line.empty()) break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 204 with CORS headers and POST handler is not run") =
                    [response_status, acao, acam, handler_invoked] {
                        check_eq(*response_status, "204");
                        check_eq(*acao, "http://localhost:8080");
                        check_true(acam->contains("POST"));
                        check_false(handler_invoked->load());
                    };
            };
        };
    };

    // Regression: OPTIONS on a POST-only path must not run the POST handler
    // (no GET fallback → automatic 204).
    tester::bdd::scenario("OPTIONS preflight does not execute POST handler without options(), [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a bare POST route (no CORS, no options)") = [] {
            auto server = std::make_shared<http::server>();
            auto handler_invoked = std::make_shared<std::atomic<bool>>(false);

            server->post("/api/mutate").response("application/json",
                [handler_invoked](auto&&, auto&&, auto&&){
                    handler_invoked->store(true);
                    return http::make_response(http::status_created, "mutated"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("OPTIONS preflight is sent with Access-Control-Request-Method") =
                [server, handler_invoked] {
                auto response_status = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "OPTIONS /api/mutate HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Origin: http://evil.example" << net::crlf
                               << "Access-Control-Request-Method: POST" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line)) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            auto space1 = line.find(' ');
                            if(space1 != std::string::npos) {
                                auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 != std::string::npos
                                    ? line.substr(space1 + 1, space2 - space1 - 1)
                                    : line.substr(space1 + 1);
                            }
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 204 and the POST handler is not run") =
                    [response_status, handler_invoked] {
                        check_eq(*response_status, "204");
                        check_false(handler_invoked->load());
                    };
            };
        };
    };

    tester::bdd::scenario("SSE route streams events without Content-Length, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with an SSE endpoint and a JSON route") = [] {
            auto server = std::make_shared<http::server>();
            auto last_event_id = std::make_shared<std::string>();

            server->get("/json").json(R"({"ok":true})");
            server->sse("/events").cors([](std::string_view o) {
                return o == "http://localhost:3000";
            }).sse([last_event_id](http::sse::session& session, auto, http::headers& hdr) {
                if(hdr.contains("last-event-id"s))
                    *last_event_id = hdr["last-event-id"s];
                session.send_comment("ok");
                session.send_event("tick", "1", "1");
                session.send_event("tick", "2", "2");
            });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client GETs /events with Last-Event-ID") = [server, last_event_id] {
                auto status = std::make_shared<std::string>();
                auto headers_raw = std::make_shared<std::string>();
                auto body = std::make_shared<std::string>();
                auto json_response = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        {
                            auto stream = connect("127.0.0.1", port_s);
                            stream << "GET /events HTTP/1.1" << net::crlf
                                   << "Host: 127.0.0.1:" << port_s << net::crlf
                                   << "Accept: text/event-stream" << net::crlf
                                   << "Last-Event-ID: 7" << net::crlf
                                   << "Origin: http://localhost:3000" << net::crlf
                                   << "Connection: close" << net::crlf
                                   << net::crlf
                                   << net::flush;

                            std::string line;
                            if(stream and std::getline(stream, line))
                            {
                                if(not line.empty() and line.back() == '\r')
                                    line.pop_back();
                                *status = line;
                            }
                            while(stream and std::getline(stream, line))
                            {
                                if(not line.empty() and line.back() == '\r')
                                    line.pop_back();
                                if(line.empty())
                                    break;
                                *headers_raw += line;
                                *headers_raw += '\n';
                            }
                            *body = std::string{
                                std::istreambuf_iterator<char>{stream},
                                std::istreambuf_iterator<char>{}};
                        }

                        // Normal JSON route still uses Content-Length + keep-alive path.
                        {
                            auto stream = connect("127.0.0.1", port_s);
                            stream << "GET /json HTTP/1.1" << net::crlf
                                   << "Host: 127.0.0.1:" << port_s << net::crlf
                                   << "Connection: close" << net::crlf
                                   << net::crlf
                                   << net::flush;
                            *json_response = std::string{
                                std::istreambuf_iterator<char>{stream},
                                std::istreambuf_iterator<char>{}};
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

                tester::bdd::then("SSE headers, framing, Last-Event-ID, and JSON Content-Length work") =
                    [status, headers_raw, body, json_response, last_event_id] {
                        check_contains(*status, "200");
                        check_contains(*headers_raw, "Content-Type: text/event-stream");
                        check_contains(*headers_raw, "Cache-Control: no-cache");
                        check_contains(*headers_raw, "Access-Control-Allow-Origin: http://localhost:3000");
                        check_contains(*headers_raw, "Vary: Origin");
                        check_contains(*headers_raw, "Server: net\n");
                        check_contains(*headers_raw, "X-Content-Type-Options: nosniff");
                        check_false(headers_raw->contains("Content-Length:"sv));
                        check_contains(*body, ": ok\n");
                        check_contains(*body, "event: tick\ndata: 1\nid: 1\n\n");
                        check_contains(*body, "event: tick\ndata: 2\nid: 2\n\n");
                        check_eq(*last_event_id, "7"s);
                        check_contains(*json_response, "Content-Length:");
                        check_contains(*json_response, R"({"ok":true})");
                    };
            };
        };
    };

    tester::bdd::scenario("SSE session ends when the client disconnects, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An SSE handler that streams until closed") = [] {
            auto server = std::make_shared<http::server>();
            auto stopped_cleanly = std::make_shared<std::atomic<bool>>(false);

            server->sse("/stream").sse([stopped_cleanly](http::sse::session& session, auto, auto&) {
                session.send_event("start", "1");
                for(auto i = 0; i < 200 and not session.closed(); ++i)
                {
                    if(not session.send_comment("hb"))
                        break;
                    std::this_thread::sleep_for(std::chrono::milliseconds{10});
                }
                stopped_cleanly->store(true);
            });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("The client reads one event and closes") = [server, stopped_cleanly] {
                auto got_start = std::make_shared<std::atomic<bool>>(false);

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /stream HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string all;
                        char ch{};
                        while(stream.get(ch))
                        {
                            all.push_back(ch);
                            if(all.contains("event: start\ndata: 1\n\n"))
                            {
                                got_start->store(true);
                                break;
                            }
                            if(all.size() > 4096)
                                break;
                        }
                        stream.close();
                    }
                    catch(...)
                    {
                    }

                    // Allow the writer to observe the closed peer and exit.
                    for(auto i = 0; i < 100 and not stopped_cleanly->load(); ++i)
                        std::this_thread::sleep_for(20ms);
                    server->stop();
                }

                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("Client saw the start event and the server session exited") =
                    [got_start, stopped_cleanly] {
                        check_true(got_start->load());
                        check_true(stopped_cleanly->load());
                    };
            };
        };
    };

    // Regression: custom response headers used to be written after the server's
    // Content-Length / Connection. Echoing the request Content-Length (copy-all
    // headers) produced two CL values — proxies that prefer the last desync.
    tester::bdd::scenario("Custom response headers omit echoed Content-Length, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A handler that copies request headers into the response") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/echo-hdrs").response("text/plain",
                [](std::string_view, std::string_view, http::headers& hdr) {
                    auto out = http::headers{};
                    for(const auto& [name, value] : hdr)
                        out.set(name, value);
                    out.set("x-ok"s, "1"s);
                    return http::make_response(http::status_ok, "OK"s, std::make_optional(out));
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET declares Content-Length: 0") = [server] {
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /echo-hdrs HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 0" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        int line_count = 0;
                        while(line_count < 40 and stream and std::getline(stream, line)) {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response has a single Content-Length and keeps safe custom headers") =
                    [response_headers] {
                        check_contains(*response_headers, "Content-Length: 2");
                        check_contains(*response_headers, "x-ok: 1");
                        // Must not re-emit the request's content-length: 0.
                        check_false(response_headers->contains("content-length: 0"));
                        check_false(response_headers->contains("Content-Length: 0"));
                    };
            };
        };
    };

    // Regression: CR/LF/NUL in custom header values used to be written verbatim
    // (response splitting). Includes CORS Origin bare-CR reflection paths.
    tester::bdd::scenario("Custom response headers omit CR/LF values, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A handler that returns a header value containing CR") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/split").response("text/plain",
                [](std::string_view, std::string_view, http::headers&) {
                    auto out = http::headers{};
                    out.set("x-injected"s, "ok\rX-Evil: 1"s);
                    out.set("x-safe"s, "yes"s);
                    return http::make_response(http::status_ok, "OK"s, std::make_optional(out));
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET hits the route") = [server] {
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /split HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        int line_count = 0;
                        while(line_count < 40 and stream and std::getline(stream, line)) {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Unsafe header is omitted and safe custom header remains") =
                    [response_headers] {
                        check_contains(*response_headers, "x-safe: yes");
                        check_false(response_headers->contains("x-injected"));
                        check_false(response_headers->contains("X-Evil"));
                    };
            };
        };
    };

    // Regression: other hop-by-hop / framing-adjacent names must not be echoed
    // into the response either (Upgrade, Keep-Alive, TE, Trailer, proxy-*).
    tester::bdd::scenario("Custom response headers omit hop-by-hop names, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A handler that returns hop-by-hop custom headers") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/hop").response("text/plain",
                [](std::string_view, std::string_view, http::headers&) {
                    auto out = http::headers{};
                    out.set("Upgrade"s, "websocket"s);
                    out.set("Keep-Alive"s, "timeout=5"s);
                    out.set("TE"s, "trailers"s);
                    out.set("Trailer"s, "Expires"s);
                    out.set("Proxy-Connection"s, "keep-alive"s);
                    out.set("Proxy-Authenticate"s, "Basic"s);
                    out.set("Proxy-Authorization"s, "Basic abc"s);
                    out.set("Transfer-Encoding"s, "chunked"s);
                    out.set("x-ok"s, "1"s);
                    return http::make_response(http::status_ok, "OK"s, std::make_optional(out));
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A GET hits the route") = [server] {
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if (port != 0) {
                    std::this_thread::sleep_for(200ms);

                    try {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /hop HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        int line_count = 0;
                        while(line_count < 40 and stream and std::getline(stream, line)) {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    } catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if (server_thread.joinable()) server_thread.join();

                tester::bdd::then("Hop-by-hop names are omitted and safe custom header remains") =
                    [response_headers] {
                        check_contains(*response_headers, "x-ok: 1");
                        check_contains(*response_headers, "Content-Length: 2");
                        check_false(response_headers->contains("Upgrade"));
                        check_false(response_headers->contains("Keep-Alive"));
                        check_false(response_headers->contains("TE:"));
                        check_false(response_headers->contains("Trailer"));
                        check_false(response_headers->contains("Proxy-Connection"));
                        check_false(response_headers->contains("Proxy-Authenticate"));
                        check_false(response_headers->contains("Proxy-Authorization"));
                        check_false(response_headers->contains("Transfer-Encoding"));
                        check_false(response_headers->contains("chunked"));
                    };
            };
        };
    };

    // Regression: SSE CORS reflected Origin directly onto the wire, bypassing
    // write_custom_response_headers (#50). Default MCP-style `http://host:*`
    // allowlists still match after an embedded CR, enabling header injection.
    tester::bdd::scenario("SSE CORS omits Origin values with CR/LF/NUL, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An SSE endpoint with a port-wildcard Origin allowlist") = [] {
            auto server = std::make_shared<http::server>();
            server->sse("/events").cors([](std::string_view origin) {
                // Same shape as http::mcp::match_allow_pattern("http://127.0.0.1:*").
                constexpr auto prefix = "http://127.0.0.1"sv;
                if(origin == prefix)
                    return true;
                return origin.starts_with(prefix)
                    and origin.size() > prefix.size()
                    and origin[prefix.size()] == ':';
            }).sse([](http::sse::session& session, auto, auto&) {
                session.send_comment("ok");
            });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client sends Origin with an embedded CR") = [server] {
                auto headers_raw = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        // Embedded CR after a matching port suffix: allowlist
                        // would accept this, but reflecting it splits headers.
                        stream << "GET /events HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Accept: text/event-stream" << net::crlf
                               << "Origin: http://127.0.0.1:8104\rX-Evil: 1" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        auto line_count = 0;
                        while(line_count < 40 and stream and std::getline(stream, line))
                        {
                            *headers_raw += line;
                            *headers_raw += '\n';
                            ++line_count;
                            if(line.empty() or line == "\r")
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

                // The header parser now rejects the bare CR before CORS runs.
                tester::bdd::then("The request is rejected and no injected header appears") =
                    [headers_raw] {
                        check_contains(*headers_raw, "400 Bad Request");
                        check_false(headers_raw->contains("Access-Control-Allow-Origin"sv));
                        check_false(headers_raw->contains("X-Evil"sv));
                        check_false(headers_raw->contains("x-evil"sv));
                    };
            };
        };
    };

    tester::bdd::scenario("X-Frame-Options can be turned off, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server that omits the default DENY and a handler that sets SAMEORIGIN") = [] {
            auto server = std::make_shared<http::server>();
            check_true(server->frame_options());
            server->frame_options(false);
            server->get("/embed").response("text/html",
                [](std::string_view, std::string_view, http::headers&) {
                    auto out = http::headers{};
                    out.set("x-frame-options"s, "SAMEORIGIN"s);
                    out.set("referrer-policy"s, "unsafe-url"s);
                    return http::make_response(http::status_ok, "<p>hi</p>"s, std::make_optional(out));
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client GETs the page") = [server] {
                auto response_headers = std::make_shared<std::string>("");

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /embed HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;
                        std::string line;
                        auto line_count = 0;
                        while(line_count < 30 and stream and std::getline(stream, line))
                        {
                            *response_headers += line + "\n";
                            line_count++;
                            if(line.empty() or line == "\r") break;
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("SAMEORIGIN is kept and the other browser headers stay") = [response_headers] {
                    check_contains(*response_headers, "x-frame-options: SAMEORIGIN");
                    check_false(response_headers->contains("X-Frame-Options: DENY"sv));
                    check_contains(*response_headers, "Referrer-Policy: no-referrer");
                    check_false(response_headers->contains("unsafe-url"sv));
                    check_contains(*response_headers, "Permissions-Policy: camera=(), microphone=(), geolocation=()");
                };
            };
        };
    };

    tester::bdd::scenario("Expect 100-continue is answered before the body, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A POST route that echoes the body") = [] {
            auto server = std::make_shared<http::server>();
            auto seen = std::make_shared<std::string>();
            server->post("/echo").response("text/plain",
                [seen](std::string_view, std::string_view body, http::headers&) {
                    *seen = std::string{body};
                    return http::make_response(http::status_ok, std::string{body});
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("The client waits for 100 Continue before sending the body") = [server, seen] {
                auto interim = std::make_shared<std::string>();
                auto final_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "POST /echo HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 4" << net::crlf
                               << "Expect: 100-continue" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        auto status_code = [](std::string line) {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            const auto space1 = line.find(' ');
                            if(space1 == std::string::npos)
                                return std::string{};
                            const auto space2 = line.find(' ', space1 + 1);
                            return space2 == std::string::npos
                                ? line.substr(space1 + 1)
                                : line.substr(space1 + 1, space2 - space1 - 1);
                        };

                        std::string line;
                        if(stream and std::getline(stream, line))
                            *interim = status_code(line);
                        auto skips = 0;
                        while(skips < 10 and stream and std::getline(stream, line))
                        {
                            skips++;
                            if(line.empty() or line == "\r") break;
                        }

                        stream << "ping" << net::flush;

                        if(stream and std::getline(stream, line))
                            *final_status = status_code(std::move(line));
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("The handler sees the body after 100 and the final status is 200") = [interim, final_status, seen] {
                    check_eq(*interim, "100");
                    check_eq(*final_status, "200");
                    check_eq(*seen, "ping");
                };
            };
        };
    };

    tester::bdd::scenario("unsupported Expect is 417 and the body is not read, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A POST route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->post("/echo").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->read_timeout(std::chrono::milliseconds{500});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("The client sends Expect: deflate and no body") = [server, handled] {
                auto response_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "POST /echo HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Content-Length: 4" << net::crlf
                               << "Expect: deflate" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            const auto space1 = line.find(' ');
                            if(space1 != std::string::npos)
                            {
                                const auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 == std::string::npos
                                    ? line.substr(space1 + 1)
                                    : line.substr(space1 + 1, space2 - space1 - 1);
                            }
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 417 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "417");
                    check_false(handled->load());
                };
            };
        };
    };

    tester::bdd::scenario("folded header lines are 400, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An HTTP server with a GET route") = [] {
            auto server = std::make_shared<http::server>();
            auto handled = std::make_shared<std::atomic<bool>>(false);
            server->get("/test").response("text/plain",
                [handled](std::string_view, std::string_view, http::headers&) {
                    handled->store(true);
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A request folds a header onto the next line") = [server, handled] {
                auto response_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET /test HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "X-Folded: 1" << net::crlf
                               << " folded" << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;

                        std::string line;
                        if(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            const auto space1 = line.find(' ');
                            if(space1 != std::string::npos)
                            {
                                const auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 == std::string::npos
                                    ? line.substr(space1 + 1)
                                    : line.substr(space1 + 1, space2 - space1 - 1);
                            }
                        }
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("Response is 400 and the handler is not invoked") = [response_status, handled] {
                    check_eq(*response_status, "400");
                    check_false(handled->load());
                };
            };
        };
    };

    tester::bdd::scenario("a control character in the status or content type is 500, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("Handlers that put CR into the status and the content type") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/status").response("text/plain",
                [](std::string_view, std::string_view, http::headers&) {
                    return http::make_response("200 OK\r\nX-Injected: yes"s, "OK"s);
                });
            server->get("/type").response("text/plain\r\nX-Injected: yes",
                [](std::string_view, std::string_view, http::headers&) {
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->timeout(std::chrono::seconds{1});

            auto read_headers = [](std::uint16_t port, std::string_view path) {
                auto headers = ""s;
                const auto port_s = std::to_string(port);
                auto stream = connect("127.0.0.1", port_s);
                stream << "GET " << path << " HTTP/1.1" << net::crlf
                       << "Host: 127.0.0.1:" << port_s << net::crlf
                       << "Connection: close" << net::crlf
                       << net::crlf
                       << net::flush;
                std::string line;
                auto line_count = 0;
                while(line_count < 30 and stream and std::getline(stream, line))
                {
                    headers += line + "\n";
                    line_count++;
                    if(line.empty() or line == "\r") break;
                }
                return headers;
            };

            tester::bdd::when("A client GETs both routes") = [server, read_headers] {
                auto status_headers = std::make_shared<std::string>();
                auto type_headers = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    try
                    {
                        *status_headers = read_headers(port, "/status");
                        *type_headers = read_headers(port, "/type");
                    }
                    catch(...) {}

                    std::this_thread::sleep_for(200ms);
                    server->stop();
                }

                if(server_thread.joinable()) server_thread.join();

                tester::bdd::then("Both responses are stock 500s and the injected line is absent") = [status_headers, type_headers] {
                    check_contains(*status_headers, "500");
                    check_false(status_headers->contains("X-Injected"sv));
                    check_contains(*status_headers, "Content-Type: text/plain; charset=utf-8");
                    check_contains(*type_headers, "500");
                    check_false(type_headers->contains("X-Injected"sv));
                    check_contains(*type_headers, "Content-Type: text/plain; charset=utf-8");
                };
            };
        };
    };

    tester::bdd::scenario("default connection cap is 128, [net]") = [] {
        tester::bdd::given("A new HTTP server") = [] {
            auto server = std::make_shared<http::server>();

            tester::bdd::when("The connection cap is read and cleared") = [server] {
                const auto limit = server->max_connections();
                server->max_connections(0);

                tester::bdd::then("The default is 128 and zero means unlimited") = [limit, server] {
                    check_eq(limit, http::default_max_connections);
                    check_eq(limit, std::size_t{128});
                    check_eq(server->max_connections(), std::size_t{0});
                };
            };
        };
    };

    tester::bdd::scenario("connection cap answers 503 without another handler, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server whose cap is one held connection") = [] {
            auto server = std::make_shared<http::server>();
            auto entered = std::make_shared<std::atomic<bool>>(false);
            auto release = std::make_shared<std::atomic<bool>>(false);
            server->max_connections(1);
            server->get("/hold").response("text/plain",
                [entered, release](std::string_view, std::string_view, http::headers&) {
                    entered->store(true);
                    while(not release->load())
                        std::this_thread::sleep_for(std::chrono::milliseconds{10});
                    return http::make_response(http::status_ok, "OK"s);
                });
            server->read_timeout(std::chrono::seconds{5});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A second client connects while the first handler is still running") = [server, entered, release] {
                auto response_status = std::make_shared<std::string>();
                auto response_headers = std::make_shared<std::string>();
                auto held = std::make_shared<std::atomic<bool>>(false);

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                std::thread holder;
                using namespace std::chrono_literals;
                if(port != 0)
                {
                    std::this_thread::sleep_for(200ms);
                    holder = std::thread{[port_s, held] {
                        try
                        {
                            auto stream = connect("127.0.0.1", port_s);
                            stream.read_timeout(3s);
                            stream << "GET /hold HTTP/1.1" << net::crlf
                                   << "Host: 127.0.0.1:" << port_s << net::crlf
                                   << "Connection: close" << net::crlf
                                   << net::crlf
                                   << net::flush;
                            std::string line;
                            if(stream and std::getline(stream, line))
                                held->store(true);
                        }
                        catch(...) {}
                    }};

                    auto spins = 0;
                    while(not entered->load() and spins < 200)
                    {
                        std::this_thread::sleep_for(10ms);
                        ++spins;
                    }

                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET /other HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Connection: close" << net::crlf
                               << net::crlf
                               << net::flush;
                        std::string line;
                        if(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            const auto space1 = line.find(' ');
                            if(space1 != std::string::npos)
                            {
                                const auto space2 = line.find(' ', space1 + 1);
                                *response_status = space2 == std::string::npos
                                    ? line.substr(space1 + 1)
                                    : line.substr(space1 + 1, space2 - space1 - 1);
                            }
                        }
                        auto line_count = 0;
                        while(line_count < 20 and stream and std::getline(stream, line))
                        {
                            *response_headers += line + "\n";
                            ++line_count;
                            if(line.empty() or line == "\r")
                                break;
                        }
                    }
                    catch(...) {}

                    release->store(true);
                }

                if(holder.joinable())
                    holder.join();
                if(port != 0)
                {
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The second response is 503 and the first handler was the one in flight") = [response_status, response_headers, entered, held] {
                    check_true(entered->load());
                    check_eq(*response_status, "503");
                    check_contains(*response_headers, "Retry-After: 1");
                    check_true(held->load());
                };
            };
        };
    };

    tester::bdd::scenario("slot-exhaustion limits have safe defaults, [net]") = [] {
        tester::bdd::given("A new HTTP server") = [] {
            auto server = std::make_shared<http::server>();

            tester::bdd::then("Request, write, streaming, and WebSocket limits are on; per-client is off") = [server] {
                check_eq(server->request_timeout(), http::default_request_timeout);
                check_eq(server->request_timeout().count(), 60'000);
                check_eq(server->write_timeout(), http::default_write_timeout);
                check_eq(server->write_timeout().count(), 30'000);
                check_eq(server->max_streaming_connections(), std::size_t{64});
                check_eq(server->max_connections_per_client(), std::size_t{0});
                check_eq(server->websocket_limits().ping_interval, net::websocket::default_ping_interval);
                check_eq(server->websocket_limits().frame_timeout, net::websocket::default_frame_timeout);
            };
        };
    };

    // First response status code, or empty when nothing arrived.
    static constexpr auto read_status = [](net::endpointstream& stream) {
        auto line = std::string{};
        if(not stream or not std::getline(stream, line))
            return std::string{};
        if(not line.empty() and line.back() == '\r')
            line.pop_back();
        const auto space1 = line.find(' ');
        if(space1 == std::string::npos)
            return std::string{};
        const auto space2 = line.find(' ', space1 + 1);
        return space2 == std::string::npos
            ? line.substr(space1 + 1)
            : line.substr(space1 + 1, space2 - space1 - 1);
    };

    tester::bdd::scenario("request head trickled inside the idle gap times out with 408, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A 500ms idle gap and a 300ms request timeout") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");
            server->read_timeout(std::chrono::milliseconds{500});
            server->request_timeout(std::chrono::milliseconds{300});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A client sends one header byte every 100ms") = [server] {
                auto response_status = std::make_shared<std::string>();
                auto elapsed_ms = std::make_shared<long long>(0);

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream << "GET / HTTP/1.1" << net::crlf << net::flush;
                        const auto start = std::chrono::steady_clock::now();
                        const auto padding = "X-Pad: "s + std::string(64, 'a');
                        for(const auto c : padding)
                        {
                            stream.put(c);
                            stream.flush();
                            if(stream.wait_for(100ms))
                                break;
                        }
                        stream.read_timeout(2s);
                        *response_status = read_status(stream);
                        *elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start).count();
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The server answers 408 at the request deadline, not the idle gap") = [response_status, elapsed_ms] {
                    check_eq(*response_status, "408");
                    check_true(*elapsed_ms >= 200);
                    check_true(*elapsed_ms < 1500);
                };
            };
        };
    };

    tester::bdd::scenario("per-client connection cap answers 503, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server that allows one connection per client") = [] {
            auto server = std::make_shared<http::server>();
            server->get("/").text("OK");
            server->max_connections_per_client(1);
            server->read_timeout(std::chrono::seconds{5});
            server->timeout(std::chrono::seconds{1});

            tester::bdd::when("A second connection arrives from the same address") = [server] {
                auto second_status = std::make_shared<std::string>();
                auto after_release_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    try
                    {
                        {
                            auto idle = connect("127.0.0.1", port_s);
                            std::this_thread::sleep_for(200ms);

                            auto second = connect("127.0.0.1", port_s);
                            second.read_timeout(2s);
                            *second_status = read_status(second);
                        }
                        std::this_thread::sleep_for(200ms);

                        auto third = connect("127.0.0.1", port_s);
                        third.read_timeout(2s);
                        third << "GET / HTTP/1.1" << net::crlf
                              << "Host: 127.0.0.1:" << port_s << net::crlf
                              << "Connection: close" << net::crlf
                              << net::crlf << net::flush;
                        *after_release_status = read_status(third);
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The second is refused and the slot frees when the first closes") = [second_status, after_release_status] {
                    check_eq(*second_status, "503");
                    check_eq(*after_release_status, "200");
                };
            };
        };
    };

    tester::bdd::scenario("streaming connection cap refuses SSE past the limit with 503, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("A server that allows one streaming connection") = [] {
            auto server = std::make_shared<http::server>();
            server->max_streaming_connections(1);
            server->timeout(std::chrono::seconds{1});
            server->sse("/events").sse([](http::sse::session& session, std::string_view, http::headers&) {
                while(not session.closed() and session.send_comment())
                    std::this_thread::sleep_for(std::chrono::milliseconds{50});
            });
            server->get("/").text("OK");

            tester::bdd::when("A second client opens the stream while the first is live") = [server] {
                auto first_status = std::make_shared<std::string>();
                auto second_status = std::make_shared<std::string>();
                auto plain_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    const auto open = [&port_s](std::string_view path) {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET " << path << " HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << net::crlf << net::flush;
                        return stream;
                    };
                    try
                    {
                        auto first = open("/events");
                        *first_status = read_status(first);
                        auto second = open("/events");
                        *second_status = read_status(second);
                        auto plain = open("/");
                        *plain_status = read_status(plain);
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The first streams, the second gets 503, ordinary requests still work") = [first_status, second_status, plain_status] {
                    check_eq(*first_status, "200");
                    check_eq(*second_status, "503");
                    check_eq(*plain_status, "200");
                };
            };
        };
    };

    tester::bdd::scenario("ws(), sse() and gate() take either handler shape, [net]") = [] {
        tester::bdd::given("Controllers registered with old, new and empty handlers") = [] {
            auto old_style = http::controller{};
            old_style.gate([](auto target, auto&) -> std::optional<http::response_with_headers> {
                     if(target == "/deny"sv)
                         return http::make_error_response(http::status_forbidden, "denied"sv);
                     return std::nullopt;
                 })
                .sse([](http::sse::session&, auto, auto&) {})
                .ws([](auto message) { return net::websocket::text_reply{std::string{message}}; });

            auto new_style = http::controller{};
            new_style.gate([](const http::request& req, http::headers&) -> std::optional<http::response_with_headers> {
                     if(req.peer == "10.0.0.9"sv)
                         return http::make_error_response(http::status_forbidden, "denied"sv);
                     return std::nullopt;
                 })
                .sse([](http::sse::session&, const http::request&, http::headers&) {})
                .ws([](const http::request& req, std::string_view message) {
                    return net::websocket::text_reply{std::format("{} {}", req.target, message)};
                });

            auto empty = http::controller{};
            empty.gate({}).sse({}).ws({});

            tester::bdd::then("Both shapes are stored and empty handlers stay empty") = [old_style, new_style, empty] {
                auto hdr = http::headers{};
                check_true(old_style.gate_handler()(http::request{.target = "/deny"sv}, hdr).has_value());
                check_false(old_style.gate_handler()(http::request{.target = "/ok"sv}, hdr).has_value());
                check_true(new_style.gate_handler()(http::request{.peer = "10.0.0.9"sv}, hdr).has_value());
                check_true(old_style.has_sse() and old_style.has_websocket());
                check_true(new_style.has_sse() and new_style.has_websocket());
                check_false(empty.has_gate() or empty.has_sse() or empty.has_websocket());
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                check_eq(old_style.websocket_handler()("hi"sv).value_or(""s), "hi"s);
                check_eq(new_style.websocket_handler()("hi"sv).value_or(""s), " hi"s);
                check_true(old_style.sse_gate_fn()("/deny"sv, hdr).has_value());
                check_false(static_cast<bool>(empty.sse_handler()));
#pragma clang diagnostic pop
            };
        };
    };

    tester::bdd::scenario("SSE handler and gate receive the request, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An SSE route with a capture group and a request gate") = [] {
            auto server = std::make_shared<http::server>();
            server->timeout(std::chrono::seconds{1});
            server->sse(R"(/topics/(\w+))")
                .gate([](const http::request& req, http::headers&) -> std::optional<http::response_with_headers> {
                    if(req.capture(1) == "closed"sv)
                        return http::make_error_response(http::status_forbidden, "closed"sv);
                    return std::nullopt;
                })
                .sse([](http::sse::session& session, const http::request& req, http::headers&) {
                    session.send_comment(std::format("{} {} {} {}", req.method, req.capture(1), req.query("since"sv).value_or("-"sv), req.peer));
                });

            tester::bdd::when("A client opens an allowed topic and a closed one") = [server] {
                auto comment = std::make_shared<std::string>();
                auto closed_status = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    const auto open = [&port_s](std::string_view target) {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET " << target << " HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << net::crlf << net::flush;
                        return stream;
                    };
                    try
                    {
                        auto allowed = open("/topics/news?since=42");
                        auto line = std::string{};
                        for(auto i = 0; i < 40 and allowed and std::getline(allowed, line); ++i)
                        {
                            if(line.starts_with(": "))
                            {
                                *comment = line.substr(2);
                                break;
                            }
                        }
                        auto closed = open("/topics/closed");
                        *closed_status = read_status(closed);
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The handler sees method, capture, query and peer; the gate rejects by capture") = [comment, closed_status] {
                    check_eq(*comment, "GET news 42 127.0.0.1"s);
                    check_eq(*closed_status, "403");
                };
            };
        };
    };

    tester::bdd::scenario("SSE origin_gate denial writes one problem Content-Type, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An SSE route gated by origin_gate") = [] {
            auto server = std::make_shared<http::server>();
            server->timeout(std::chrono::seconds{1});
            server->sse("/events")
                .gate(http::middleware::origin_gate({"http://localhost:*"s}))
                .sse([](http::sse::session&, const http::request&, http::headers&) {});

            tester::bdd::when("A client opens the stream with a foreign Origin") = [server] {
                auto status = std::make_shared<std::string>();
                auto headers_raw = std::make_shared<std::string>();
                auto body = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET /events HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << "Origin: https://evil.example" << net::crlf
                               << net::crlf << net::flush;
                        *status = read_status(stream);
                        auto line = std::string{};
                        while(stream and std::getline(stream, line))
                        {
                            if(not line.empty() and line.back() == '\r')
                                line.pop_back();
                            if(line.empty())
                                break;
                            *headers_raw += line;
                            *headers_raw += '\n';
                        }
                        while(stream and std::getline(stream, line))
                        {
                            *body += line;
                            *body += '\n';
                        }
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The denial is problem details with a single Content-Type") = [status, headers_raw, body] {
                    check_eq(*status, "403");
                    check_contains(*headers_raw, "Content-Type: application/problem+json");
                    check_false(headers_raw->contains("Content-Type: text/plain"sv));
                    auto content_type_lines = 0;
                    for(const auto line : std::string_view{*headers_raw} | std::views::split('\n'))
                    {
                        if(std::string_view{line}.starts_with("Content-Type:"))
                            ++content_type_lines;
                    }
                    check_eq(content_type_lines, 1);
                    check_contains(*body, R"("type":"forbidden")");
                    check_contains(*body, R"("detail":"Invalid Origin header")");
                };
            };
        };
    };

    tester::bdd::scenario("SSE gate denial with CR in Content-Type is 500, [net]") = [] {
        if(not network_tests_enabled()) return;

        tester::bdd::given("An SSE gate that puts CR into Content-Type") = [] {
            auto server = std::make_shared<http::server>();
            server->timeout(std::chrono::seconds{1});
            server->sse("/events")
                .gate([](const http::request&, http::headers&) {
                    http::headers h;
                    h.set("content-type"sv, "text/plain\r\nX-Injected: yes"sv);
                    return std::optional{http::make_response(http::status_forbidden, "denied"s, std::make_optional(std::move(h)))};
                })
                .sse([](http::sse::session&, const http::request&, http::headers&) {});

            tester::bdd::when("A client opens the stream") = [server] {
                auto headers_raw = std::make_shared<std::string>();

                auto [server_thread, port, _http_listen_gate] = listen_ephemeral(server);
                const auto port_s = std::to_string(port);

                using namespace std::chrono_literals;
                if(port != 0)
                {
                    try
                    {
                        auto stream = connect("127.0.0.1", port_s);
                        stream.read_timeout(2s);
                        stream << "GET /events HTTP/1.1" << net::crlf
                               << "Host: 127.0.0.1:" << port_s << net::crlf
                               << net::crlf << net::flush;
                        auto line = std::string{};
                        auto line_count = 0;
                        while(line_count < 40 and stream and std::getline(stream, line))
                        {
                            *headers_raw += line + "\n";
                            ++line_count;
                            if(line.empty() or line == "\r")
                                break;
                        }
                    }
                    catch(...) {}
                    server->stop();
                }
                if(server_thread.joinable())
                    server_thread.join();

                tester::bdd::then("The denial is a stock 500 and the injected line is absent") = [headers_raw] {
                    check_contains(*headers_raw, "500");
                    check_false(headers_raw->contains("X-Injected"sv));
                    check_contains(*headers_raw, "Content-Type: text/plain; charset=utf-8");
                };
            };
        };
    };

    return true;
}

const auto _ = register_server_tests();
