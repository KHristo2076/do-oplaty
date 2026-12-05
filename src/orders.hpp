#pragma once

#include <functional>
#include <libpq-fe.h>
#include <string>

namespace booking {

enum class Status { creating, pending, reconciling, no_seats, price_changed, not_found };

struct Confirmation {
    Status status;
    std::string payment_id;
};

using CreatePayment = std::function<std::string(long long total_kopecks)>;

// Atomically reserves the quoted seats and records one attempt before invoking create.
// Retries return that attempt. An ambiguous provider result requires reconciliation.
// The caller supplies an idle connection and the authenticated studio and owner.
Confirmation confirm(PGconn& db, const std::string& studio, const std::string& owner,
                     long long order_id, const CreatePayment& create);

} // namespace booking
