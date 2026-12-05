#include "web.hpp"

#include <atomic>
#include <httplib.h>
#include <memory>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <vector>

namespace {
void require(bool condition, const char* context) {
    if (!condition)
        throw std::runtime_error(context);
}

void expect_startup_failure(std::vector<std::string> settings) {
    const char* binary = std::getenv("DO_OPLATY_TEST_APP");
    const char* profile = std::getenv("LLVM_PROFILE_FILE");
    require(binary && *binary && profile, "instrumented application is available");
    settings.emplace_back("PATH=/usr/bin:/bin");
    settings.push_back("LLVM_PROFILE_FILE=" + std::string(profile));
    std::vector<char*> env;
    for (auto& value : settings)
        env.push_back(value.data());
    env.push_back(nullptr);
    char* args[] = {const_cast<char*>(binary), nullptr};
    pid_t pid;
    require(posix_spawn(&pid, binary, nullptr, nullptr, args, env.data()) == 0,
            "start application");
    int status = 0;
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1,
            "invalid configuration prevents application startup");
}

struct LocalServer {
    httplib::Server server;
    std::thread worker;
    ~LocalServer() {
        server.stop();
        if (worker.joinable())
            worker.join();
    }
};

std::string hidden(const std::string& html, const std::string& name) {
    const auto marker = "name='" + name + "' value='";
    const auto start = html.find(marker);
    require(start != std::string::npos, "missing form value");
    const auto pos = start + marker.size();
    return html.substr(pos, html.find('\'', pos) - pos);
}

struct Browser {
    std::string cookies, csrf, id;
    httplib::Headers headers(const std::string& origin) const {
        return {{"Cookie", cookies}, {"Origin", origin}};
    }
    httplib::Params form() const { return {{"csrf", csrf}, {"order_id", id}}; }
};

Browser open(httplib::Client& client, bool public_demo = false, bool search_page = false) {
    const auto response = client.Get("/");
    require(response && response->status == 200 &&
                response->body.find("Керамика для семьи") != std::string::npos,
            "open studio page");
    if (search_page)
        require(response->body.find("Хочу на керамику втроём") != std::string::npos &&
                    response->body.find("action='/choose'") != std::string::npos &&
                    response->body.find("order_id") == std::string::npos,
                "first visit offers both search and manual choice");
    else
        require(response->body.find("6 000 ₽") != std::string::npos, "quoted price");
    require(response->get_header_value("Referrer-Policy") == "same-origin",
            "browser can send own origin on form submission");
    if (public_demo && !search_page)
        require(response->body.find("Тестовый магазин ЮKassa") != std::string::npos &&
                    response->body.find("реквизиты тестовой карты") != std::string::npos,
                "public checkout identifies its test store before confirmation");
    Browser browser{"", hidden(response->body, "csrf"),
                    search_page ? "" : hidden(response->body, "order_id")};
    for (const auto& [key, value] : response->headers) {
        if (key != "Set-Cookie")
            continue;
        require((value.find("; Secure") != std::string::npos) == public_demo &&
                    value.starts_with("__Host-") == public_demo,
                "cookie scope matches the configured transport");
        if (!browser.cookies.empty())
            browser.cookies += "; ";
        browser.cookies += value.substr(0, value.find(';'));
        require(value.find("HttpOnly") != std::string::npos &&
                    value.find("SameSite=Strict") != std::string::npos,
                "browser ownership cookie attributes");
    }
    return browser;
}

