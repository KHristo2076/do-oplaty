#include "yookassa.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <curl/curl.h>
#include <json-c/json_tokener.h>
#include <json-c/json_util.h>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace booking {
namespace {
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
constexpr std::size_t byte_limit = 1024 * 1024;
constexpr auto protocol = "2025-03-26";

[[noreturn]] void fail() { throw std::runtime_error("Unexpected payment service response"); }

bool printable(std::string_view s) {
    return !s.empty() && s.size() <= 4096 &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= 0x21 && c <= 0x7e; });
}

Json parse(std::string_view text) {
    if (text.empty() || text.size() > byte_limit)
        fail();
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new(),
                                                                       json_tokener_free);
    if (!parser)
        throw std::bad_alloc();
    json_tokener_set_flags(parser.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    Json json(json_tokener_parse_ex(parser.get(), text.data(), static_cast<int>(text.size())),
              json_object_put);
    if (json_tokener_get_error(parser.get()) != json_tokener_success ||
        json_tokener_get_parse_end(parser.get()) != text.size() ||
        !json_object_is_type(json.get(), json_type_object))
        fail();
    return json;
}

json_object* field(json_object* node, const char* key) { return json_object_object_get(node, key); }

std::string str(json_object* node, const char* key) {
    auto* value = field(node, key);
    if (!json_object_is_type(value, json_type_string))
        fail();
    return {json_object_get_string(value),
            static_cast<std::size_t>(json_object_get_string_len(value))};
}

std::string quote(const std::string& s) {
    Json value(json_object_new_string_len(s.data(), static_cast<int>(s.size())), json_object_put);
    if (!value)
        throw std::bad_alloc();
    return json_object_to_json_string_ext(value.get(), JSON_C_TO_STRING_PLAIN);
}

std::string shape(json_object* node) {
    if (!json_object_is_type(node, json_type_object))
        return json_type_to_name(json_object_get_type(node));
    std::string summary = "{";
    constexpr const char* known[] = {"content",
                                     "structuredContent",
                                     "isError",
                                     "id",
                                     "amount",
                                     "currency",
                                     "value",
                                     "status",
                                     "confirmation_url",
                                     "error",
                                     "code",
                                     "message",
                                     "created_at",
                                     "recipient",
                                     "type",
                                     "text"};
    int recognized = 0;
    for (const auto* key : known) {
        json_object* member = nullptr;
        if (json_object_object_get_ex(node, key, &member)) {
            if (recognized++)
                summary += ',';
            summary += std::string(key) + ":" + json_type_to_name(json_object_get_type(member));
        }
    }
    if (json_object_object_length(node) > recognized)
        summary += ",other";
    return summary + "}";
}

