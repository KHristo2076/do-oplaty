#include "orders.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using Clock = std::chrono::steady_clock;
constexpr char studio[] = "measure";
constexpr char shop[] = "measure-test";
constexpr long long session = 1;

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Measures reservation, one status check and creation of the confirmed booking.
// The simulated provider responds immediately and a second check verifies idempotency.
double measure(PGconn& db, int trial) {
    const auto owner = "trial-" + std::to_string(trial);
    const auto order = booking::issue_available_quote(db, studio, owner, session, 3, true);
    require(order != 0, "could not issue quote");
    const auto payment = "payment-" + std::to_string(order);
    int creates = 0;
    int checks = 0;
    const auto begin = Clock::now();
    const auto pending = booking::confirm(db, studio, owner, order, shop, [&](long long total) {
        ++creates;
        require(total == 600000, "unexpected total");
        return booking::Payment{
            payment, "https://example.invalid/checkout", "pending", total, "RUB", shop};
    });
    const auto get = [&](const std::string& id) {
        ++checks;
        require(id == payment, "unexpected payment");
        return booking::Payment{payment, {}, "succeeded", 600000, "RUB", shop};
    };
    const auto booked = booking::check_payment(db, studio, owner, order, shop, get);
    const auto end = Clock::now();
    require(pending.status == booking::Status::pending && pending.reserved_seats == 3,
            "reservation was not created");
    require(booked.status == booking::Status::succeeded && booked.booked_seats == 3 &&
                booked.reserved_seats == 0,
            "booking did not confirm exactly three seats");
    const auto repeated = booking::check_payment(db, studio, owner, order, shop, get);
    require(repeated.status == booked.status && repeated.booked_seats == booked.booked_seats &&
                creates == 1 && checks == 1,
            "repeated verification changed the outcome");
    return std::chrono::duration<double, std::milli>(end - begin).count();
}
} // namespace

int main() {
    try {
        std::unique_ptr<PGconn, decltype(&PQfinish)> db(PQconnectdb(""), PQfinish);
        require(db && PQstatus(db.get()) == CONNECTION_OK, "measurement database unavailable");
        std::unique_ptr<PGresult, decltype(&PQclear)> seed(
            PQexec(db.get(), "INSERT INTO sessions(id,studio,available,price_kopecks) "
                             "VALUES (1,'measure',3,200000)"),
            PQclear);
        require(seed && PQresultStatus(seed.get()) == PGRES_COMMAND_OK, "could not seed session");
        std::array<double, 5> durations{};
        std::cout << std::fixed << std::setprecision(3)
                  << "criterion=business_value scope=confirm_to_check provider=local_stub"
                     " excludes=customer_wait,network,employee_effort\n";
        for (std::size_t i = 0; i < durations.size(); ++i) {
            durations[i] = measure(*db, static_cast<int>(i + 1));
            std::cout << "trial=" << i + 1 << " elapsed_ms=" << durations[i]
                      << " payment=succeeded booking_rows=1 booked_seats=3\n";
        }
        std::sort(durations.begin(), durations.end());
        std::cout << "correct=" << durations.size() << '/' << durations.size()
                  << " median_ms=" << durations[durations.size() / 2]
                  << " max_ms=" << durations.back() << '\n';
    } catch (const std::exception& error) {
        std::cerr << "Measurement failed: " << error.what() << '\n';
        return 1;
    }
}