void test_second_studio(const Browser& original) {
    constexpr auto origin = "https://jury.example.test";
    constexpr auto shop = "second-test-shop";
    LocalServer app;
    std::atomic<int> creates = 0;
    booking::configure_web(
        app.server, shop,
        [&](long long amount, long long id) {
            require(amount == 69134, "second studio's two seats are priced by its session");
            ++creates;
            return booking::Payment{"second-" + std::to_string(id),
                                    "https://example.invalid/second",
                                    "pending",
                                    amount,
                                    "RUB",
                                    shop};
        },
        [&](const std::string& id) {
            return booking::Payment{id, {}, "succeeded", 69134, "RUB", shop};
        },
        origin, booking::interpret_local, {"glina-2", 891002, "Студия <Глина> & Свет"});
    const int port = app.server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind second studio");
    app.worker = std::thread([&] { app.server.listen_after_bind(); });
    app.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    client.set_default_headers({{"Host", "jury.example.test"}, {"Cookie", original.cookies}});
    auto visitor = open(client, true, true);
    require(visitor.cookies.find("__Host-do_oplaty_owner_glina-2=") != std::string::npos &&
                visitor.cookies.find("__Host-do_oplaty_csrf_glina-2=") != std::string::npos,
            "second studio has its own cookie namespace");
    client.set_default_headers({{"Host", "jury.example.test"}});
    visitor.cookies += "; " + original.cookies;
    const auto headers = visitor.headers(origin);
    const auto page = [&] {
        auto result = client.Get("/", headers);
        require(result && result->status == 200 &&
                    result->body.find("Студия &lt;Глина&gt; &amp; Свет") != std::string::npos &&
                    result->body.find("Студия Круг") == std::string::npos,
                "second studio name is safely rendered in each state");
        return result->body;
    };
    require(page().find("action='/search'") != std::string::npos,
            "foreign cookies do not open the original order");
    auto invalid = client.Post("/check", headers,
                               httplib::Params{{"order_id", original.id}, {"csrf", visitor.csrf}});
    require(invalid && invalid->status == 404,
            "second studio cannot retrieve the original payment");
    auto search =
        client.Post("/search", headers,
                    httplib::Params{{"csrf", visitor.csrf}, {"query", "Хочу на керамику вдвоём"}});
    require(search && search->status == 303, "find second studio's session");
    const auto card = page();
    visitor.id = hidden(card, "order_id");
    require(visitor.id != original.id && card.find("691,34 ₽") != std::string::npos &&
                card.find("2 участника") != std::string::npos && creates == 0,
            "second studio displays its own quote");
    auto confirm = client.Post("/confirm", headers, visitor.form());
    require(confirm && confirm->status == 303 &&
                page().find("Ожидаем оплату") != std::string::npos && creates == 1,
            "second studio payment");
    auto check = client.Post("/check", headers, visitor.form());
    require(check && check->status == 303 &&
                page().find("Запись подтверждена") != std::string::npos,
            "second studio booking");
}

// Emulate the approved TLS proxy over loopback and complete two independent
// reservations. Both browsers keep their own cookies, order and three seats.
void test_public_routes() {
    constexpr auto shop = "jury-test-shop";
    const std::string origin = "https://jury.example.test";
    LocalServer app;
    std::atomic<int> creates = 0;
    booking::configure_web(
        app.server, shop,
        [&](long long amount, long long id) {
            require(amount == 600000, "jury quote amount");
            ++creates;
            return booking::Payment{"jury-" + std::to_string(id),
                                    "https://example.invalid/test-payment",
                                    "pending",
                                    amount,
                                    "RUB",
                                    shop};
        },
        [&](const std::string& id) {
            return booking::Payment{id, {}, "succeeded", 600000, "RUB", shop};
        },
        "https://JURY.EXAMPLE.TEST:443");
    const int port = app.server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind public proxy fixture on loopback");
    app.worker = std::thread([&] { app.server.listen_after_bind(); });
    app.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    auto rejected = client.Get("/", httplib::Headers{{"X-Forwarded-Host", "jury.example.test"},
                                                     {"X-Forwarded-Proto", "https"}});
    require(rejected && rejected->status == 403, "forwarded headers cannot select public origin");
    client.set_default_headers({{"Host", "jury.example.test"}});
    const auto first = open(client, true);
    const auto second = open(client, true);
    require(first.id != second.id, "each juror gets an independent quote");
    const auto foreign =
        client.Post("/confirm", first.headers("http://jury.example.test"), first.form());
    require(foreign && foreign->status == 403 && creates == 0,
            "public form requires exact HTTPS origin");
    for (const auto& visitor : {first, second}) {
        auto confirmed = client.Post("/confirm", visitor.headers(origin), visitor.form());
        require(confirmed && confirmed->status == 303, "confirm isolated jury quote");
        auto card = client.Get("/", visitor.headers(origin));
        require(card && card->status == 200 && hidden(card->body, "order_id") == visitor.id &&
                    card->body.find("В резерве мест: 3") != std::string::npos,
                "independent three-seat reservations");
        auto checked = client.Post("/check", visitor.headers(origin), visitor.form());
        auto paid = client.Get("/", visitor.headers(origin));
        require(checked && checked->status == 303 && paid &&
                    paid->body.find("Запись подтверждена") != std::string::npos,
                "independent completed order");
    }
    require(creates == 2, "one provider creation per browser");
    test_second_studio(first);
}

