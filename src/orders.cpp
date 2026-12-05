#include "orders.hpp"

#include <initializer_list>
#include <memory>
#include <stdexcept>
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

Confirmation existing_attempt(PGresult& row) {
    const std::string state = PQgetvalue(&row, 0, 0);
    if (state == "pending")
        return {Status::pending, PQgetvalue(&row, 0, 1)};
    if (state == "creating")
        return {Status::creating, {}};
    return {Status::reconciling, {}};
}
} // namespace

Confirmation confirm(PGconn& db, const std::string& studio, const std::string& owner,
                     long long order_id, const CreatePayment& create) {
    const auto id = std::to_string(order_id);
    Transaction transaction(db);
    const auto order =
        query(db,
              "SELECT session_id, party_size, unit_kopecks, party_size * unit_kopecks FROM orders "
              "WHERE id = $1 AND studio = $2 AND owner_id = $3 FOR UPDATE",
              {id, studio, owner});
    if (!PQntuples(order.get()))
        return {Status::not_found, {}};

    const auto attempt =
        query(db, "SELECT state, payment_id FROM payment_attempts WHERE order_id = $1", {id});
    if (PQntuples(attempt.get()))
        return existing_attempt(*attempt);

    const std::string session = PQgetvalue(order.get(), 0, 0);
    const std::string seats = PQgetvalue(order.get(), 0, 1);
    const std::string price = PQgetvalue(order.get(), 0, 2);
    const long long total = std::stoll(PQgetvalue(order.get(), 0, 3));
    const auto slot =
        query(db, "SELECT price_kopecks FROM sessions WHERE id = $1 FOR UPDATE", {session});
    if (price != PQgetvalue(slot.get(), 0, 0))
        return {Status::price_changed, {}};
    const auto reserved = query(db,
                                "UPDATE sessions SET available = available - $2 "
                                "WHERE id = $1 AND available >= $2 RETURNING id",
                                {session, seats});
    if (!PQntuples(reserved.get()))
        return {Status::no_seats, {}};

    query(db, "INSERT INTO reservations (order_id, seats) VALUES ($1, $2)", {id, seats});
    query(db, "INSERT INTO payment_attempts (order_id, state) VALUES ($1, 'creating')", {id});
    transaction.commit();

    std::string payment_id;
    try {
        payment_id = create(total);
    } catch (...) {
        // The provider may already have accepted the request.
    }
    if (payment_id.empty()) {
        query(db, "UPDATE payment_attempts SET state = 'reconciling' WHERE order_id = $1", {id});
        return {Status::reconciling, {}};
    }
    query(db, "UPDATE payment_attempts SET state = 'pending', payment_id = $2 WHERE order_id = $1",
          {id, payment_id});
    return {Status::pending, payment_id};
}
} // namespace booking