// Maps provider errors to a closed set of categories. Diagnostic output can contain
// only known categories, message structure and HTTP status; free-form text stays private.
[[noreturn]] void tool_error(json_object* result) {
    std::string message;
    auto* items = field(result, "content");
    if (json_object_is_type(items, json_type_array) && json_object_array_length(items) > 0) {
        auto* text = field(json_object_array_get_idx(items, 0), "text");
        if (json_object_is_type(text, json_type_string))
            message = json_object_get_string(text);
    }
    std::transform(message.begin(), message.end(), message.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    constexpr const char* codes[] = {"not_found",         "bad_request",
                                     "access_denied",     "internal_error",
                                     "too_many_requests", "invalid_credentials",
                                     "invalid_request",   "invalid_grant",
                                     "unauthorized",      "forbidden",
                                     "permission_denied", "rate_limit",
                                     "invalid_shop",      "internal_server_error",
                                     "invalid_value",     "unsupported_operation",
                                     "invalid_parameter", "receipt",
                                     "gateway",           "timeout"};
    const char* category = "unclassified";
    for (auto* code : codes) {
        if (message.find(code) != std::string::npos) {
            category = code;
            break;
        }
    }
    std::fprintf(stderr, "mcp_failure stage=tool category=%s shape=%s\n", category,
                 shape(result).c_str());
    throw std::runtime_error("Payment tool returned an error");
}

bool matches(json_object* node, int id) {
    auto* value = field(node, "id");
    return json_object_is_type(value, json_type_int) && json_object_get_int64(value) == id;
}

Json sse_event(std::string_view event, int id) {
    std::string data;
    while (!event.empty()) {
        const auto nl = event.find('\n');
        auto line = event.substr(0, nl);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (line.starts_with("data:")) {
            line.remove_prefix(5);
            if (line.starts_with(' '))
                line.remove_prefix(1);
            if (!data.empty())
                data += '\n';
            data += line;
        }
        if (nl == std::string_view::npos)
            break;
        event.remove_prefix(nl + 1);
    }
    if (!data.empty()) {
        auto message = parse(data);
        if (matches(message.get(), id))
            return message;
    }
    return {nullptr, json_object_put};
}

// Consumes complete events, keeping a trailing partial event buffered. Returns immediately on
// the matching RPC id so a server can leave the SSE stream open after delivering the result.
Json consume_events(std::string& buffer, int id, std::size_t& from) {
    for (;;) {
        auto end = buffer.find("\n\n", from);
        auto cr_end = buffer.find("\r\n\r\n", from);
        if (end == std::string::npos && cr_end == std::string::npos) {
            from = buffer.size() > 3 ? buffer.size() - 3 : 0;
            return {nullptr, json_object_put};
        }
        bool crlf = cr_end < end;
        auto pos = crlf ? cr_end : end;
        auto json = sse_event(std::string_view(buffer).substr(0, pos), id);
        buffer.erase(0, pos + (crlf ? 4 : 2));
        from = 0;
        if (json)
            return json;
    }
}

bool media(std::string_view actual, std::string_view expected) {
    const auto semi = actual.find(';');
    return actual.substr(0, semi) == expected;
}

struct Transfer {
    int id;
    McpReply reply{0, {}, {}, {}};
    std::size_t received = 0, from = 0;
    bool complete = false;
};

size_t receive(char* bytes, size_t size, size_t count, void* opaque) noexcept {
    auto& t = *static_cast<Transfer*>(opaque);
    const auto len = size * count;
    try {
        if (len > byte_limit - t.received)
            return 0;
        t.received += len;
        t.reply.body.append(bytes, len);
        if (t.id && media(t.reply.content_type, "text/event-stream")) {
            if (auto result = consume_events(t.reply.body, t.id, t.from)) {
                t.reply.body = json_object_to_json_string(result.get());
                t.reply.content_type = "application/json";
                t.complete = true;
                return 0;
            }
        }
        return len;
    } catch (...) {
        return 0;
    }
}

size_t headers(char* bytes, size_t size, size_t count, void* opaque) noexcept {
    auto& reply = static_cast<Transfer*>(opaque)->reply;
    const auto len = size * count;
    try {
        std::string_view line(bytes, len);
        const auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string name(line.substr(0, colon));
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
                return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
            });
            line.remove_prefix(colon + 1);
            auto first = line.find_first_not_of(" \t\r\n");
            if (first != std::string_view::npos) {
                line = line.substr(first, line.find_last_not_of(" \t\r\n") - first + 1);
                if (name == "mcp-session-id") {
                    if (!printable(line))
                        return 0;
                    reply.session_id = line;
                }
                if (name == "content-type")
                    reply.content_type = line;
            }
        }
        return len;
    } catch (...) {
        return 0;
    }
}

McpPost curl_transport(std::string token) {
    if (!printable(token))
        throw std::invalid_argument("Invalid shop token");
    return [token = std::move(token)](const std::string& body, const std::string& session,
                                      const std::string& version, int id, long timeout) {
        static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                                 curl_easy_cleanup);
        if (initialized != CURLE_OK || !curl)
            fail();
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(nullptr,
                                                                         curl_slist_free_all);
        auto add = [&](const std::string& entry) {
            auto* next = curl_slist_append(list.get(), entry.c_str());
            if (!next)
                throw std::bad_alloc();
            list.release();
            list.reset(next);
        };
        add("Authorization: Bearer " + token);
        add("Content-Type: application/json");
        add("Accept: application/json, text/event-stream");
        if (!version.empty())
            add("MCP-Protocol-Version: " + version);
        if (!session.empty())
            add("Mcp-Session-Id: " + session);
        Transfer transfer{id};
        auto set = [&](CURLoption opt, auto value) {
            if (curl_easy_setopt(curl.get(), opt, value) != CURLE_OK)
                fail();
        };
        set(CURLOPT_URL, "https://mcp.yookassa.ru");
        set(CURLOPT_FOLLOWLOCATION, 0L);
        set(CURLOPT_SSL_VERIFYPEER, 1L);
        set(CURLOPT_SSL_VERIFYHOST, 2L);
        set(CURLOPT_NOSIGNAL, 1L);
        set(CURLOPT_CONNECTTIMEOUT_MS, 2000L);
        set(CURLOPT_TIMEOUT_MS, timeout);
        set(CURLOPT_HTTPHEADER, list.get());
        set(CURLOPT_POSTFIELDS, body.c_str());
        set(CURLOPT_WRITEFUNCTION, &receive);
        set(CURLOPT_WRITEDATA, &transfer);
        set(CURLOPT_HEADERFUNCTION, &headers);
        set(CURLOPT_HEADERDATA, &transfer);
        set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
        if (id == 3) {
            auto request = parse(body);
            const auto name = str(field(request.get(), "params"), "name");
            if (name == "create_payment" || name == "get_payment")
                std::fprintf(stderr, "mcp_send operation=%s\n", name.c_str());
        }
        auto rc = curl_easy_perform(curl.get());
        if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && transfer.complete)) {
            std::fprintf(stderr, "mcp_failure stage=transport curl_code=%d\n",
                         static_cast<int>(rc));
            throw std::runtime_error("Payment service connection failed");
        }
        if (curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &transfer.reply.http_status) !=
            CURLE_OK)
            fail();
        return std::move(transfer.reply);
    };
}

