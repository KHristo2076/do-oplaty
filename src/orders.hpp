#pragma once

#include "search.hpp"

#include <functional>
#include <libpq-fe.h>
#include <string>

namespace booking {

enum class Status {
    quoted,
    creating,
    pending,
    succeeded,
    canceled,
    reconciling,
    no_seats,
    price_changed,
    not_found
};

struct Payment {
    std::string id, confirmation_url, status;
    long long amount_kopecks = 0;
    std::string currency, shop_id;
};

struct Confirmation {
    Status status;
    std::string payment_id{}, confirmation_url{};
    long long session_id = 0;
    int party_size = 0;
    long long total_kopecks = 0;
    int reserved_seats = 0, booked_seats = 0;
};

using CreatePayment = std::function<Payment(long long total_kopecks)>;
using GetPayment = std::function<Payment(const std::string& payment_id)>;

// Reuses this customer's immutable selection. A changed selection or unknown session returns 0.
long long issue_quote(PGconn& db, const std::string& studio, const std::string& owner,
                      long long session_id, int party_size);

// Creates one private three-seat session per demo visitor, priced from the template.
// Reopening the same selection reuses its original order, including after payment.
long long issue_demo_quote(PGconn& db, const std::string& studio, const std::string& owner,
                           long long template_session_id, int party_size);

long long find_quote(PGconn& db, const std::string& studio, const std::string& owner);

// Detaches only the current, shop-matched terminal order from the visitor's selection.
// Replaying an older request leaves a later selection and all payment history intact.
bool release_completed_quote(PGconn& db, const std::string& studio, const std::string& owner,
                             long long order_id, const std::string& shop);

// Quotes a session with enough seats. In a demo, the exact current ID may be replaced
// with an independent run; a stale ID reopens the current selection. No seats are reserved.
long long issue_available_quote(PGconn& db, const std::string& studio, const std::string& owner,
                                long long session_id, int party_size, bool demo,
                                long long replace_current = 0);

// Applies every interpreted condition in the catalog query, including the server-calculated
// group price and child age limits. No quote, reservation or payment is created on a mismatch.
long long issue_matching_quote(PGconn& db, const std::string& studio, const std::string& owner,
                               long long session_id, const Selection& selection, bool demo,
                               long long replace_current = 0);

// Commits one search allowance before an external request. All studios share 100 daily
// slots. A visitor may use twelve per studio per UTC day. A database error stops the request.
bool allow_search(PGconn& db, const std::string& studio, const std::string& owner);

Confirmation order_card(PGconn& db, const std::string& studio, const std::string& owner,
                        long long order_id, const std::string& shop);

// Commits the reservation and shop-bound attempt before contacting the provider.
// The caller supplies an idle connection and authenticated studio, customer and shop.
Confirmation confirm(PGconn& db, const std::string& studio, const std::string& owner,
                     long long order_id, const std::string& shop, const CreatePayment& create);

// Checks the saved payment outside the transaction, then locks and re-reads the order
// before applying the result. A terminal order never changes state.
Confirmation check_payment(PGconn& db, const std::string& studio, const std::string& owner,
                           long long order_id, const std::string& shop, const GetPayment& get);
} // namespace booking
