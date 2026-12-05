#include "orders.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;
using booking::confirm;
using booking::Status;
using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;

void expect(bool condition, const char* description) {
    if (!condition)
        throw std::runtime_error(description);
}

Result execute(PGconn& db, const char* sql) {
    Result result(PQexec(&db, sql), PQclear);
    if (!result || (PQresultStatus(result.get()) != PGRES_COMMAND_OK &&
                    PQresultStatus(result.get()) != PGRES_TUPLES_OK))
        throw std::runtime_error(PQerrorMessage(&db));
    return result;
}

Connection connect() {
    Connection db(PQconnectdb("connect_timeout=3"), PQfinish);
    expect(db && PQstatus(db.get()) == CONNECTION_OK, "temporary database connection failed");
    expect(std::string_view(PQhost(db.get())).starts_with("/tmp/do-oplaty-pg."),
           "run integration tests with make check");
    execute(*db, "SET statement_timeout = '4s'");
    return db;
}

void expect_row(PGconn& db, const char* predicate, const char* description) {
    auto result = execute(db, predicate);
    expect(PQntuples(result.get()) == 1 && PQnfields(result.get()) == 1 &&
               std::string_view(PQgetvalue(result.get(), 0, 0)) == "t",
           description);
}

void seed(PGconn& db) {
    execute(db, R"SQL(
        INSERT INTO sessions (id, studio, available, price_kopecks)
        VALUES (1, 'pottery', 3, 200000), (2, 'pottery', 3, 19000),
               (3, 'pottery', 3, 15599), (4, 'pottery', 3, 24001), (5, 'pottery', 3, 200000);
        INSERT INTO orders (id, studio, owner_id, session_id, party_size, unit_kopecks) VALUES
            (101, 'pottery', 'family', 1, 3, 200000),
            (102, 'pottery', 'rival',  1, 3, 200000),
            (103, 'pottery', 'family', 2, 3, 18500),
            (104, 'pottery', 'family', 3, 2, 15599),
            (105, 'pottery', 'family', 4, 3, 24001),
            (106, 'pottery', 'rival',  4, 3, 24001),
            (107, 'pottery', 'family', 5, 3, 200000);
    )SQL");
}

// The first call holds the provider response while a separate connection retries the order
// and a rival claims the last seats. Both answers must be observable before that response.
void test_overlap(PGconn& db) {
    auto first_db = connect();
    auto second_db = connect();
    std::promise<bool> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto permit = release.get_future();
    std::atomic<int> calls{0};
    long long requested_total = 0;
    auto first = std::async(std::launch::async, [&] {
        auto outcome = confirm(*first_db, "pottery", "family", 101, [&](long long total) {
            ++calls;
            requested_total = total;
            entered.set_value(true);
            expect(permit.wait_for(10s) == std::future_status::ready, "provider wait timed out");
            return "payment-101";
        });
        if (calls == 0)
            entered.set_value(false);
        return outcome;
    });
    expect(started.wait_for(4s) == std::future_status::ready && started.get(),
           "first confirmation must reach the payment provider");
    const auto duplicate = [&](long long) {
        ++calls;
        return "duplicate";
    };
    auto overlap = std::async(std::launch::async, [&] {
        const auto same = confirm(*second_db, "pottery", "family", 101, duplicate);
        const auto rival = confirm(*second_db, "pottery", "rival", 102, duplicate);
        expect_row(*second_db, R"SQL(
            SELECT (SELECT available FROM sessions WHERE id = 1) = 0
               AND (SELECT seats FROM reservations WHERE order_id = 101) = 3
               AND (SELECT state FROM payment_attempts WHERE order_id = 101) = 'creating'
        )SQL",
                   "reservation and attempt must be committed before provider response");
        return same.status == Status::creating && same.payment_id.empty() &&
               rival.status == Status::no_seats && rival.payment_id.empty();
    });
    const bool answered = overlap.wait_for(5s) == std::future_status::ready;
    release.set_value();
    const auto outcome = first.get();
    expect(answered && overlap.get(), "overlapping calls must receive creating and no_seats");
    expect(outcome.status == Status::pending && outcome.payment_id == "payment-101",
           "first confirmation must store the provider payment");
    auto retry = confirm(db, "pottery", "family", 101, duplicate);
    expect(retry.status == Status::pending && retry.payment_id == outcome.payment_id,
           "completed retry must return the same payment");
    expect(requested_total == 600000 && calls == 1, "expected one creation for 600000 kopecks");
    expect_row(db, R"SQL(
        SELECT (SELECT count(*) FROM reservations) = 1
           AND (SELECT count(*) FROM payment_attempts) = 1
           AND (SELECT available FROM sessions WHERE id = 1) = 0
           AND (SELECT seats FROM reservations WHERE order_id = 101) = 3
           AND (SELECT payment_id FROM payment_attempts WHERE order_id = 101 AND state = 'pending')
               = 'payment-101'
    )SQL",
               "exactly three seats and one pending payment must remain");
}