struct Session {
    const McpPost& post;
    std::string id, version;
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);

    Json rpc(int request_id, const std::string& method, const std::string& params) {
        const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        if (time <= 0)
            fail();
        std::string body = R"({"jsonrpc":"2.0","method":)" + quote(method);
        if (request_id)
            body += ",\"id\":" + std::to_string(request_id);
        if (!params.empty())
            body += ",\"params\":" + params;
        auto reply = post(body + '}', id, version, request_id, static_cast<long>(time));
        if (reply.http_status < 200 || reply.http_status >= 300) {
            std::fprintf(stderr, "mcp_failure stage=http status=%ld\n", reply.http_status);
            throw std::runtime_error("Payment service rejected HTTP request");
        }
        if (reply.body.size() > byte_limit)
            fail();
        if (request_id == 1 && !reply.session_id.empty()) {
            if (!printable(reply.session_id))
                fail();
            id = std::move(reply.session_id);
        }
        if (!request_id)
            return {nullptr, json_object_put};
        Json message(nullptr, json_object_put);
        if (media(reply.content_type, "application/json"))
            message = parse(reply.body);
        else if (media(reply.content_type, "text/event-stream")) {
            std::size_t from = 0;
            message = consume_events(reply.body, request_id, from);
        }
        if (message && field(message.get(), "error")) {
            auto* code = field(field(message.get(), "error"), "code");
            int numeric = json_object_is_type(code, json_type_int) ? json_object_get_int(code) : 0;
            std::fprintf(stderr, "mcp_failure stage=rpc code=%d\n",
                         numeric >= -32768 && numeric <= -32000 ? numeric : 0);
            throw std::runtime_error("Payment service returned a protocol error");
        }
        if (!message || !matches(message.get(), request_id) ||
            str(message.get(), "jsonrpc") != "2.0" ||
            !json_object_is_type(field(message.get(), "result"), json_type_object))
            fail();
        return {json_object_get(field(message.get(), "result")), json_object_put};
    }

    // Creates the session using the protocol verified with the shop. Tool discovery must
    // finish before any operation; empty or incompatible tool sets leave the shop unavailable.
    void start() {
        auto hello = rpc(
            1, "initialize",
            R"({"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"do-oplaty","version":"1"}})");
        version = str(hello.get(), "protocolVersion");
        if (version != protocol)
            fail();
        rpc(0, "notifications/initialized", "");
        auto catalog = rpc(2, "tools/list", "{}");
        auto* tools = field(catalog.get(), "tools");
        if (!json_object_is_type(tools, json_type_array))
            fail();
        bool create = false, get = false;
        for (std::size_t i = 0; i < json_object_array_length(tools); ++i) {
            auto* tool = json_object_array_get_idx(tools, i);
            const auto name = str(tool, "name");
            auto* properties = field(field(tool, "inputSchema"), "properties");
            if (name == "create_payment")
                create = field(properties, "amount") != nullptr;
            if (name == "get_payment")
                get = field(properties, "id") != nullptr;
        }
        if (!create || !get)
            throw std::runtime_error("Required payment tools are unavailable");
    }
};

