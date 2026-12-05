#pragma once

#include "orders.hpp"
#include "search.hpp"

namespace httplib {
class Server;
}

namespace booking {
struct StudioSettings {
    std::string id = "krug";
    long long session_id = 891001;
    std::string name = "Студия Круг";
};

// Routes bind a browser owner to one quote. POST actions require that owner, the
// rendered order and a same-origin form token before calling a payment operation.
// A configured HTTPS origin gives each browser an independent demonstration session.
void configure_web(httplib::Server& server, std::string shop,
                   std::function<Payment(long long amount_kopecks, long long order_id)> create,
                   std::function<Payment(const std::string&)> get, std::string public_origin = {},
                   Interpret interpret = {}, StudioSettings studio = {});
} // namespace booking
