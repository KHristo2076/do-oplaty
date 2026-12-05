#include "yookassa.hpp"
#include <arpa/inet.h>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {
using booking::McpReply;
using booking::YooKassa;
void check(bool condition) {
    if (!condition)
        throw std::logic_error("Unexpected MCP client behavior");
}

template <class F> void rejected(F&& fn) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return;
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::logic_error("MCP client accepted an invalid response");
}

struct ScopedEnv {
    const char* name;
    std::optional<std::string> previous;
    ScopedEnv(const char* key, const std::string& value) : name(key) {
        if (const char* original = std::getenv(key))
            previous = original;
        check(setenv(name, value.c_str(), 1) == 0);
    }
    ~ScopedEnv() {
        if (previous)
            setenv(name, previous->c_str(), 1);
        else
            unsetenv(name);
    }
};

void transport_refusal() {
    struct Socket {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        ~Socket() {
            if (fd >= 0)
                close(fd);
        }
    } bound;
    check(bound.fd >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(address);
    check(bind(bound.fd, reinterpret_cast<const sockaddr*>(&address), len) == 0);
    check(getsockname(bound.fd, reinterpret_cast<sockaddr*>(&address), &len) == 0);
    // The bound, non-listening loopback socket deterministically refuses the proxy connection.
    ScopedEnv proxy("https_proxy", "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)));
    ScopedEnv bypass("no_proxy", ""), bypass_upper("NO_PROXY", "");
    try {
        YooKassa("synthetic-test-token", "local").probe();
    } catch (const std::runtime_error& e) {
        check(std::string(e.what()) == "Payment service connection failed");
        return;
    }
    check(false);
}

McpReply rpc(int id, const std::string& result) {
    return {200,
            "application/json; charset=utf-8",
            "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"result\":" + result + "}",
            {}};
}

const std::string transfer =
    R"({"id":"reference","status":"pending","amount":{"value":"6000.05","currency":"RUB"},"confirmation_url":"https://example.invalid/demo"})";
struct Shop {
    McpReply hello = rpc(1, R"({"protocolVersion":"2025-03-26"})");
    McpReply tools = rpc(
        2,
        R"({"tools":[{"name":"create_payment","inputSchema":{"properties":{"amount":{}}}},{"name":"get_payment","inputSchema":{"properties":{"id":{}}}}]})");
    McpReply reply = rpc(3, "{\"structuredContent\":" + transfer + "}");
    std::vector<std::string> operations;
    std::vector<int> sequence;
    YooKassa connect() {
        return YooKassa(
            [this](const std::string& body, const std::string& session, const std::string& version,
                   int id, long timeout) {
                check(timeout > 0 && timeout <= 12000);
                sequence.push_back(id);
                if (id == 1) {
                    check(session.empty() && version.empty() &&
                          body.find("initialize") != body.npos);
                    return hello;
                }
                check(version == "2025-03-26" && session == hello.session_id);
                if (!id) {
                    check(body.find("notifications") != body.npos &&
                          body.find("\"id\"") == body.npos);
                    return McpReply{202, {}, {}, {}};
                }
                if (id == 2)
                    return tools;
                check(id == 3 && body.find("arguments") != body.npos);
                operations.push_back(body);
                return reply;
            },
            "shop");
    }
};
} // namespace

void test_yookassa() {
    transport_refusal();
    Shop shop;
    shop.hello.session_id = "opaque-session";
    auto client = shop.connect();
    client.probe();
    check(shop.sequence == std::vector<int>{1, 0, 2} && shop.operations.empty());
    auto created = client.create(600005, "Запись, заказ № 7");
    check(created.id == "reference" && created.confirmation_url == "https://example.invalid/demo" &&
          created.status == "pending" && created.shop_id == "shop" && created.currency == "RUB" &&
          created.amount_kopecks == 600005);
    check(shop.operations.size() == 1 &&
          shop.operations[0].find("create_payment") != std::string::npos &&
          shop.operations[0].find("\"value\":\"6000.05\"") != std::string::npos &&
          shop.operations[0].find("\"currency\":\"RUB\"") != std::string::npos);
    shop.reply = rpc(
        3,
        R"({"content":[{"type":"text","text":"{\"id\":\"reference\",\"status\":\"succeeded\",\"amount\":{\"value\":\"6000.05\",\"currency\":\"RUB\"}}"}]})");
    const auto paid = client.get("reference");
    check(paid.status == "succeeded" && paid.confirmation_url.empty() &&
          paid.amount_kopecks == 600005);
    check(shop.operations.size() == 2 &&
          shop.operations[1].find("get_payment") != std::string::npos &&
          shop.operations[1].find("\"id\":\"reference\"") != std::string::npos);
    const auto json = rpc(3, "{\"structuredContent\":" + transfer + "}").body;
    shop.reply = {200,
                  "text/event-stream",
                  ": keepalive\r\n\r\ndata: {\"jsonrpc\":\"2.0\",\"id\":4}\n\n"
                  "event: message\r\ndata: " +
                      json.substr(0, 1) + "\r\ndata:" + json.substr(1) + "\r\n\r\n",
                  {}};
    check(client.get("reference").id == "reference");
    shop.reply.body = "data: " + json;
    rejected([&] { client.get("reference"); });
    for (const auto& bad : std::vector<McpReply>{
             {200, "text/plain", json, {}},
             {503, "application/json", json, {}},
             {200, "application/json", json + "junk", {}},
             {200, "application/json", "", {}},
             {200, "application/json", std::string(1024 * 1024 + 1, ' '), {}},
             rpc(4, "{}"),
             {200, "application/json", R"({"jsonrpc":"2.0","id":3,"error":{"code":-1}})", {}},
             rpc(3, R"({"isError":true})"),
             rpc(3, R"({"isError":true,"content":[{"type":"text","text":"not_found"}]})"),
             rpc(3, R"({"content":[]})"),
             rpc(3, R"({"content":[{"type":"image"}]})"),
             rpc(3, R"({"content":[{"type":"text","text":"no"}]})"),
             rpc(3, R"({"structuredContent":{"id":5}})")}) {
        shop.reply = bad;
        const auto attempts = shop.operations.size();
        rejected([&] { client.create(5011); });
        check(shop.operations.size() == attempts + 1);
    }
    const auto substitute = [&](const std::string& before, const std::string& after) {
        auto payload = transfer;
        payload.replace(payload.find(before), before.size(), after);
        shop.reply = rpc(3, "{\"structuredContent\":" + payload + "}");
    };
    check(shop.operations.front().find("Запись, заказ № 7") != std::string::npos);
    rejected([&] { client.create(100, std::string(129, 'x')); });
    rejected([&] { client.create(100, "bad\ntext"); });
    shop.reply = rpc(3, R"({"structuredContent":{"id":"reference","amount":{}}})");
    const auto incomplete = client.create(600005);
    check(incomplete.id == "reference" && incomplete.confirmation_url.empty() &&
          incomplete.status.empty() && incomplete.shop_id == "shop");
    for (auto v : {"-1.00", ".05", "92233720368547758.08", "0e9.00", "0.0x", "10", "1.009"}) {
        substitute("6000.05", v);
        rejected([&] { client.get("reference"); });
    }
    substitute("6000.05", "92233720368547758.07");
    check(client.get("reference").amount_kopecks == std::numeric_limits<long long>::max());
    substitute("https://", "http://");
    rejected([&] { client.get("reference"); });
    substitute("reference", "");
    rejected([&] { client.get("reference"); });
    substitute("\"status\"", R"("recipient":{"account_id":"wrong"},"status")");
    rejected([&] { client.get("reference"); });
    rejected([&] { client.create(600005); });
    rejected([&] { client.create(0); });
    rejected([&] { client.get("id\r\n"); });
    rejected([&] { YooKassa bad("token\nheader", "shop"); });
    rejected([&] { YooKassa bad("token", ""); });
    shop.tools = rpc(2, R"({"tools":[]})");
    auto calls = shop.operations.size();
    rejected([&] { client.create(10); });
    shop.tools = rpc(2, R"({})");
    rejected([&] { client.probe(); });
    shop.hello = rpc(1, R"({"protocolVersion":"other"})");
    rejected([&] { client.probe(); });
    shop.hello.session_id = "bad\r\nheader";
    rejected([&] { client.probe(); });
    check(shop.operations.size() == calls);
}
