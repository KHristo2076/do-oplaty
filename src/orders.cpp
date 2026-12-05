#include "orders.hpp"

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace booking {
namespace {

using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;

Result query(PGconn& db, const char* sql, std::initializer_list<std::string> values = {}) {
    std::vector<const char*> params;
    for (const auto& value : values) {
        if (value.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid text parameter");
        params.push_back(value.c_str());
    }
    Result result(PQexecParams(&db, sql, static_cast<int>(params.size()), nullptr, params.data(),
                               nullptr, nullptr, 0),
                  PQclear);
    if (!result || (PQresultStatus(result.get()) != PGRES_TUPLES_OK &&
                    PQresultStatus(result.get()) != PGRES_COMMAND_OK))
        throw std::runtime_error("Order database operation failed");
    return result;
}

class Transaction {
  public:
    explicit Transaction(PGconn& db) : db_(db) {
        if (PQtransactionStatus(&db_) != PQTRANS_IDLE)
            throw std::logic_error("An idle database connection is required");
        query(db_, "BEGIN ISOLATION LEVEL READ COMMITTED");
    }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction() {
        if (active_)
            PQclear(PQexec(&db_, "ROLLBACK"));
    }
    void commit() {
        query(db_, "COMMIT");
        active_ = false;
    }

  private:
    PGconn& db_;
    bool active_ = true;
};

const char* field(PGresult& row, int column) { return PQgetvalue(&row, 0, column); }

struct Snapshot {
    Confirmation card{Status::not_found};
    std::string price, saved_url;
    bool shop_matches = false, amount_matches = false;
};

Status state(const std::string& text) {
    if (text == "quoted")
        return Status::quoted;
    if (text == "creating")
        return Status::creating;
    if (text == "pending")
        return Status::pending;
    if (text == "succeeded")
        return Status::succeeded;
    if (text == "canceled")
        return Status::canceled;
    return Status::reconciling;
}

struct Order {
    const std::string &studio, &owner, &shop;
    std::string id;
};

void lock_order(PGconn& db, const Order& key) {
    query(db, "SELECT id FROM orders WHERE studio=$1 AND owner_id=$2 AND id=$3 FOR UPDATE",
          {key.studio, key.owner, key.id});
}

Snapshot read(PGconn& db, const Order& key) {
    const auto row = query(db, R"SQL(
        SELECT o.session_id, o.party_size, o.unit_kopecks, o.party_size * o.unit_kopecks,
               COALESCE(a.state, 'quoted'), a.payment_id, a.confirmation_url,
               COALESCE(r.seats, 0), COALESCE(b.seats, 0), a.shop_id = $4,
               a.amount_kopecks = o.party_size * o.unit_kopecks AND a.currency = 'RUB'
        FROM orders o LEFT JOIN payment_attempts a ON a.order_id = o.id
        LEFT JOIN reservations r ON r.order_id = o.id LEFT JOIN bookings b ON b.order_id = o.id
        WHERE o.studio=$1 AND o.owner_id=$2 AND o.id=$3
    )SQL",
                           {key.studio, key.owner, key.id, key.shop});
    Snapshot result;
    if (!PQntuples(row.get()))
        return result;
    auto& card = result.card;
    card.session_id = std::stoll(field(*row, 0));
    card.party_size = std::stoi(field(*row, 1));
    result.price = field(*row, 2);
    card.total_kopecks = std::stoll(field(*row, 3));
    card.status = state(field(*row, 4));
    card.reserved_seats = std::stoi(field(*row, 7));
    card.booked_seats = std::stoi(field(*row, 8));
    if (card.status == Status::quoted)
        return result;
    result.shop_matches = std::string_view(field(*row, 9)) == "t";
    result.amount_matches = std::string_view(field(*row, 10)) == "t";
    if (!result.shop_matches) {
        card.status = Status::reconciling;
        return result;
    }
    card.payment_id = field(*row, 5);
    result.saved_url = field(*row, 6);
    if (card.status == Status::pending && result.amount_matches)
        card.confirmation_url = result.saved_url;
    if (!result.amount_matches && card.status == Status::pending)
        card.status = Status::reconciling;
    return result;
}

bool safe_link(std::string_view link) {
    const bool allowed = (link.starts_with("https://") && link.size() > 8) ||
                         (link.starts_with('/') && !link.starts_with("//"));
    return allowed && link.find('\\') == link.npos &&
           std::none_of(link.begin(), link.end(),
                        [](unsigned char c) { return c <= 32 || c == 127; });
}

// Both final transitions consume the reservation. A cancellation restores availability;
// a successful payment moves the same seats into a booking without another decrement.
void finish_reservation(PGconn& db, const Order& key, const Confirmation& card, bool booked) {
    const auto freed =
        query(db, "DELETE FROM reservations WHERE order_id=$1 RETURNING seats", {key.id});
    if (PQntuples(freed.get()) != 1)
        throw std::runtime_error("Missing order reservation");
    const std::string seats = field(*freed, 0);
    if (booked)
        query(db, "INSERT INTO bookings(order_id, seats) VALUES($1,$2)", {key.id, seats});
    else
        query(db, "UPDATE sessions SET available=available+$2 WHERE id=$1",
              {std::to_string(card.session_id), seats});
}

// Re-reads the locked order after an external call. A stale reply cannot rewrite a terminal
// state. Newly returned identifiers are serialized by shop before binding one to an order.
Confirmation apply(PGconn& db, const Order& key, const Payment& payment, bool creation) {
    Transaction transaction(db);
    lock_order(db, key);
    auto current = read(db, key);
    const auto& card = current.card;
    if (!current.shop_matches ||
        (creation ? card.status != Status::creating
                  : (card.status != Status::pending && card.status != Status::reconciling)))
        return card;
    std::string id = card.payment_id;
    if (creation && payment.shop_id == key.shop && !payment.id.empty() &&
        payment.id.find('\0') == std::string::npos) {
        query(db, "SELECT pg_advisory_xact_lock(hashtext($1),hashtext($2))",
              {key.shop, payment.id});
        const auto used =
            query(db, "SELECT order_id FROM payment_attempts WHERE shop_id=$1 AND payment_id=$2",
                  {key.shop, payment.id});
        if (!PQntuples(used.get()))
            id = payment.id;
    }
    std::string next = "reconciling";
    std::string url = current.saved_url;
    if (current.amount_matches && !id.empty() && payment.id == id && payment.shop_id == key.shop &&
        payment.amount_kopecks == card.total_kopecks && payment.currency == "RUB") {
        if (payment.status == "pending") {
            if (!payment.confirmation_url.empty())
                url = safe_link(payment.confirmation_url) ? payment.confirmation_url : "";
            if (!url.empty())
                next = "pending";
        } else if (!creation && (payment.status == "succeeded" || payment.status == "canceled")) {
            next = payment.status;
            finish_reservation(db, key, card, next == "succeeded");
            url.clear();
        }
    }
    query(db,
          "UPDATE payment_attempts SET state=$2, payment_id=NULLIF($3,''), "
          "confirmation_url=NULLIF($4,'') WHERE order_id=$1",
          {key.id, next, id, url});
    const auto result = read(db, key).card;
    transaction.commit();
    return result;
}
void lock_visitor(PGconn& db, const std::string& studio, const std::string& owner) {
    query(db, "SELECT pg_advisory_xact_lock(hashtext($1),hashtext($2))", {studio, owner});
}

// Serializing on the visitor key puts the session copy, order and lookup key in one
// transaction. Reloads reuse the selected order; a demo replacement must name that order.
long long issue(PGconn& db, const std::string& studio, const std::string& owner,
                long long session_id, int party_size, bool isolated, bool available_only,
                long long replace_current = 0, const Selection* constraints = nullptr) {
    constexpr int demo_capacity = 3;
    if (studio.empty() || owner.empty() || (!isolated && replace_current != 0))
        return 0;
    Transaction transaction(db);
    lock_visitor(db, studio, owner);
    const auto prior =
        query(db,
              "SELECT o.id, COALESCE(s.demo_template_id, s.id), o.party_size FROM demo_quotes d "
              "JOIN orders o ON d.order_id=o.id AND d.studio=o.studio AND d.owner_id=o.owner_id "
              "JOIN sessions s ON s.id=o.session_id WHERE d.studio=$1 AND d.owner_id=$2",
              {studio, owner});
    const long long current_id = PQntuples(prior.get()) ? std::stoll(field(*prior, 0)) : 0;
    if (replace_current != 0 && current_id != replace_current)
        return current_id;
    if (party_size <= 0 || party_size > 1000 || (isolated && party_size > demo_capacity))
        return 0;
    if (current_id != 0 && replace_current == 0) {
        const bool same =
            std::stoll(field(*prior, 1)) == session_id && std::stoi(field(*prior, 2)) == party_size;
        return (available_only || same) ? current_id : 0;
    }
    std::string session = std::to_string(session_id);
    if (isolated) {
        const auto copy =
            query(db,
                  "INSERT INTO sessions(id,studio,available,price_kopecks,demo_template_id,"
                  "session_date,session_time,min_age,max_age) "
                  "SELECT nextval('demo_session_id_seq'), studio, $3, price_kopecks, id,"
                  "session_date,session_time,min_age,max_age FROM sessions "
                  "WHERE studio=$1 AND id=$2 AND demo_template_id IS NULL RETURNING id",
                  {studio, session, std::to_string(demo_capacity)});
        if (!PQntuples(copy.get()))
            return 0;
        session = field(*copy, 0);
    }
    const auto budget = constraints ? constraints->budget_kopecks : 0;
    const auto age = constraints ? constraints->child_age : -1;
    const auto date = constraints ? constraints->date : "";
    const auto time = constraints ? constraints->time : "";
    const auto not_before = constraints ? constraints->not_before : "";
    const auto weekday = constraints ? constraints->weekday : 0;
    const auto quote = query(
        db,
        "INSERT INTO orders(studio,owner_id,session_id,party_size,unit_kopecks) "
        "SELECT studio,$2,id,$4,price_kopecks FROM sessions WHERE studio=$1 AND id=$3 "
        "AND (demo_template_id IS NULL OR $5::boolean) AND (NOT $6::boolean OR available >= $4) "
        "AND ($7::bigint=0 OR $4::bigint*price_kopecks<=$7) "
        "AND ($8::int<0 OR $8::int BETWEEN min_age AND max_age) "
        "AND CASE length($9) WHEN 0 THEN TRUE "
        "WHEN 5 THEN to_char(session_date,'MM-DD')=$9 "
        "WHEN 10 THEN session_date=to_date($9,'YYYY-MM-DD') ELSE FALSE END "
        "AND (NULLIF($10,'')::time IS NULL OR session_time=NULLIF($10,'')::time) "
        "AND (NULLIF($11,'')::time IS NULL OR session_time>=NULLIF($11,'')::time) "
        "AND ($12::int=0 OR EXTRACT(ISODOW FROM session_date)=$12::int) "
        "FOR SHARE RETURNING id",
        {studio, owner, session, std::to_string(party_size), isolated ? "true" : "false",
         available_only ? "true" : "false", std::to_string(budget), std::to_string(age), date, time,
         not_before, std::to_string(weekday)});
    if (!PQntuples(quote.get()))
        return 0;
    const std::string id = field(*quote, 0);
    if (replace_current != 0) {
        const auto detached = query(db,
                                    "DELETE FROM demo_quotes WHERE studio=$1 AND owner_id=$2 AND "
                                    "order_id=$3 RETURNING order_id",
                                    {studio, owner, std::to_string(replace_current)});
        if (!PQntuples(detached.get()))
            return 0;
    }
    query(db, "INSERT INTO demo_quotes(studio,owner_id,order_id) VALUES($1,$2,$3)",
          {studio, owner, id});
    transaction.commit();
    return std::stoll(id);
}
} // namespace

long long issue_quote(PGconn& db, const std::string& studio, const std::string& owner,
                      long long session_id, int party_size) {
    return issue(db, studio, owner, session_id, party_size, false, false);
}

long long issue_demo_quote(PGconn& db, const std::string& studio, const std::string& owner,
                           long long template_session_id, int party_size) {
    return issue(db, studio, owner, template_session_id, party_size, true, false);
}

long long find_quote(PGconn& db, const std::string& studio, const std::string& owner) {
    const auto row = query(db, "SELECT order_id FROM demo_quotes WHERE studio=$1 AND owner_id=$2",
                           {studio, owner});
    return PQntuples(row.get()) ? std::stoll(field(*row, 0)) : 0;
}

bool release_completed_quote(PGconn& db, const std::string& studio, const std::string& owner,
                             long long order_id, const std::string& shop) {
    Transaction transaction(db);
    lock_visitor(db, studio, owner);
    const auto released = query(db, R"SQL(
        DELETE FROM demo_quotes d USING orders o, payment_attempts a
        WHERE d.studio=$1 AND d.owner_id=$2 AND d.order_id=$3
          AND o.id=d.order_id AND o.studio=d.studio AND o.owner_id=d.owner_id
          AND a.order_id=o.id AND a.shop_id=$4 AND a.state IN ('succeeded','canceled')
        RETURNING d.order_id
    )SQL",
                                {studio, owner, std::to_string(order_id), shop});
    transaction.commit();
    return PQntuples(released.get()) == 1;
}

