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
// A configured HTTPS origin isolates demo sessions. Metered searches consume their
// allowance before dispatch; an existing quote bypasses search entirely.
void configure_web(httplib::Server& server, std::string shop,
                   std::function<Payment(long long amount_kopecks, long long order_id)> create,
                   std::function<Payment(const std::string&)> get, std::string public_origin = {},
                   Interpret interpret = {}, StudioSettings studio = {},
                   bool limited_interpret = false);
} // namespace booking
