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

constexpr auto session_date = "2026-12-05";

std::string control(const std::string& page, const std::string& id) {
    const auto at = page.find("id='" + id + "'");
    require(at != std::string::npos, "expected form control ID");
    const auto start = page.rfind('<', at);
    return page.substr(start, page.find('>', at) - start + 1);
}

std::string manual_error(httplib::Client& client, const httplib::Headers& headers,
                         const httplib::Params& fields) {
    auto res = client.Post("/choose", headers, fields);
    require(res && res->status == 422 && !res->has_header("Location") &&
                res->get_header_value("Content-Type") == "text/html; charset=utf-8" &&
                res->body.find("action='/choose'") != std::string::npos,
            "invalid manual values render the editable form without a redirect");
    return res->body;
}

void require_field_error(const std::string& page, const std::string& id) {
    const auto tag = control(page, id);
    const auto error_id = id + "-error";
    require(tag.find("aria-invalid='true'") != std::string::npos &&
                tag.find(error_id) != std::string::npos &&
                page.find("id='" + error_id + "'") != std::string::npos,
            "invalid input refers to its field error");
}

std::string search_response(httplib::Client& client, const httplib::Headers& headers,
                            const httplib::Params& params, int status) {
    const auto result = client.Post("/search", headers, params);
    if (!result || result->status != status) {
        std::string query;
        for (const auto& [key, value] : params)
            if (key == "query")
                query = value;
        throw std::runtime_error("expected search status " + std::to_string(status) + ", got " +
                                 std::to_string(result ? result->status : 0) + " for: " + query);
    }
    if (status == 303)
        return result->get_header_value("Location");
    require(!result->has_header("Location") &&
                result->get_header_value("Content-Type") == "text/html; charset=utf-8" &&
                result->body.find("class='notice search-result' role='status'") !=
                    std::string::npos,
            "search feedback is rendered directly without putting text in a URL");
    return result->body;
}

struct Browser {
    std::string cookies, csrf, id;
    httplib::Headers headers(const std::string& origin) const {
        return {{"Cookie", cookies}, {"Origin", origin}};
    }
    httplib::Params form() const { return {{"csrf", csrf}, {"order_id", id}}; }
};

