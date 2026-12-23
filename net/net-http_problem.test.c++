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
using tester::assertions::check_eq;
using tester::assertions::check_true;
using tester::assertions::check_false;
using tester::assertions::check_contains;
}

auto register_http_problem_tests()
{
    tester::bdd::scenario("problem_details writes RFC 9457 JSON and application/problem+json, [net]") = [] {
        auto problem = http::problem_details{
            .type = "https://example.test/problems/demo"s,
            .title = "Unprocessable Entity"s,
            .status = http::status_unprocessable_entity,
            .detail = "2026-05-01 is not a business day"s,
        };
        problem.add_extension("next"s, "2026-05-04"s);

        const http::response_with_headers response = problem;
        const auto [status, body, headers] = response;
        check_eq(status, http::status_unprocessable_entity);
        check_true(headers.has_value());
        check_eq(std::string{headers->try_get("content-type"sv).value_or(""sv)}, "application/problem+json"s);
        check_eq(body, R"({"type":"https://example.test/problems/demo","title":"Unprocessable Entity","status":422,"detail":"2026-05-01 is not a business day","next":"2026-05-04"})"s);
        check_contains(body, R"("status":422)");
        check_false(body.contains(R"("status":"422")"));
    };

    tester::bdd::scenario("problem_details keeps optional instance, extra headers, and JSON extensions, [net]") = [] {
        auto extra = http::headers{};
        extra.set("www-authenticate"sv, "Basic realm=\"API\""sv);
        extra.set("retry-after"sv, "30"sv);
        extra.set("location"sv, "/orders/7"sv);

        auto problem = http::problem_details{
            .type = "about:blank"s,
            .title = "Conflict"s,
            .status = http::status_conflict,
            .detail = "the record already exists"s,
            .instance = "/orders/7"s,
            .extra_headers = extra,
        };
        problem.add_extension_json("balance"s, "12"s);
        problem.add_extension_json("type"s, R"("ignored")"s);

        const http::response_with_headers response = problem;
        const auto [status, body, headers] = response;
        check_eq(status, http::status_conflict);
        check_true(headers.has_value());
        check_eq(std::string{headers->try_get("content-type"sv).value_or(""sv)}, std::string{http::problem_content_type});
        check_eq(std::string{headers->try_get("www-authenticate"sv).value_or(""sv)}, "Basic realm=\"API\""s);
        check_eq(std::string{headers->try_get("retry-after"sv).value_or(""sv)}, "30"s);
        check_eq(std::string{headers->try_get("location"sv).value_or(""sv)}, "/orders/7"s);
        check_eq(body, R"({"type":"about:blank","title":"Conflict","status":409,"detail":"the record already exists","instance":"/orders/7","balance":12})"s);
    };

    tester::bdd::scenario("problem_details defaults type and title, and escapes JSON strings, [net]") = [] {
        const auto problem = http::problem_details{
            .status = http::status_bad_request,
            .detail = "say \"hi\"\n"s,
        };
        const http::response_with_headers response = problem;
        const auto [status, body, headers] = response;
        check_eq(status, http::status_bad_request);
        check_true(headers.has_value());
        check_eq(std::string{headers->try_get("content-type"sv).value_or(""sv)}, "application/problem+json"s);
        check_eq(body, R"({"type":"about:blank","title":"Bad Request","status":400,"detail":"say \"hi\"\n"})"s);
    };

    tester::bdd::scenario("make_error_response still writes error and message, [net]") = [] {
        const auto [status, body, headers] = http::make_error_response(
            http::status_unauthorized, "Unauthorized"sv, "Authentication required"sv);
        check_eq(status, http::status_unauthorized);
        check_eq(body, R"({"error":"Unauthorized","message":"Authentication required"})"s);
        check_false(headers.has_value());
    };

    return true;
}

const auto _ = register_http_problem_tests();