long long money(std::string_view value) {
    auto dot = value.find('.');
    if (dot == 0 || dot == value.npos || value.size() - dot != 3)
        fail();
    long long whole = 0;
    auto [end, error] = std::from_chars(value.data(), value.data() + dot, whole);
    if (error != std::errc{} || end != value.data() + dot || value[0] == '-' ||
        value[dot + 1] < '0' || value[dot + 1] > '9' || value[dot + 2] < '0' ||
        value[dot + 2] > '9')
        fail();
    const int part = (value[dot + 1] - '0') * 10 + (value[dot + 2] - '0');
    if (whole > (std::numeric_limits<long long>::max() - part) / 100)
        fail();
    return whole * 100 + part;
}

// A valid response ID from the expected shop can be checked again if other fields
// are incomplete. Such a creation returns only the ID and cannot expose a checkout link.
Payment payment(const McpPost& post, const std::string& shop, const char* tool,
                const std::string& args) {
    Session session{post, {}, {}};
    session.start();
    session.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    auto result =
        session.rpc(3, "tools/call", "{\"name\":" + quote(tool) + ",\"arguments\":" + args + "}");
    if (auto* error = field(result.get(), "isError"); error && json_object_get_boolean(error))
        tool_error(result.get());
    auto* entry = field(result.get(), "structuredContent");
    Json decoded(nullptr, json_object_put);
    std::string trusted_id;
    try {
        if (!entry) {
            auto* content = field(result.get(), "content");
            if (!json_object_is_type(content, json_type_array) ||
                json_object_array_length(content) != 1)
                fail();
            auto* first = json_object_array_get_idx(content, 0);
            if (str(first, "type") != "text")
                fail();
            decoded = parse(str(first, "text"));
            entry = decoded.get();
        }
        if (auto* recipient = field(entry, "recipient");
            recipient && str(recipient, "account_id") != shop)
            throw std::runtime_error("Payment shop mismatch");
        const auto id = str(entry, "id");
        if (!printable(id))
            fail();
        trusted_id = id;
        auto* amount = field(entry, "amount");
        Payment p{
            id,  {}, str(entry, "status"), money(str(amount, "value")), str(amount, "currency"),
            shop};
        if (!printable(p.currency) || !printable(p.status))
            fail();
        if (field(entry, "confirmation_url")) {
            p.confirmation_url = str(entry, "confirmation_url");
            if (!printable(p.confirmation_url) || !p.confirmation_url.starts_with("https://") ||
                p.confirmation_url.size() <= 8)
                fail();
        }
        return p;
    } catch (const std::runtime_error&) {
        std::fprintf(stderr, "mcp_failure stage=payment_shape result=%s payment=%s amount=%s\n",
                     shape(result.get()).c_str(), shape(entry).c_str(),
                     shape(field(entry, "amount")).c_str());
        if (std::string_view(tool) == "create_payment" && !trusted_id.empty())
            return {trusted_id, {}, {}, 0, {}, shop};
        throw;
    }
}
} // namespace

YooKassa::YooKassa(std::string token, std::string shop_id)
    : YooKassa(curl_transport(std::move(token)), std::move(shop_id)) {}

YooKassa::YooKassa(McpPost transport, std::string shop_id)
    : post_(std::move(transport)), shop_id_(std::move(shop_id)) {
    if (!post_ || !printable(shop_id_))
        throw std::invalid_argument("Invalid payment shop");
}

void YooKassa::probe() const {
    Session session{post_, {}, {}};
    session.start();
}

Payment YooKassa::create(long long total_kopecks, const std::string& description) const {
    if (total_kopecks <= 0)
        throw std::invalid_argument("Invalid payment amount");
    auto part = total_kopecks % 100;
    auto amount =
        std::to_string(total_kopecks / 100) + (part < 10 ? ".0" : ".") + std::to_string(part);
    std::string args = "{\"amount\":{\"currency\":\"RUB\",\"value\":" + quote(amount) + "}";
    if (!description.empty()) {
        if (description.size() > 512 ||
            std::count_if(description.begin(), description.end(),
                          [](unsigned char c) { return (c & 0xc0) != 0x80; }) > 128 ||
            std::any_of(description.begin(), description.end(),
                        [](unsigned char c) { return c < 32 || c == 127; }))
            throw std::invalid_argument("Invalid payment description");
        args += ",\"description\":" + quote(description);
    }
    return payment(post_, shop_id_, "create_payment", args + "}");
}

Payment YooKassa::get(const std::string& id) const {
    if (!printable(id))
        throw std::invalid_argument("Invalid payment ID");
    return payment(post_, shop_id_, "get_payment", "{\"id\":" + quote(id) + "}");
}
} // namespace booking