long long issue_available_quote(PGconn& db, const std::string& studio, const std::string& owner,
                                long long session_id, int party_size, bool demo,
                                long long replace_current) {
    return issue(db, studio, owner, session_id, party_size, demo, true, replace_current);
}

long long issue_matching_quote(PGconn& db, const std::string& studio, const std::string& owner,
                               long long session_id, const Selection& selection, bool demo,
                               long long replace_current) {
    return issue(db, studio, owner, session_id, selection.party_size, demo, true, replace_current,
                 &selection);
}

bool allow_search(PGconn& db, const std::string& studio, const std::string& owner) {
    if (studio.empty() || studio.size() > 64 || owner.empty())
        return false;
    Transaction transaction(db);
    query(db, "SELECT pg_advisory_xact_lock(719230004::bigint)");
    const auto slot = query(db, R"SQL(
        WITH request AS (
            SELECT (statement_timestamp() AT TIME ZONE 'UTC')::date AS utc_day,
                   $1::text AS studio, sha256(convert_to($2::text, 'UTF8')) AS owner_hash
        ), expired AS (
            DELETE FROM search_daily_usage WHERE utc_day < (SELECT utc_day FROM request)
        ), used AS (
            SELECT COALESCE(max(u.daily_slot), 0) AS total,
                   COALESCE(max(u.owner_slot) FILTER
                       (WHERE u.studio=r.studio AND u.owner_hash=r.owner_hash), 0) AS visitor
            FROM search_daily_usage u JOIN request r ON u.utc_day=r.utc_day
        )
        INSERT INTO search_daily_usage (utc_day, daily_slot, studio, owner_hash, owner_slot)
        SELECT utc_day, total+1, studio, owner_hash, visitor+1 FROM request CROSS JOIN used
        WHERE total < 100 AND visitor < 12 RETURNING daily_slot
    )SQL",
                            {studio, owner});
    transaction.commit();
    return PQntuples(slot.get()) == 1;
}

