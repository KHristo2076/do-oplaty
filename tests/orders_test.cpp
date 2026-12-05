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

void test_web();
void test_local_search();
void test_search_gateway();
void test_yookassa();

namespace {
using namespace std::chrono_literals;
using booking::Payment;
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

Payment pending(long long amount, const std::string& id) {
    return {id, "/pay/" + id, "pending", amount, "RUB", "shop-a"};
}

booking::Confirmation confirm(PGconn& db, const std::string& studio, const std::string& owner,
                              long long id, const std::function<std::string(long long)>& create) {
    return booking::confirm(db, studio, owner, id, "shop-a",
                            [&](long long total) { return pending(total, create(total)); });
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
void test_payment_lifecycle(PGconn& db) {
    using booking::check_payment;
    using booking::issue_quote;
    using booking::order_card;
    execute(db, "INSERT INTO sessions VALUES (6,'pottery',12,200000)");
    const auto order = issue_quote(db, "pottery", "buyer", 6, 3);
    expect(order > 0 && order == issue_quote(db, "pottery", "buyer", 6, 3) &&
               issue_quote(db, "pottery", "buyer", 6, 1) == 0 &&
               issue_quote(db, "elsewhere", "buyer", 6, 3) == 0,
           "quote scope and selection");
    auto card = order_card(db, "pottery", "buyer", order, "shop-a");
    expect(card.status == Status::quoted && card.total_kopecks == 600000 && card.party_size == 3 &&
               card.session_id == 6 && card.reserved_seats == 0,
           "catalog quote");
    const auto create = [](long long sum) { return pending(sum, "payment-six"); };
    const auto saved = booking::confirm(db, "pottery", "buyer", order, "shop-a", create);
    card = order_card(db, "pottery", "buyer", order, "shop-a");
    expect(saved.confirmation_url == "/pay/payment-six" &&
               card.confirmation_url == saved.confirmation_url && card.reserved_seats == 3,
           "customer can reopen the confirmed payment link");

    int calls = 0;
    auto response = pending(600000, "payment-six");
    const auto get = [&](const std::string& id) {
        ++calls;
        expect(id == "payment-six", "lookup must use the persisted payment id");
        return response;
    };
    const auto check = [&] { return check_payment(db, "pottery", "buyer", order, "shop-a", get); };
    check_payment(db, "pottery", "other", order, "shop-a", get);
    check_payment(db, "other", "buyer", order, "shop-a", get);
    card = check_payment(db, "pottery", "buyer", order, "different-shop", get);
    expect(calls == 0 && card.status == Status::reconciling && card.payment_id.empty() &&
               card.confirmation_url.empty(),
           "provider access requires the original shop and owner");
    response.confirmation_url.clear();
    card = check();
    expect(card.status == Status::pending && card.confirmation_url == saved.confirmation_url,
           "a pending lookup without a URL must preserve the confirmed payment link");

    const auto original = response;
    for (int variation = 0; variation < 4; ++variation) {
        response = original;
        response.status = "succeeded";
        switch (variation) {
        case 0:
            ++response.amount_kopecks;
            break;
        case 1:
            response.currency = "EUR";
            break;
        case 2:
            response.id = "other-payment";
            break;
        case 3:
            response.shop_id = "another-shop";
            break;
        }
        card = check();
        expect(card.status == Status::reconciling && card.reserved_seats == 3 &&
                   card.booked_seats == 0 && card.confirmation_url.empty(),
               "invalid payment cannot book");
    }
    card =
        check_payment(db, "pottery", "buyer", order, "shop-a",
                      [](const std::string&) -> Payment { throw std::runtime_error("offline"); });
    expect(card.status == Status::reconciling && card.reserved_seats == 3,
           "failed lookup holds seats");

    std::promise<void> entered, resume;
    auto ready = entered.get_future();
    auto permit = resume.get_future();
    auto secondary = connect();
    auto late = std::async(std::launch::async, [&] {
        return check_payment(
            *secondary, "pottery", "buyer", order, "shop-a", [&](const std::string&) {
                entered.set_value();
                expect(permit.wait_for(4s) == std::future_status::ready, "late result timed out");
                return original;
            });
    });
    expect(ready.wait_for(3s) == std::future_status::ready, "late lookup must reach provider");
    response = original;
    response.status = "succeeded";
    card = check();
    resume.set_value();
    expect(card.status == Status::succeeded && card.reserved_seats == 0 && card.booked_seats == 3 &&
               card.confirmation_url.empty() && late.get().status == Status::succeeded,
           "success atomically converts the reservation and ignores a late pending reply");
    int final_count = calls;
    response.status = "canceled";
    expect(check().status == Status::succeeded && calls == final_count,
           "final booking remains final");
    expect_row(db, "SELECT available = 9 FROM sessions WHERE id=6", "booking seats counted once");

    auto canceled = issue_quote(db, "pottery", "second-buyer", 6, 2);
    const auto second_payment = [](long long sum) { return pending(sum, "second-six"); };
    booking::confirm(db, "pottery", "second-buyer", canceled, "shop-a", second_payment);
    int cancels = 0;
    const auto cancel = [&](const std::string& id) {
        ++cancels;
        auto p = pending(400000, id);
        p.status = "canceled";
        return p;
    };
    for (int i = 0; i != 2; ++i) {
        card = check_payment(db, "pottery", "second-buyer", canceled, "shop-a", cancel);
        expect(card.status == Status::canceled && card.booked_seats == 0 &&
                   card.reserved_seats == 0,
               "canceled order releases reservation");
    }
    int repeat_creates = 0;
    booking::confirm(db, "pottery", "second-buyer", canceled, "shop-a", [&](long long sum) {
        ++repeat_creates;
        return second_payment(sum);
    });
    expect(cancels == 1 && repeat_creates == 0, "canceled order remains terminal");
    expect_row(db, "SELECT available = 9 FROM sessions WHERE id=6", "canceled seats returned once");
}

void test_invalid_creation(PGconn& db) {
    int calls = 0;
    for (const auto& bad_url : {"javascript:void(0)", "//invalid.example", ""}) {
        const std::string owner = std::string("buyer:") + bad_url;
        const auto id = booking::issue_quote(db, "pottery", owner, 6, 1);
        const auto create = [&](long long sum) {
            ++calls;
            auto p = pending(sum, owner);
            p.confirmation_url = bad_url;
            return p;
        };
        const auto card = booking::confirm(db, "pottery", owner, id, "shop-a", create);
        expect(card.status == Status::reconciling && card.confirmation_url.empty(),
               "unsafe or absent link cannot be published");
        booking::confirm(db, "pottery", owner, id, "shop-a", create);
    }
    expect(calls == 3, "bad create response must not issue a second payment");
    for (const std::string terminal : {"succeeded", "canceled"}) {
        const std::string owner = "early-" + terminal;
        const auto early = booking::issue_quote(db, "pottery", owner, 6, 1);
        const auto immediate = [&](long long sum) {
            auto p = pending(sum, owner);
            p.status = terminal;
            p.confirmation_url.clear();
            return p;
        };
        auto observed = booking::confirm(db, "pottery", owner, early, "shop-a", immediate);
        expect(observed.status == Status::reconciling && observed.payment_id == owner &&
                   observed.reserved_seats == 1 && observed.booked_seats == 0,
               "a terminal creation response must be verified by id");
        observed = booking::check_payment(db, "pottery", owner, early, "shop-a",
                                          [&](const std::string& id) {
                                              expect(id == owner, "early response id");
                                              return immediate(200000);
                                          });
        const bool success = terminal == "succeeded";
        expect(observed.status == (success ? Status::succeeded : Status::canceled) &&
                   observed.booked_seats == (success ? 1 : 0) && observed.reserved_seats == 0,
               "verified early result");
    }
    const auto reused = booking::issue_quote(db, "pottery", "parallel-shop-payment", 6, 1);
    const auto card = booking::confirm(db, "pottery", "parallel-shop-payment", reused, "shop-a",
                                       [](long long sum) { return pending(sum, "payment-six"); });
    expect(card.status == Status::reconciling && card.payment_id.empty(),
           "another order cannot bind an existing shop payment");
}
void test_demo_sessions(PGconn& db) {
    using booking::issue_demo_quote;
    execute(db,
            "INSERT INTO sessions(id,studio,available,price_kopecks) VALUES (9,'demo',0,200000)");
    auto other = connect();
    std::promise<void> start;
    const auto gate = start.get_future().share();
    const auto open = [&](PGconn& connection) {
        expect(gate.wait_for(3s) == std::future_status::ready, "visitor start timed out");
        return issue_demo_quote(connection, "demo", "visitor-one", 9, 3);
    };
    auto tab_one = std::async(std::launch::async, [&] { return open(db); });
    auto tab_two = std::async(std::launch::async, [&] { return open(*other); });
    start.set_value();
    const auto first = tab_one.get();
    expect(first > 0 && first == tab_two.get(), "parallel tabs must reopen one visitor order");
    const auto second = issue_demo_quote(db, "demo", "visitor-two", 9, 3);
    expect(second > 0 && second != first, "different visitors need independent orders");

    const auto first_card = booking::order_card(db, "demo", "visitor-one", first, "shop-a");
    const auto second_card = booking::order_card(db, "demo", "visitor-two", second, "shop-a");
    expect(first_card.session_id != second_card.session_id && first_card.session_id != 9 &&
               second_card.session_id != 9 && first_card.total_kopecks == 600000 &&
               second_card.total_kopecks == 600000,
           "each quote gets a separately priced session");
    expect(issue_demo_quote(db, "demo", "visitor-one", 9, 1) == 0 &&
               issue_demo_quote(db, "demo", "visitor-many", 9, 4) == 0 &&
               issue_demo_quote(db, "other", "outsider", 9, 3) == 0 &&
               issue_demo_quote(db, "demo", "outsider", first_card.session_id, 3) == 0 &&
               booking::issue_quote(db, "demo", "outsider", second_card.session_id, 3) == 0,
           "changed selection, another studio or a visitor session cannot issue a new quote");
    expect_row(db, "SELECT count(*)=2 AND sum(available)=6 FROM sessions WHERE demo_template_id=9",
               "each demonstration starts with three seats even when the template is exhausted");

    const auto buy = [&](const std::string& owner, long long id) {
        return booking::confirm(db, "demo", owner, id, "shop-a",
                                [&](long long total) { return pending(total, owner); });
    };
    auto one = buy("visitor-one", first);
    auto two = buy("visitor-two", second);
    expect(one.status == Status::pending && two.status == Status::pending &&
               one.reserved_seats == 3 && two.reserved_seats == 3 &&
               one.payment_id != two.payment_id,
           "both visitors may reserve all seats independently");
    expect(issue_demo_quote(*other, "demo", "visitor-one", 9, 3) == first &&
               issue_demo_quote(*other, "demo", "visitor-two", 9, 3) == second,
           "reopened orders must keep their active payment attempts");
    expect_row(db, "SELECT count(*)=2 AND sum(available)=0 FROM sessions WHERE demo_template_id=9",
               "reloading a paid or reserved demo must never allocate more seats");
    expect_row(db, "SELECT available=0 FROM sessions WHERE id=9",
               "template inventory is unchanged");
}
void test_available_quotes(PGconn& db) {
    using booking::find_quote;
    using booking::issue_available_quote;
    execute(db,
            "INSERT INTO sessions(id,studio,available,price_kopecks) VALUES (10,'open',2,235099)");
    expect(find_quote(db, "open", "new") == 0 &&
               issue_available_quote(db, "open", "new", 10, 3, false) == 0 &&
               find_quote(db, "open", "new") == 0,
           "a full session must not issue an order");
    const auto id = issue_available_quote(db, "open", "new", 10, 2, false);
    const auto quote = booking::order_card(db, "open", "new", id, "shop-a");
    expect(id > 0 && quote.status == Status::quoted && quote.total_kopecks == 470198 &&
               quote.reserved_seats == 0 && quote.payment_id.empty(),
           "use catalog price without reserving");
    expect_row(db, "SELECT available=2 FROM sessions WHERE id=10",
               "quote must leave seats available");
    execute(db, "UPDATE sessions SET available=0 WHERE id=10");
    expect(find_quote(db, "open", "new") == id && find_quote(db, "other", "new") == 0 &&
               find_quote(db, "open", "other") == 0 &&
               issue_available_quote(db, "open", "new", 10, 1, false) == id,
           "reload and a stale search must preserve the owner's original order");
    expect(issue_available_quote(db, "open", "other", 10, 1, false) == 0,
           "new orders must see the latest availability");
    const auto demo = issue_available_quote(db, "open", "visitor", 10, 3, true);
    expect(demo > 0 && find_quote(db, "open", "visitor") == demo &&
               booking::order_card(db, "open", "visitor", demo, "shop-a").total_kopecks == 705297,
           "public demonstration uses three separate seats and the database template price");
    expect_row(db, "SELECT count(*)=1 AND sum(available)=3 FROM sessions WHERE demo_template_id=10",
               "demo quote must not reserve the independent seats");
}
void test_release_completed_quote(PGconn& db) {
    using booking::find_quote;
    using booking::issue_demo_quote;
    using booking::release_completed_quote;
    execute(
        db,
        "INSERT INTO sessions(id,studio,available,price_kopecks) VALUES (11,'repeat',3,200000)");
    for (const std::string terminal : {"succeeded", "canceled"}) {
        const std::string owner = "visitor-" + terminal;
        const auto first = issue_demo_quote(db, "repeat", owner, 11, 3);
        expect(!release_completed_quote(db, "repeat", owner, first, "shop-a"),
               "an unconfirmed selection cannot be released");
        booking::confirm(db, "repeat", owner, first, "shop-a",
                         [&](long long sum) { return pending(sum, owner); });
        expect(!release_completed_quote(db, "repeat", owner, first, "shop-a") &&
                   find_quote(db, "repeat", owner) == first,
               "pending payment stays current");
        const auto terminal_card = booking::check_payment(db, "repeat", owner, first, "shop-a",
                                                          [&](const std::string& id) {
                                                              auto payment = pending(600000, id);
                                                              payment.status = terminal;
                                                              return payment;
                                                          });
        expect(!release_completed_quote(db, "repeat", owner, first, "other-shop") &&
                   !release_completed_quote(db, "other-studio", owner, first, "shop-a") &&
                   !release_completed_quote(db, "repeat", "other-client", first, "shop-a") &&
                   find_quote(db, "repeat", owner) == first,
               "only the original context may release the selection");
        expect(release_completed_quote(db, "repeat", owner, first, "shop-a") &&
                   find_quote(db, "repeat", owner) == 0,
               "completed selection can be released");
        const auto second = issue_demo_quote(db, "repeat", owner, 11, 2);
        expect(second > 0 && second != first &&
                   !release_completed_quote(db, "repeat", owner, first, "shop-a") &&
                   find_quote(db, "repeat", owner) == second,
               "stale action cannot release a newer selection");
        const auto history = booking::order_card(db, "repeat", owner, first, "shop-a");
        expect(history.status == terminal_card.status && history.payment_id == owner &&
                   history.booked_seats == (terminal == "succeeded" ? 3 : 0) &&
                   history.total_kopecks == 600000 && history.reserved_seats == 0,
               "historic order, payment and booked seats remain intact");
    }
}

void test_replace_demo_quote(PGconn& db) {
    using booking::find_quote;
    using booking::issue_available_quote;
    execute(db,
            "INSERT INTO sessions(id,studio,available,price_kopecks) VALUES (12,'jury',3,200000)");
    const auto first = issue_available_quote(db, "jury", "judge", 12, 3, true);
    const auto pending_order =
        booking::confirm(db, "jury", "judge", first, "shop-a",
                         [](long long sum) { return pending(sum, "previous-demo"); });
    expect(pending_order.status == Status::pending, "original demo has a payable reservation");
    expect(issue_available_quote(db, "jury", "judge", 12, 3, false, first) == 0 &&
               issue_available_quote(db, "jury", "other", 12, 3, true, first) == 0 &&
               issue_available_quote(db, "unknown", "judge", 12, 3, true, first) == 0,
           "replacement is confined to the current demo visitor");
    expect(issue_available_quote(db, "jury", "judge", 12, 4, true, first) == 0 &&
               issue_available_quote(db, "jury", "judge", 999, 3, true, first) == 0 &&
               find_quote(db, "jury", "judge") == first,
           "unsatisfied replacement preserves selection");
    const auto second = issue_available_quote(db, "jury", "judge", 12, 2, true, first);
    expect(second > 0 && second != first &&
               issue_available_quote(db, "jury", "judge", 12, 2, true, first) == second &&
               find_quote(db, "jury", "judge") == second,
           "a repeated invitation selection reuses its result");
    const auto previous = booking::order_card(db, "jury", "judge", first, "shop-a");
    const auto current = booking::order_card(db, "jury", "judge", second, "shop-a");
    expect(previous.status == Status::pending && previous.payment_id == pending_order.payment_id &&
               previous.confirmation_url == pending_order.confirmation_url &&
               previous.reserved_seats == 3 && current.status == Status::quoted &&
               current.party_size == 2 && current.session_id != previous.session_id &&
               current.reserved_seats == 0,
           "the prior link and reservation remain valid beside the independent quote");
    expect_row(db, "SELECT count(*)=2 FROM sessions WHERE demo_template_id=12",
               "replays and rejected replacements create no extra sessions");
    const auto booked =
        booking::check_payment(db, "jury", "judge", first, "shop-a", [](const std::string& id) {
            auto p = pending(600000, id);
            p.status = "succeeded";
            return p;
        });
    expect(booked.status == Status::succeeded && booked.booked_seats == 3 &&
               find_quote(db, "jury", "judge") == second,
           "previous payment can finish independently");
}
void test_search_allowances(PGconn& setup) {
    using booking::allow_search;
    execute(setup, "CREATE SCHEMA quota_test; CREATE TABLE quota_test.search_daily_usage "
                   "(LIKE public.search_daily_usage INCLUDING ALL)");
    auto primary = connect();
    auto secondary = connect();
    for (auto* db : {primary.get(), secondary.get()})
        execute(*db, "SET search_path = quota_test; "
                     "SELECT set_config('TimeZone', CASE WHEN "
                     "EXTRACT(hour FROM statement_timestamp() AT TIME ZONE 'UTC') < 12 "
                     "THEN 'Etc/GMT+12' ELSE 'Pacific/Kiritimati' END, false)");
    expect(!allow_search(*primary, "", "visitor") && !allow_search(*primary, "pottery", ""),
           "empty identities cannot consume search allowances");
    execute(*primary, R"SQL(
        INSERT INTO search_daily_usage (utc_day,daily_slot,studio,owner_hash,owner_slot)
        SELECT (CURRENT_TIMESTAMP AT TIME ZONE 'UTC')::date-1, n, 'pottery',
               sha256(convert_to('visitor', 'UTF8')), n FROM generate_series(1,12) n
    )SQL");
    expect(allow_search(*primary, "pottery", "visitor") &&
               allow_search(*secondary, "pottery", "visitor"),
           "a new UTC day renews the allowance");
    expect_row(*primary, R"SQL(
        SELECT count(*)=2 AND bool_and(utc_day=(CURRENT_TIMESTAMP AT TIME ZONE 'UTC')::date
                                       AND utc_day<>CURRENT_DATE) FROM search_daily_usage
    )SQL",
               "expired usage is removed and admitted calls use the UTC day");

    const auto race = [&](const std::string& first_studio, const std::string& second_studio) {
        std::promise<void> start;
        auto gate = start.get_future().share();
        const auto request = [&](PGconn& connection, const std::string& studio) {
            expect(gate.wait_for(3s) == std::future_status::ready, "allowance race timed out");
            return allow_search(connection, studio, "visitor");
        };
        auto a = std::async(std::launch::async, [&] { return request(*primary, first_studio); });
        auto b = std::async(std::launch::async, [&] { return request(*secondary, second_studio); });
        start.set_value();
        return static_cast<int>(a.get()) + static_cast<int>(b.get());
    };
    for (int consumed = 2; consumed < 11; ++consumed)
        expect(allow_search(*primary, "pottery", "visitor"), "visitor still has an unused slot");
    expect(race("pottery", "pottery") == 1 && !allow_search(*secondary, "pottery", "visitor"),
           "competing requests cannot exceed the visitor's twelfth slot");
    expect(allow_search(*primary, "drawing", "visitor"),
           "visitors have separate studio allowances");
    expect_row(*primary, "SELECT count(*)=13 FROM search_daily_usage",
               "a declined visitor does not consume a global slot");
    execute(*primary, R"SQL(
        INSERT INTO search_daily_usage (utc_day,daily_slot,studio,owner_hash,owner_slot)
        SELECT (CURRENT_TIMESTAMP AT TIME ZONE 'UTC')::date,n,'fixture',sha256(convert_to(n::text,'UTF8')),1
        FROM generate_series(14,99) n
    )SQL");
    expect(race("studio-a", "studio-b") == 1 && !allow_search(*primary, "fresh", "new"),
           "all studios and independent connections share the hundredth slot");
    expect_row(*secondary, "SELECT count(*)=100 FROM search_daily_usage",
               "a full day has at most one hundred consumed slots");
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
        test_payment_lifecycle(*db);
        test_invalid_creation(*db);
        test_demo_sessions(*db);
        test_available_quotes(*db);
        test_release_completed_quote(*db);
        test_replace_demo_quote(*db);
        test_search_allowances(*db);
        test_local_search();
        test_search_gateway();
        test_web();
        test_yookassa();
        std::cout << "Order confirmation integration tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