Browser open(httplib::Client& client, bool public_demo = false, bool search_page = false,
             const std::string& path = "/") {
    const auto response = client.Get(path);
    require(response && response->status == 200, "open studio page");
    if (search_page)
        require((response->body.find("Хочу на керамику втроём") != std::string::npos) ==
                        (path != "/welcome") &&
                    response->body.find("action='/choose'") != std::string::npos &&
                    response->body.find("order_id") == std::string::npos,
                "first visit offers both search and manual choice");
    else
        require(response->body.find("Керамика для семьи") != std::string::npos &&
                    response->body.find("6 000 ₽") != std::string::npos,
                "quoted session and price");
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

// Opening an invitation displays search even when the owner still has an unpaid
// order. Moving the active pointer must not repoint callbacks or cancel that order.
void test_welcome(httplib::Client& client, const std::string& origin,
                  std::atomic<bool>& wait_payment) {
    auto visitor = open(client, true, true, "/welcome");
    const auto headers = visitor.headers(origin);
    const auto body = [&](const std::string& path) {
        auto result = client.Get(path, headers);
        require(result && result->status == 200, "read invitation or saved order");
        return result->body;
    };
    const auto post = [&](const std::string& path, const httplib::Params& params) {
        auto result = client.Post(path, headers, params);
        require(result && result->status == 303, "redirect after booking form");
        return result->get_header_value("Location");
    };
    require(hidden(body("/welcome"), "replace_current") == "0", "first invitation is a new search");
    const httplib::Params first_query{
        {"csrf", visitor.csrf}, {"query", "Хочу на керамику втроём"}, {"replace_current", "0"}};
    require(post("/search", first_query) == "/", "select first quote from invitation");
    visitor.id = hidden(body("/"), "order_id");
    require(post("/confirm", visitor.form()) == "/", "first order gets a payment");
    const auto pending = body("/");
    const auto old_url = "/order?order_id=" + visitor.id;
    require(pending.find("Ожидаем оплату") != std::string::npos &&
                pending.find("href='/welcome'") != std::string::npos,
            "pending card opens search");
    const auto welcome = body("/welcome?replace_current=999999");
    require(welcome.find("action='/search'") != std::string::npos &&
                welcome.find("action='/choose'") != std::string::npos &&
                welcome.find("href='" + old_url + "'") == std::string::npos &&
                control(welcome, "query").find("placeholder=") == std::string::npos &&
                welcome.find("Керамика для семьи · 5 декабря, 17:00 МСК") == std::string::npos &&
                control(welcome, "session-date").find("type='date'") != std::string::npos &&
                control(welcome, "session-date").find("name='session_date'") != std::string::npos &&
                welcome.find("for='session-date'") != std::string::npos &&
                control(welcome, "party").find("type='text'") != std::string::npos &&
                control(welcome, "party").find("inputmode='numeric'") != std::string::npos &&
                control(welcome, "party").find("name='party_size'") != std::string::npos &&
                welcome.find("for='party'") != std::string::npos &&
                welcome.find("<details class='manual-choice'><summary>Выбрать вручную</summary>") !=
                    std::string::npos &&
                hidden(welcome, "replace_current") == visitor.id,
            "invitation opens a blank search with optional manual choice");
    auto error = search_response(
        client, headers,
        {{"csrf", visitor.csrf}, {"query", "Хочу на керамику"}, {"replace_current", visitor.id}},
        422);
    require(error.find("Сколько человек будет на занятии?") != std::string::npos &&
                error.find("value='Хочу на керамику'") != std::string::npos &&
                hidden(error, "replace_current") == visitor.id,
            "clarification retains editable text and the active invitation");
    const auto invalid = manual_error(client, headers,
                                      {{"csrf", visitor.csrf},
                                       {"session_date", session_date},
                                       {"party_size", "4"},
                                       {"replace_current", visitor.id}});
    require_field_error(invalid, "party");
    require(hidden(invalid, "replace_current") == visitor.id &&
                invalid.find("<details class='manual-choice' open") != std::string::npos &&
                control(invalid, "session-date").find("value='2026-12-05'") != std::string::npos &&
                hidden(body("/"), "order_id") == visitor.id,
            "failed manual replacement reopens the calendar and retains the current quote");
    require(post("/search", {{"csrf", visitor.csrf}, {"query", "Хочу на керамику вдвоём"}}) ==
                    "/" &&
                hidden(body("/"), "order_id") == visitor.id,
            "ordinary search preserves pending quote");
    const httplib::Params second{{"csrf", visitor.csrf},
                                 {"session_date", session_date},
                                 {"party_size", "2"},
                                 {"replace_current", visitor.id}};
    require(post("/choose", second) == "/", "replace on explicit valid choice");
    const auto next = body("/");
    const auto next_id = hidden(next, "order_id");
    require(next_id != visitor.id && next.find("4 000 ₽") != std::string::npos &&
                post("/choose", second) == "/" && hidden(body("/"), "order_id") == next_id,
            "stale form leaves new quote in place");
    require(body(old_url).find("Ожидаем оплату") != std::string::npos &&
                post("/confirm", visitor.form()) == old_url,
            "confirming the previous card returns to its own payment");
    wait_payment = true;
    const auto checked = post("/check", visitor.form());
    require(checked == old_url + "&notice=checked" &&
                body(checked).find("Статус оплаты проверен") != std::string::npos,
            "previous pending check renders its own notice");
    wait_payment = false;
    require(post("/check", visitor.form()) == old_url &&
                body(old_url).find("Запись подтверждена") != std::string::npos &&
                body("/").find("Подтвердить заказ") != std::string::npos &&
                hidden(body("/"), "order_id") == next_id,
            "previous booking can complete independently of the new quote");
}

void test_search_routes() {
    constexpr auto shop = "search-fixture";
    constexpr auto origin = "https://find.example.test";
    LocalServer app;
    std::atomic<int> queries = 0, creates = 0;
    std::atomic<bool> canceled = false, wait_payment = false;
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
            return booking::Payment{
                id,     {},    wait_payment ? "pending" : (canceled ? "canceled" : "succeeded"),
                600000, "RUB", shop};
        },
        origin,
        [&](const std::string& query) {
            ++queries;
            if (query.ends_with("Сбой"))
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
    const auto search = [&](const std::string& text, int status = 303) {
        return search_response(client, headers, {{"csrf", visitor.csrf}, {"query", text}}, status);
    };
    auto csrf = client.Post("/search", headers,
                            httplib::Params{{"csrf", "bad"}, {"query", "керамика втроём"}});
    require(csrf && csrf->status == 403, "search requires CSRF token");
    for (const std::string& q :
         {std::string(481, 'x'), std::string("a\nb"), std::string(1, char(0xff))}) {
        const auto invalid = search(q, 422);
        require(invalid.find("Введите короткий запрос") != std::string::npos &&
                    invalid.find(q) == std::string::npos,
                "invalid input is rejected and omitted");
    }
    require(queries == 0 && creates == 0, "invalid requests have no side effects");
    require(search("Хочу на керамику", 422).find("value='Хочу на керамику'") != std::string::npos,
            "clarification retains submitted text");
    require(search("Хочу на керамику вчетвером", 422).find("недостаточно свободных мест") !=
                std::string::npos,
            "catalog checks actual capacity");
    const auto failure = search("Сбой", 503);
    require(failure.find("Сервис поиска временно недоступен") != std::string::npos &&
                failure.find("action='/choose'") != std::string::npos,
            "failed search keeps manual choice");
    const std::string markup = R"(Керамика <семья> & "утро" 'зал')";
    const auto escaped = search(markup, 422);
    require(escaped.find("value='Керамика &lt;семья&gt; &amp; &quot;утро&quot; &#39;зал&#39;'") !=
                    std::string::npos &&
                escaped.find(markup) == std::string::npos,
            "editable text is escaped in its attribute");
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
    const auto archived_url = "/order?order_id=" + visitor.id;
    const auto previous_url = "/?previous=" + visitor.id;
    require(pending->body.find("href='" + archived_url + "'") != std::string::npos &&
                pending->body.find("action='/start'") == std::string::npos,
            "pending order has a permalink and no restart");
    auto refused = client.Post("/start", headers, visitor.form());
    auto kept = client.Get("/", headers);
    require(refused && refused->status == 303 && refused->get_header_value("Location") == "/" &&
                kept && hidden(kept->body, "order_id") == visitor.id,
            "pending attempt cannot be released");
    auto check = client.Post("/check", headers, visitor.form());
    auto paid = client.Get("/", headers);
    require(check && check->status == 303 && paid &&
                paid->body.find("Запись подтверждена") != std::string::npos,
            "return to paid order");
    require(paid->body.find("action='/start'") != std::string::npos &&
                paid->body.find("Начать новую запись") != std::string::npos,
            "paid card offers the next booking");
    auto bad_csrf = client.Post("/start", headers,
                                httplib::Params{{"order_id", visitor.id}, {"csrf", "wrong"}});
    require(bad_csrf && bad_csrf->status == 403, "starting another booking requires consent token");
    const auto other = open(client, true, true);
    auto foreign = client.Get(archived_url, other.headers(origin));
    auto masked = client.Get(previous_url, other.headers(origin));
    require(foreign && foreign->status == 404 && masked && masked->status == 200 &&
                masked->body.find("class='return-link'") == std::string::npos,
            "historical links are private");
    const auto other_headers = other.headers(origin);
    const auto choice = [&](const std::string& date, const std::string& size) {
        return httplib::Params{{"csrf", other.csrf}, {"session_date", date}, {"party_size", size}};
    };
    for (const auto* date : {"", "2026-12-23"}) {
        auto page = manual_error(client, other_headers, choice(date, "2"));
        require_field_error(page, "session-date");
        require(control(page, "party").find("value='2'") != std::string::npos &&
                    control(page, "party").find("aria-invalid='true'") == std::string::npos,
                "date error keeps a valid group size");
    }
    for (const auto* size : {"", "4", "1.5", "двое"}) {
        auto page = manual_error(client, other_headers, choice(session_date, size));
        require_field_error(page, "party");
        require(control(page, "session-date").find("value='2026-12-05'") != std::string::npos &&
                    control(page, "session-date").find("aria-invalid='true'") == std::string::npos,
                "party error keeps a valid session date");
    }
    const auto empty = manual_error(client, other_headers, choice("", ""));
    require_field_error(empty, "session-date");
    require_field_error(empty, "party");
    auto single = client.Post("/choose", other_headers, choice(session_date, "1"));
    auto one = client.Get("/", other.headers(origin));
    require(single && single->status == 303 && one &&
                one->body.find("2 000 ₽") != std::string::npos &&
                one->body.find("1 участник</dd>") != std::string::npos && creates == 1 &&
                queries == count,
            "manual selection is priced from the catalog without payment or interpretation");
    auto released = client.Post("/start", headers, visitor.form());
    require(released && released->status == 303 &&
                released->get_header_value("Location") == previous_url,
            "release completed order and redirect to search");
    auto restart = client.Get(previous_url, headers);
    require(restart && restart->body.find("action='/search'") != std::string::npos &&
                restart->body.find("class='return-link' href='" + archived_url + "'") !=
                    std::string::npos &&
                hidden(restart->body, "previous") == visitor.id,
            "new search links back to authorized paid booking");
    const auto invalid_search = search_response(
        client, headers, {{"csrf", visitor.csrf}, {"previous", visitor.id}, {"query", ""}}, 422);
    require(hidden(invalid_search, "previous") == visitor.id &&
                invalid_search.find("class='return-link' href='" + archived_url + "'") !=
                    std::string::npos,
            "search feedback preserves the authorized previous booking");
    const auto foreign_search = search_response(
        client, headers,
        {{"csrf", visitor.csrf}, {"previous", hidden(one->body, "order_id")}, {"query", ""}}, 422);
    require(foreign_search.find("class='return-link'") == std::string::npos,
            "search feedback does not link another owner's archived booking");
    const auto retry_page = manual_error(client, headers,
                                         {{"csrf", visitor.csrf},
                                          {"previous", visitor.id},
                                          {"session_date", session_date},
                                          {"party_size", ""}});
    require_field_error(retry_page, "party");
    require(hidden(retry_page, "previous") == visitor.id &&
                retry_page.find("class='return-link' href='" + archived_url + "'") !=
                    std::string::npos,
            "previous order remains accessible from the editable manual form");
    auto historic = client.Get(archived_url, headers);
    require(historic && historic->body.find("Запись подтверждена") != std::string::npos &&
                historic->body.find("action='/start'") == std::string::npos &&
                historic->body.find("Вернуться к поиску") != std::string::npos,
            "paid card survives release");
    auto next_quote = client.Post("/choose", headers,
                                  httplib::Params{{"csrf", visitor.csrf},
                                                  {"previous", visitor.id},
                                                  {"session_date", session_date},
                                                  {"party_size", "3"}});
    auto next = client.Get("/", headers);
    require(next_quote && next_quote->status == 303 && next && next->status == 200,
            "begin a distinct quote");
    auto next_id = hidden(next->body, "order_id");
    require(next_id != visitor.id, "new order has its own ID");
    auto replay = client.Post("/start", headers, visitor.form());
    auto still_current = client.Get("/", headers);
    historic = client.Get(archived_url, headers);
    require(replay && replay->status == 303 && replay->get_header_value("Location") == "/" &&
                still_current && hidden(still_current->body, "order_id") == next_id && historic &&
                historic->body.find("К текущей записи") != std::string::npos &&
                historic->body.find("action='/start'") == std::string::npos && creates == 1,
            "replaying the old start cannot remove the replacement order or book more seats");
    visitor.id = next_id;
    canceled = true;
    auto confirmed_again = client.Post("/confirm", headers, visitor.form());
    auto canceled_again = client.Post("/check", headers, visitor.form());
    const auto cancel_card = client.Get("/", headers);
    auto cancel_start = client.Post("/start", headers, visitor.form());
    require(
        confirmed_again && confirmed_again->status == 303 && canceled_again &&
            canceled_again->status == 303 && cancel_card &&
            cancel_card->body.find("Оплата отменена") != std::string::npos &&
            cancel_card->body.find("Начать новую запись") != std::string::npos && cancel_start &&
            cancel_start->get_header_value("Location") == "/?previous=" + next_id && creates == 2,
        "canceled booking also allows a fresh search");
    canceled = false;
    auto dialog = open(client, true, true);
    const std::string initial = "Хотим втроём с ребёнком в субботу после 16:00, до 6 000 ₽ на всех";
    const auto age_question = search_response(client, dialog.headers(origin),
                                              {{"csrf", dialog.csrf}, {"query", initial}}, 422);
    require(age_question.find("Сколько лет ребёнку?") != std::string::npos &&
                age_question.find("value='" + initial + "'") != std::string::npos && creates == 2,
            "a child without an age triggers only the age clarification");
    const auto found = search_response(client, dialog.headers(origin),
                                       {{"csrf", dialog.csrf}, {"query", "Ему восемь"}}, 303);
    const auto dialog_quote = client.Get("/", dialog.headers(origin));
    require(found == "/" && dialog_quote &&
                dialog_quote->body.find("6 000 ₽") != std::string::npos &&
                dialog_quote->body.find("3 участника") != std::string::npos && creates == 2,
            "the age answer searches with the saved group, schedule and budget");
    dialog.id = hidden(dialog_quote->body, "order_id");
    const auto first_confirm = client.Post("/confirm", dialog.headers(origin), dialog.form());
    const auto repeated_confirm = client.Post("/confirm", dialog.headers(origin), dialog.form());
    require(first_confirm && repeated_confirm && first_confirm->status == 303 &&
                repeated_confirm->status == 303 && creates == 3,
            "repeated confirmation creates one reservation and one payment");
    wait_payment = true;
    const auto pending_reply = search_response(
        client, dialog.headers(origin), {{"csrf", dialog.csrf}, {"query", "Я оплатил"}}, 303);
    const auto dialog_pending = client.Get("/", dialog.headers(origin));
    require(pending_reply == "/?notice=checked" && dialog_pending &&
                dialog_pending->body.find("Ожидаем оплату") != std::string::npos &&
                dialog_pending->body.find("В резерве мест: 3") != std::string::npos,
            "a payment message checks the saved payment and keeps a pending reservation");
    wait_payment = false;
    const auto succeeded_reply = search_response(
        client, dialog.headers(origin), {{"csrf", dialog.csrf}, {"query", "Я оплатил"}}, 303);
    const auto dialog_paid = client.Get("/", dialog.headers(origin));
    require(succeeded_reply == "/" && dialog_paid &&
                dialog_paid->body.find("Запись подтверждена") != std::string::npos &&
                dialog_paid->body.find("3 участника") != std::string::npos && creates == 3,
            "a repeated payment message confirms one three-seat booking");

    auto party_dialog = open(client, true, true);
    const auto party_question =
        search_response(client, party_dialog.headers(origin),
                        {{"csrf", party_dialog.csrf}, {"query", "Хочу на керамику"}}, 422);
    const auto party_found =
        search_response(client, party_dialog.headers(origin),
                        {{"csrf", party_dialog.csrf}, {"query", "Нас двое"}}, 303);
    const auto party_quote = client.Get("/", party_dialog.headers(origin));
    require(party_question.find("Сколько человек будет на занятии?") != std::string::npos &&
                party_found == "/" && party_quote &&
                party_quote->body.find("4 000 ₽") != std::string::npos && creates == 3,
            "a group answer retains the original activity without another payment");
    const auto reject = [&](const std::string& text, const std::string& explanation) {
        auto browser = open(client, true, true);
        const auto page = search_response(client, browser.headers(origin),
                                          {{"csrf", browser.csrf}, {"query", text}}, 422);
        require(page.find(explanation) != std::string::npos && creates == 3,
                "catalog constraints reject a mismatch without payment");
    };
    reject("Хочу на керамику втроём до 3000", "В этот бюджет подходящего сеанса нет");
    reject("Хочу на керамику втроём в 18:00", "Сеанса на указанную дату или время нет");
    reject("Хочу на керамику втроём с ребёнком, ему 17",
           "Для указанного возраста подходящего сеанса нет");
    test_welcome(client, origin, wait_payment);
}

void test_limited_search_routes() {
    using Action = booking::Selection::Action;
    constexpr auto origin = "https://book.example.test";
    constexpr auto shop = "search-limit-fixture";
    const std::string natural = "Хотим втроём полепить из глины 5 декабря в 17:00";
    const std::string missing_session = "Хотим втроём полепить из глины 23 декабря в 17:00";
    const std::string unsupported =
        "Хотим всей сеьей из 10 человек по прыгать с паращутом 5 декабря в 13:00";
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
            if (query == natural) {
                booking::Selection selection{Action::search, 3};
                selection.date = "12-05";
                selection.time = "17:00";
                return selection;
            }
            if (query == missing_session)
                return {Action::no_session};
            if (query == "Хочу на керамику вдвоём")
                return {Action::clarify};
            if (query == "Хочу на керамику втроём" || query == unsupported)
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
    const auto search = [&](const Browser& owner, const std::string& text, int status = 303) {
        return search_response(client, owner.headers(origin),
                               {{"csrf", owner.csrf}, {"query", text}}, status);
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
    require(search(capped, std::string(481, 'x'), 422).find("Введите короткий запрос") !=
                    std::string::npos &&
                interpreted == 1,
            "invalid input is free");
    require(search(capped, "Хочу на керамику вдвоём", 422).find("Нужны уточнения") !=
                std::string::npos,
            "honor requested clarification");
    require(search(capped, "Хочу на керамику втроём", 422).find("В каталоге нет") !=
                std::string::npos,
            "honor unsupported request");
    const auto missed = search(capped, unsupported, 422);
    require(
        missed.find(
            "В каталоге нет такого занятия или сеанса. В демо доступна керамика на 1–3 человек.") !=
                std::string::npos &&
            missed.find("value='" + unsupported + "'") != std::string::npos,
        "unsupported family request shows the catalog limits and keeps the exact wording");
    const auto absent = search(capped, missing_session, 422);
    require(absent.find("Сеанса на указанную дату или время нет") != std::string::npos &&
                absent.find("value='" + missing_session + "'") != std::string::npos && created == 1,
            "missing date is explained without creating another payment");
    for (int request = 5; request < 12; ++request)
        search(capped, "Хочу на керамику вдвоём", 422);
    require(search(capped, "Незнакомая фраза", 503).find("Сервис поиска временно недоступен") !=
                    std::string::npos &&
                interpreted == 13,
            "manual choice after callback error");
    const auto exhausted = search(capped, natural, 429);
    require(exhausted.find("Лимит свободных запросов исчерпан. Можно выбрать сеанс вручную.") !=
                    std::string::npos &&
                exhausted.find("value='" + natural + "'") != std::string::npos &&
                exhausted.find("action='/choose'") != std::string::npos && interpreted == 13,
            "over-limit unknown request stays editable with a manual choice");
    require(search(capped, "Хочу на керамику вдвоём") == "/" && interpreted == 13,
            "over-limit known request resolves locally");
    auto local = client.Get("/", capped.headers(origin));
    require(local && local->body.find("4 000 ₽") != std::string::npos,
            "fallback quote comes from catalog");

    const auto retry = open(client, true, true);
    require(search(retry, "Керамика для троих") == "/" && interpreted == 14 && created == 1,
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