Confirmation order_card(PGconn& db, const std::string& studio, const std::string& owner,
                        long long order_id, const std::string& shop) {
    return read(db, {studio, owner, shop, std::to_string(order_id)}).card;
}

Confirmation confirm(PGconn& db, const std::string& studio, const std::string& owner,
                     long long order_id, const std::string& shop, const CreatePayment& create) {
    if (shop.empty())
        throw std::invalid_argument("Missing payment shop");
    Order key{studio, owner, shop, std::to_string(order_id)};
    Transaction transaction(db);
    lock_order(db, key);
    auto order = read(db, key);
    if (order.card.status != Status::quoted)
        return order.card;
    const std::string session = std::to_string(order.card.session_id);
    const std::string seats = std::to_string(order.card.party_size);
    const auto slot =
        query(db, "SELECT price_kopecks FROM sessions WHERE id=$1 FOR UPDATE", {session});
    if (!PQntuples(slot.get()) || order.price != field(*slot, 0))
        return {Status::price_changed};
    const auto reserved = query(db,
                                "UPDATE sessions SET available=available-$2 WHERE id=$1 "
                                "AND available >= $2 RETURNING id",
                                {session, seats});
    if (!PQntuples(reserved.get()))
        return {Status::no_seats};
    query(db, "INSERT INTO reservations(order_id,seats) VALUES($1,$2)", {key.id, seats});
    query(db,
          "INSERT INTO payment_attempts(order_id,state,shop_id,amount_kopecks) "
          "VALUES($1,'creating',$2,$3)",
          {key.id, shop, std::to_string(order.card.total_kopecks)});
    transaction.commit();
    Payment payment;
    try {
        payment = create(order.card.total_kopecks);
    } catch (...) {
        // The provider may have accepted the request before the connection failed.
    }
    return apply(db, key, payment, true);
}

Confirmation check_payment(PGconn& db, const std::string& studio, const std::string& owner,
                           long long order_id, const std::string& shop, const GetPayment& get) {
    Order key{studio, owner, shop, std::to_string(order_id)};
    const auto current = read(db, key);
    const auto& card = current.card;
    if ((card.status != Status::pending && card.status != Status::reconciling) ||
        !current.shop_matches || card.payment_id.empty())
        return card;
    Payment payment;
    try {
        payment = get(card.payment_id);
    } catch (...) {
        // Keep the reservation until the shop can verify the payment.
    }
    return apply(db, key, payment, false);
}
} // namespace booking
