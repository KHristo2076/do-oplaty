#include "search_gateway.hpp"
#include "web.hpp"
#include "yookassa.hpp"

#include <charconv>
#include <cstdlib>
#include <httplib.h>
#include <iostream>
#include <string_view>

namespace {
std::string setting(const char* name) {
    const auto* value = std::getenv(name);
    return value ? value : "";
}
} // namespace

int main() {
    const char* token = std::getenv("YOOKASSA_MCP_TOKEN");
    const char* shop = std::getenv("YOOKASSA_SHOP_ID");
    if (!token || !*token || !shop || !*shop) {
        std::cerr << "Set YOOKASSA_MCP_TOKEN and YOOKASSA_SHOP_ID for the test store.\n";
        return 1;
    }
    int port = 8090;
    if (const char* setting = std::getenv("DO_OPLATY_PORT")) {
        const std::string_view value(setting);
        auto [end, error] = std::from_chars(value.begin(), value.end(), port);
        if (error != std::errc{} || end != value.end() || port < 1 || port > 65535) {
            std::cerr << "Invalid DO_OPLATY_PORT.\n";
            return 1;
        }
    }
    booking::StudioSettings studio;
    if (const char* id = std::getenv("DO_OPLATY_STUDIO"))
        studio.id = id;
    if (const char* name = std::getenv("DO_OPLATY_STUDIO_NAME"))
        studio.name = name;
    if (const char* setting = std::getenv("DO_OPLATY_SESSION_ID")) {
        const std::string_view value(setting);
        const auto [end, error] = std::from_chars(value.begin(), value.end(), studio.session_id);
        if (error != std::errc{} || end != value.end() || studio.session_id <= 0) {
            std::cerr << "Invalid DO_OPLATY_SESSION_ID.\n";
            return 1;
        }
    }
    const char* public_origin = std::getenv("DO_OPLATY_PUBLIC_ORIGIN");
    try {
        auto endpoint = setting("DO_OPLATY_SEARCH_ENDPOINT");
        auto model = setting("DO_OPLATY_SEARCH_MODEL");
        auto key = setting("DO_OPLATY_SEARCH_KEY");
        const bool external_search = !endpoint.empty() || !model.empty() || !key.empty();
        booking::Interpret interpret = booking::interpret_local;
        if (external_search)
            interpret =
                booking::make_search_gateway(std::move(endpoint), std::move(model), std::move(key));
        booking::YooKassa provider(token, shop);
        httplib::Server server;
        booking::configure_web(
            server, shop,
            [&](long long total, long long id) {
                return provider.create(total, "Запись, заказ № " + std::to_string(id));
            },
            [&](const std::string& id) { return provider.get(id); },
            public_origin ? public_origin : "", std::move(interpret), std::move(studio),
            external_search);
        if (server.listen("127.0.0.1", port))
            return 0;
    } catch (const std::invalid_argument&) {
        std::cerr << "Invalid service configuration. Check the studio, public HTTPS origin, "
                     "test store and search settings.\n";
        return 1;
    } catch (const std::exception&) {
    }
    std::cerr << "Could not start the local web application.\n";
    return 1;
}