void test_search_routes() {
    constexpr auto shop = "search-fixture";
    constexpr auto origin = "https://find.example.test";
    LocalServer app;
    std::atomic<int> queries = 0, creates = 0;
    booking::configure_web(
        app.server, shop,
        [&](long long amount, long long id) {
            ++creates;
            return booking::Payment{"search-" + std::to_string(id),
                                    "https://example.invalid/checkout",
                                    "pending",
                                    amount,
                                    "RUB",
                                    shop};
        },
        [&](const std::string& id) {
            return booking::Payment{id, {}, "succeeded", 600000, "RUB", shop};
        },
        origin,
        [&](const std::string& query) {
            ++queries;
            if (query == "Сбой")
                throw std::runtime_error("fixture");
            return booking::interpret_local(query);
        });
    const int port = app.server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind search fixture");
    app.worker = std::thread([&] { app.server.listen_after_bind(); });
    app.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    client.set_default_headers({{"Host", "find.example.test"}});
    auto visitor = open(client, true, true);
    const auto headers = visitor.headers(origin);
    const auto search = [&](const std::string& text) {
        auto res = client.Post("/search", headers,
                               httplib::Params{{"csrf", visitor.csrf}, {"query", text}});
        require(res && res->status == 303, "search redirects without input in URL");
        return res->get_header_value("Location");
    };
    auto csrf = client.Post("/search", headers,
                            httplib::Params{{"csrf", "bad"}, {"query", "керамика втроём"}});
    require(csrf && csrf->status == 403, "search requires CSRF token");
    for (const std::string& q :
         {std::string(481, 'x'), std::string("a\nb"), std::string(1, char(0xff))})
        require(search(q) == "/?search=input", "invalid query is rejected");
    require(queries == 0 && creates == 0, "invalid requests have no side effects");
    require(search("Хочу на керамику") == "/?search=clarify", "ask for group size");
    require(search("Хочу на керамику вчетвером") == "/?search=full",
            "catalog checks actual capacity");
    require(search("Сбой") == "/?search=manual", "failed search keeps manual choice");
    auto manual_page = client.Get("/?search=manual", headers);
    require(manual_page && manual_page->body.find("Выберите занятие вручную") != std::string::npos,
            "manual fallback visible");
    require(search("Хочу на керамику втроём") == "/", "matching quote");
    auto quote = client.Get("/", headers);
    require(quote && quote->body.find("6 000 ₽") != std::string::npos &&
                quote->body.find("3 участника") != std::string::npos && creates == 0,
            "only quote created");
    visitor.id = hidden(quote->body, "order_id");
    const auto count = queries.load();
    auto confirm = client.Post("/confirm", headers, visitor.form());
    require(confirm && confirm->status == 303 && creates == 1, "explicit consent creates payment");
    require(search("Сбой") == "/" && queries == count,
            "existing order bypasses repeated interpretation");
    auto pending = client.Get("/", headers);
    require(pending && pending->body.find("Ожидаем оплату") != std::string::npos &&
                hidden(pending->body, "order_id") == visitor.id,
            "return to pending order");
    auto check = client.Post("/check", headers, visitor.form());
    auto paid = client.Get("/", headers);
    require(check && check->status == 303 && paid &&
                paid->body.find("Запись подтверждена") != std::string::npos,
            "return to paid order");
    const auto other = open(client, true, true);
    auto choose = [&](const std::string& size) {
        return client.Post("/choose", other.headers(origin),
                           httplib::Params{{"party_size", size}, {"csrf", other.csrf}});
    };
    auto out_of_range = choose("4");
    require(out_of_range && out_of_range->status == 400, "manual group range");
    auto single = choose("1");
    auto one = client.Get("/", other.headers(origin));
    require(single && single->status == 303 && one &&
                one->body.find("2 000 ₽") != std::string::npos &&
                one->body.find("1 участник</dd>") != std::string::npos && creates == 1 &&
                queries == count,
            "manual selection is priced from the catalog without payment or interpretation");
}

