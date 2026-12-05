#pragma once

#include "orders.hpp"
#include <functional>
#include <string>

namespace booking {

struct McpReply {
    long http_status;
    std::string content_type, body, session_id;
};

using McpPost = std::function<McpReply(const std::string& json, const std::string& session_id,
                                       const std::string& version, int id, long timeout_ms)>;

class YooKassa {
  public:
    YooKassa(std::string token, std::string shop_id);
    YooKassa(McpPost transport, std::string shop_id);

    // Negotiates the protocol and verifies both required tools without opening a payment.
    void probe() const;

    // Opens one payment for the trusted order amount. The caller must persist its attempt
    // before entry. A transport failure may follow creation and must never trigger a retry.
    Payment create(long long total_kopecks, const std::string& description = {}) const;

    // Checks a saved payment using this shop's credentials. The caller reconciles the result
    // against the stored payment ID, amount, currency and shop before confirming a reservation.
    Payment get(const std::string& id) const;

  private:
    McpPost post_;
    std::string shop_id_;
};

} // namespace booking