void test_rejections(PGconn& db) {
    int calls = 0;
    const auto provider = [&](long long) {
        ++calls;
        return "unexpected";
    };
    for (const auto& result : {confirm(db, "other", "family", 101, provider),
                               confirm(db, "pottery", "stranger", 101, provider),
                               confirm(db, "pottery", "family", 999, provider)})
        expect(result.status == Status::not_found && result.payment_id.empty(),
               "inaccessible orders must disclose no payment");
    const auto changed = confirm(db, "pottery", "family", 103, provider);
    expect(changed.status == Status::price_changed && changed.payment_id.empty() && calls == 0,
           "a new price requires consent before payment");
    expect_row(db, R"SQL(
        SELECT (SELECT available FROM sessions WHERE id = 2) = 3
           AND NOT EXISTS (SELECT FROM reservations WHERE order_id = 103)
           AND NOT EXISTS (SELECT FROM payment_attempts WHERE order_id = 103)
    )SQL",
               "a rejected quote must preserve all available seats");
}

void test_competing_orders(PGconn& db) {
    auto rival_db = connect();
    std::promise<void> start;
    auto gate = start.get_future().share();
    std::atomic<int> calls{0};
    const auto attempt = [&](PGconn& connection, const char* owner, long long order) {
        expect(gate.wait_for(4s) == std::future_status::ready, "race start timed out");
        return confirm(connection, "pottery", owner, order, [&](long long) {
            ++calls;
            return "payment-" + std::to_string(order);
        });
    };
    auto family = std::async(std::launch::async, [&] { return attempt(db, "family", 105); });
    auto rival = std::async(std::launch::async, [&] { return attempt(*rival_db, "rival", 106); });
    start.set_value();
    const auto a = family.get();
    const auto b = rival.get();
    expect(calls == 1 && ((a.status == Status::pending && b.status == Status::no_seats) ||
                          (b.status == Status::pending && a.status == Status::no_seats)),
           "two rival orders must produce one payment");
    expect_row(db, R"SQL(
        SELECT (SELECT available FROM sessions WHERE id = 4) = 0
           AND (SELECT sum(seats) FROM reservations WHERE order_id IN (105, 106)) = 3
           AND (SELECT count(*) FROM payment_attempts WHERE order_id IN (105, 106)) = 1
    )SQL",
               "competing orders must share a single set of three seats");
}

// Holding the session row prevents either request from reserving seats until both are
// waiting inside PostgreSQL. The observer reads a fresh activity snapshot on each poll.
void test_precommit_retries(PGconn& observer) {
    auto blocker = connect();
    auto first_db = connect();
    auto second_db = connect();
    execute(*first_db, "SET application_name = 'confirm_first'");
    execute(*second_db, "SET application_name = 'confirm_second'");
    execute(*blocker, "BEGIN; SELECT id FROM sessions WHERE id = 5 FOR UPDATE");
    std::atomic<int> calls{0};
    const auto attempt = [&](PGconn& connection) {
        return confirm(connection, "pottery", "family", 107, [&](long long) {
            ++calls;
            return "payment-107";
        });
    };
    auto first = std::async(std::launch::async, [&] { return attempt(*first_db); });
    auto second = std::async(std::launch::async, [&] { return attempt(*second_db); });
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    bool both_waiting = false;
    do {
        auto result = execute(
            observer, "SELECT count(*) = 2 FROM pg_stat_activity WHERE wait_event_type = 'Lock' "
                      "AND application_name IN ('confirm_first', 'confirm_second')");
        both_waiting = std::string_view(PQgetvalue(result.get(), 0, 0)) == "t";
        if (!both_waiting)
            std::this_thread::sleep_for(5ms);
    } while (!both_waiting && std::chrono::steady_clock::now() < deadline);
    execute(*blocker, "ROLLBACK");
    const auto a = first.get();
    const auto b = second.get();
    expect(both_waiting, "both confirmations must overlap before the reservation commits");
    for (const auto& result : {a, b})
        expect((result.status == Status::pending && result.payment_id == "payment-107") ||
                   (result.status == Status::creating && result.payment_id.empty()),
               "a racing retry must observe the same payment attempt");
    expect(calls == 1 && (a.status == Status::pending || b.status == Status::pending),
           "a pre-commit race must create exactly one payment");
    expect_row(observer, R"SQL(
        SELECT (SELECT available FROM sessions WHERE id = 5) = 0
           AND (SELECT seats FROM reservations WHERE order_id = 107) = 3
           AND (SELECT payment_id FROM payment_attempts WHERE order_id = 107 AND state = 'pending')
               = 'payment-107'
    )SQL",
               "pre-commit retries must leave a single reservation and provider payment");
}

void test_unknown_outcome(PGconn& db) {
    int calls = 0;
    const auto timeout = [&](long long) -> std::string {
        ++calls;
        throw std::runtime_error("provider response lost");
    };
    const auto first = confirm(db, "pottery", "family", 104, timeout);
    auto reopened = connect();
    const auto retry = confirm(*reopened, "pottery", "family", 104, timeout);
    expect(first.status == Status::reconciling && retry.status == Status::reconciling &&
               first.payment_id.empty() && retry.payment_id.empty() && calls == 1,
           "a lost provider response must block repeat creation across connections");
    expect_row(*reopened, R"SQL(
        SELECT (SELECT seats FROM reservations WHERE order_id = 104) = 2
           AND (SELECT available FROM sessions WHERE id = 3) = 1
           AND (SELECT state = 'reconciling' AND payment_id IS NULL
                  FROM payment_attempts WHERE order_id = 104)
    )SQL",
               "reconciliation must retain the original attempt and reservation");
}
} // namespace

int main() {
    try {
        auto db = connect();
        seed(*db);
        test_overlap(*db);
        test_rejections(*db);
        test_competing_orders(*db);
        test_precommit_retries(*db);
        test_unknown_outcome(*db);
        std::cout << "Order confirmation integration tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