void test_limited_search_routes() {
    using Action = booking::Selection::Action;
    constexpr auto origin = "https://book.example.test";
    constexpr auto shop = "search-limit-fixture";
    const std::string natural =
        "Можно ли 5 декабря в 17:00 заняться лепкой всей семьёй из трёх человек?";
    require(booking::interpret_local(natural).action != Action::search,
            "fixture exercises a distinct search capability");
    std::atomic<int> interpreted = 0, created = 0;
    LocalServer app;
    booking::configure_web(
        app.server, shop,
        [&](long long amount, long long id) {
            ++created;
            return booking::Payment{"limited-" + std::to_string(id),
                                    "https://example.invalid/checkout",
                                    "pending",
                                    amount,
                                    "RUB",
                                    shop};
        },
        [&](const std::string& id) {
            return booking::Payment{id, {}, "succeeded", 600000, "RUB", shop};
        },
        origin,
        [&](const std::string& query) -> booking::Selection {
            ++interpreted;
            if (query == natural)
                return {Action::search, 3};
            if (query == "Хочу на керамику вдвоём")
                return {Action::clarify};
            if (query == "Хочу на керамику втроём")
                return {Action::unavailable};
            throw std::runtime_error("unavailable fixture");
        },
        {}, true);
    const int port = app.server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind metered search fixture");
    app.worker = std::thread([&] { app.server.listen_after_bind(); });
    app.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    client.set_default_headers({{"Host", "book.example.test"}});
    const auto search = [&](const Browser& owner, const std::string& text) {
        auto result = client.Post("/search", owner.headers(origin),
                                  httplib::Params{{"csrf", owner.csrf}, {"query", text}});
        require(result && result->status == 303, "metered search redirects");
        return result->get_header_value("Location");
    };
    auto first = open(client, true, true);
    require(search(first, natural) == "/" && interpreted == 1 && created == 0,
            "interpret more complex request once");
    auto quote = client.Get("/", first.headers(origin));
    require(quote && quote->body.find("6 000 ₽") != std::string::npos,
            "price is determined from catalog");
    first.id = hidden(quote->body, "order_id");
    auto confirm = client.Post("/confirm", first.headers(origin), first.form());
    auto check = client.Post("/check", first.headers(origin), first.form());
    require(confirm && confirm->status == 303 && check && check->status == 303 &&
                search(first, natural) == "/" && interpreted == 1 && created == 1,
            "payment and repeat search use the stored order");

    const auto capped = open(client, true, true);
    require(search(capped, std::string(481, 'x')) == "/?search=input" && interpreted == 1,
            "invalid input is free");
    require(search(capped, "Хочу на керамику вдвоём") == "/?search=clarify",
            "honor requested clarification");
    require(search(capped, "Хочу на керамику втроём") == "/?search=none",
            "honor unsupported request");
    require(search(capped, "Незнакомая фраза") == "/?search=manual" && interpreted == 4,
            "manual choice after callback error");
    require(search(capped, natural) == "/?search=manual" && interpreted == 4,
            "over-limit unknown request stays manual");
    require(search(capped, "Хочу на керамику вдвоём") == "/" && interpreted == 4,
            "over-limit known request resolves locally");
    auto local = client.Get("/", capped.headers(origin));
    require(local && local->body.find("4 000 ₽") != std::string::npos,
            "fallback quote comes from catalog");

    const auto retry = open(client, true, true);
    require(search(retry, "Керамика для троих") == "/" && interpreted == 5 && created == 1,
            "known request recovers from callback exception without a payment");
}
} // namespace

