#pragma once

#include "orders.hpp"

namespace httplib {
class Server;
}

namespace booking {
inline constexpr long long web_session_id = 891001;
inline constexpr char web_studio[] = "krug";

// Routes bind a browser owner to one quote. POST actions require that owner, the
// rendered order and a same-origin form token before calling a payment operation.
// A configured HTTPS origin gives each browser an independent demonstration session.
void configure_web(httplib::Server& server, std::string shop,
                   std::function<Payment(long long amount_kopecks, long long order_id)> create,
                   std::function<Payment(const std::string&)> get, std::string public_origin = {});
} // namespace booking