// Exercise the real HTTP handlers against the temporary database. Only the two
// payment callbacks are substituted, so fixture URLs never receive traffic.
void test_web() {
    expect_startup_failure({});
    expect_startup_failure(
        {"YOOKASSA_MCP_TOKEN=fixture", "YOOKASSA_SHOP_ID=fixture", "DO_OPLATY_PORT=invalid"});
    for (const auto* invalid :
         {"http://jury.example.test", "https://jury.example.test/path",
          "https://user@jury.example.test", "https://jury.example.test:99999"})
        expect_startup_failure({"YOOKASSA_MCP_TOKEN=fixture", "YOOKASSA_SHOP_ID=fixture",
                                "DO_OPLATY_PUBLIC_ORIGIN=" + std::string(invalid)});
    for (const auto* invalid :
         {"DO_OPLATY_SESSION_ID=0", "DO_OPLATY_SESSION_ID=xx", "DO_OPLATY_STUDIO=invalid/slug",
          "DO_OPLATY_STUDIO_NAME= ", "DO_OPLATY_SEARCH_ENDPOINT=https://search.example.invalid"})
        expect_startup_failure({"YOOKASSA_MCP_TOKEN=fixture", "YOOKASSA_SHOP_ID=fixture", invalid});
    std::unique_ptr<PGconn, decltype(&PQfinish)> db(PQconnectdb(""), PQfinish);
    require(db && PQstatus(db.get()) == CONNECTION_OK &&
                std::string_view(PQhost(db.get())).starts_with("/tmp/do-oplaty-pg."),
            "route tests require temporary database");
    std::unique_ptr<PGresult, decltype(&PQclear)> seed(
        PQexec(db.get(), "INSERT INTO sessions (id,studio,available,price_kopecks) "
                         "VALUES(891001,'krug',3,200000),(891002,'glina-2',3,34567)"),
        PQclear);
    require(seed && PQresultStatus(seed.get()) == PGRES_COMMAND_OK, "seed web session");
    std::atomic<int> creates = 0, checks = 0;
    std::atomic<long long> provider_order = 0;
    std::atomic<bool> response_lost = false;
    const booking::Payment payment{
        "web-test-payment", "https://example.invalid/checkout?x=1&y=2", "pending", 600000, "RUB",
        "web-test-shop"};
    LocalServer app;
    booking::configure_web(
        app.server, "web-test-shop",
        [&](long long total, long long order_id) {
            provider_order = order_id;
            require(total == 600000, "quoted price reaches provider");
            ++creates;
            if (response_lost)
                throw std::runtime_error("lost provider response");
            return payment;
        },
        [&](const std::string& id) {
            require(id == payment.id, "verified saved payment");
            auto reply = payment;
            if (++checks > 1)
                reply.status = "succeeded";
            return reply;
        });
    const int port = app.server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind loopback test server");
    app.worker = std::thread([&] { app.server.listen_after_bind(); });
    app.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    const auto user = open(client);
    const auto other = open(client);
    require(user.id != other.id, "independent browser identities");
    const auto headers = user.headers(origin);
    const auto post = [&](const std::string& path, const httplib::Headers& h,
                          const httplib::Params& form, int code) {
        const auto response = client.Post(path, h, form);
        require(response && response->status == code, "unexpected form status");
        return response->get_header_value("Location");
    };
    const auto body = [&](const std::string& path, const httplib::Headers& h) {
        const auto response = client.Get(path, h);
        require(response && response->status == 200, "web read failed");
        return response->body;
    };
    const auto host = client.Get("/", httplib::Headers{{"Host", "other.invalid"}});
    require(host && host->status == 403, "wrong host refused");
    const auto styles = client.Get("/card.css", headers);
    require(styles && styles->status == 200 &&
                styles->get_header_value("Content-Type") == "text/css; charset=utf-8" &&
                styles->body.find(".card") != std::string::npos,
            "card stylesheet is served as CSS");
    post("/confirm", user.headers("https://other.invalid"), user.form(), 403);
    post("/confirm", headers, {{"order_id", user.id}, {"csrf", "incorrect"}}, 403);
    post("/confirm", headers, {{"order_id", "invalid"}, {"csrf", user.csrf}}, 400);
    post("/confirm", other.headers(origin), {{"order_id", user.id}, {"csrf", other.csrf}}, 404);
    require(creates == 0, "invalid forms have no side effects");
    require(post("/confirm", headers, user.form(), 303) == "/", "confirm redirects home");
    post("/confirm", headers, user.form(), 303);
    require(creates == 1 && std::to_string(provider_order.load()) == user.id,
            "single create for displayed order after double POST");
    auto pending = body("/", headers);
    require(pending.find("Ожидаем оплату") != std::string::npos &&
                pending.find("В резерве мест: 3") != std::string::npos &&
                pending.find("checkout?x=1&amp;y=2") != std::string::npos &&
                hidden(pending, "order_id") == user.id,
            "pending card with saved URL, seats and order");
    auto denied = post("/confirm", other.headers(origin), other.form(), 303);
    auto full = body(denied, other.headers(origin));
    require(full.find("Свободных мест уже недостаточно") != std::string::npos &&
                full.find("Подтвердить заказ") == std::string::npos,
            "sold-out quote after redirect");
    const auto checked = post("/check", headers, user.form(), 303);
    require(body(checked, headers).find("Статус оплаты проверен") != std::string::npos,
            "pending check");
    post("/check", headers, user.form(), 303);
    post("/check", headers, user.form(), 303);
    const auto paid = body("/", headers);
    require(paid.find("Запись подтверждена") != std::string::npos &&
                paid.find("Оплачено") != std::string::npos &&
                paid.find("checkout?") == std::string::npos && checks == 2,
            "terminal card remains paid without more provider calls");
    seed.reset(PQexec(db.get(), "UPDATE sessions SET available=3 WHERE id=891001"));
    require(seed && PQresultStatus(seed.get()) == PGRES_COMMAND_OK,
            "prepare available seats for reconciliation");
    response_lost = true;
    post("/confirm", other.headers(origin), other.form(), 303);
    const auto unknown = body("/", other.headers(origin));
    require(unknown.find("3 места остаются в резерве. Студия уточняет статус платежа.") !=
                    std::string::npos &&
                unknown.find("Проверить оплату") == std::string::npos &&
                unknown.find("Обновить карточку") != std::string::npos &&
                body("/", other.headers(origin)) == unknown && creates == 2 && checks == 2,
            "an unknown payment keeps reserved seats and offers a read-only refresh");
    test_public_routes();
    test_search_routes();
    test_limited_search_routes();
}
