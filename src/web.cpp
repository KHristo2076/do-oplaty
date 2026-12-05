#include "web.hpp"

#include "dialogue.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <curl/curl.h>
#include <fstream>
#include <httplib.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace booking {
namespace {
using Db = std::unique_ptr<PGconn, decltype(&PQfinish)>;
std::string trusted_origin(std::string origin) {
    if (origin.empty())
        return {};
    constexpr std::string_view scheme = "https://";
    if (!origin.starts_with(scheme))
        throw std::invalid_argument("HTTPS origin required");
    auto authority = std::string_view(origin).substr(scheme.size());
    if (authority.empty() || authority.size() > 259 || authority.back() == ':' ||
        authority.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.:-[]") !=
            authority.npos)
        throw std::invalid_argument("Invalid public authority");
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
    if (!url ||
        curl_url_set(url.get(), CURLUPART_URL, origin.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
        throw std::invalid_argument("Invalid public URL");
    for (char& c : origin)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + ('a' - 'A'));
    if (origin.ends_with(":443"))
        origin.resize(origin.size() - 4);
    return origin;
}

Db connect() {
    Db db(PQconnectdb("connect_timeout=4"), PQfinish);
    if (!db || PQstatus(db.get()) != CONNECTION_OK)
        throw std::runtime_error("database unavailable");
    return db;
}

std::string random_token() {
    std::array<unsigned char, 32> bytes;
    std::ifstream random("/dev/urandom", std::ios::binary);
    if (!random.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        throw std::runtime_error("random source unavailable");
    constexpr char hex[] = "0123456789abcdef";
    std::string token;
    for (unsigned char byte : bytes) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 15]);
    }
    return token;
}

std::string cookie(const httplib::Request& request, std::string_view name) {
    const auto raw = request.get_header_value("Cookie");
    std::string_view rest(raw);
    std::string result;
    while (!rest.empty()) {
        const auto end = rest.find(';');
        auto item = rest.substr(0, end);
        while (item.starts_with(' '))
            item.remove_prefix(1);
        if (item.starts_with(name) && item.substr(name.size()).starts_with('=')) {
            const auto value = item.substr(name.size() + 1);
            if (!result.empty() || value.size() != 64 ||
                value.find_first_not_of("0123456789abcdef") != std::string_view::npos)
                return {};
            result = value;
        }
        if (end == std::string_view::npos)
            break;
        rest.remove_prefix(end + 1);
    }
    return result;
}

std::string ensure_cookie(const httplib::Request& request, httplib::Response& response,
                          std::string_view name, bool secure) {
    auto value = cookie(request, name);
    if (value.empty()) {
        value = random_token();
        response.set_header("Set-Cookie",
                            std::string(name) + "=" + value +
                                "; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000" +
                                (secure ? "; Secure" : ""));
    }
    return value;
}

bool valid_form(const httplib::Request& req, const std::string& owner, const std::string& csrf) {
    return !owner.empty() && !csrf.empty() && req.get_param_value_count("csrf") == 1 &&
           req.get_param_value("csrf") == csrf;
}

// Accept one short UTF-8 line. Reject malformed sequences, surrogates and control
// characters before processing a query or displaying a studio name.
bool valid_line(std::string_view text, std::size_t max_bytes) {
    if (text.size() > max_bytes || text.find_first_not_of(' ') == text.npos)
        return false;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = text[i++];
        if (c >= 0x20 && c <= 0x7e)
            continue;
        if (c < 0xc2 || c > 0xf4)
            return false;
        const std::size_t tail = c < 0xe0 ? 1 : (c < 0xf0 ? 2 : 3);
        if (text.size() - i < tail)
            return false;
        const unsigned char next = text[i];
        if ((c == 0xc2 && next < 0xa0) || (c == 0xe0 && next < 0xa0) ||
            (c == 0xed && next >= 0xa0) || (c == 0xf0 && next < 0x90) ||
            (c == 0xf4 && next >= 0x90))
            return false;
        for (std::size_t j = 0; j < tail; ++j)
            if ((static_cast<unsigned char>(text[i++]) & 0xc0) != 0x80)
                return false;
    }
    return true;
}
struct Presentation {
    const char* state;
    const char* seats;
};
Presentation describe(Status status) {
    switch (status) {
    case Status::quoted:
        return {"Ожидаем подтверждение", "Места не закреплены"};
    case Status::creating:
        return {"Готовим оплату", "Места в резерве"};
    case Status::pending:
        return {"Ожидаем оплату", "Места в резерве"};
    case Status::succeeded:
        return {"Запись подтверждена", "Места закреплены"};
    case Status::canceled:
        return {"Оплата отменена", "Резерв снят"};
    case Status::reconciling:
        return {"Сверяем платёж", "Проверяем запись"};
    default:
        return {"Заказ недоступен", "Проверьте условия"};
    }
}

std::string participants(int count) {
    const auto last = count % 10;
    const auto last_two = count % 100;
    const char* word = " участников";
    if (last_two < 11 || last_two > 14) {
        if (last == 1)
            word = " участник";
        else if (last >= 2 && last <= 4)
            word = " участника";
    }
    return std::to_string(count) + word;
}

std::string rubles(long long kopecks) {
    auto value = std::to_string(kopecks / 100);
    for (int pos = static_cast<int>(value.size()) - 3; pos > 0; pos -= 3)
        value.insert(static_cast<size_t>(pos), " ");
    if (int coins = static_cast<int>(kopecks % 100); coins)
        value += (coins < 10 ? ",0" : ",") + std::to_string(coins);
    return value + " ₽";
}

std::string form(std::string_view action, std::string_view label, std::string_view style,
                 long long id, const std::string& csrf) {
    return "<form method='post' action='/" + std::string(action) +
           "'><input type='hidden' name='order_id' value='" + std::to_string(id) +
           "'><input type='hidden' name='csrf' value='" + csrf + "'><button class='" +
           std::string(style) + "'>" + std::string(label) + "</button></form>";
}

std::string escape_html(std::string_view value) {
    std::string html;
    for (char c : value) {
        switch (c) {
        case '&':
            html += "&amp;";
            break;
        case '<':
            html += "&lt;";
            break;
        case '>':
            html += "&gt;";
            break;
        case '"':
            html += "&quot;";
            break;
        case '\'':
            html += "&#39;";
            break;
        default:
            html += c;
        }
    }
    return html;
}

std::string pay_link(const std::string& url) {
    if (!url.starts_with("https://") || url.find_first_of("\r\n\t <>\"'\\") != std::string::npos)
        return {};
    return "<a class='primary button' target='_blank' rel='noopener noreferrer' href='" +
           escape_html(url) + "'>Перейти к оплате</a>";
}

long long read_id(const httplib::Request& req, const std::string& field) {
    if (req.get_param_value_count(field) != 1)
        return 0;
    const auto raw = req.get_param_value(field);
    long long id = 0;
    const auto [end, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), id);
    return ec == std::errc{} && end == raw.data() + raw.size() && id > 0 ? id : 0;
}

std::string order_url(long long id) { return "/order?order_id=" + std::to_string(id); }

bool completed(Status status) { return status == Status::succeeded || status == Status::canceled; }

std::string page_header(const std::string& studio_name, long long id = 0) {
    std::string html =
        "<!doctype html><html lang='ru'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'><title>Запись · " +
        studio_name +
        "</title>"
        "<link rel='stylesheet' href='/card.css'></head><body><main><header><span class='brand'>"
        "<i class='mark' aria-hidden='true'></i>" +
        studio_name + "</span>";
    if (id)
        html +=
            "<a class='number' href='" + order_url(id) + "'>Заказ № " + std::to_string(id) + "</a>";
    return html + "</header>";
}

struct ManualChoice {
    std::string date;
    std::string party;
    const char* date_error = nullptr;
    const char* party_error = nullptr;
};

std::string search_html(const std::string& csrf, const std::string& flag,
                        const std::string& studio_name, long long previous,
                        std::optional<long long> replace_current = {},
                        std::string_view submitted = {}, const ManualChoice& manual = {}) {
    std::string html = page_header(studio_name) +
                       "<section class='card search-card' aria-labelledby='title'><h1 "
                       "id='title'>Подобрать мастер-класс</h1>";
    const char* notice = "";
    if (flag == "age")
        notice = "Сколько лет ребёнку?";
    else if (flag == "party")
        notice = "Сколько человек будет на занятии? Укажите состав группы.";
    else if (flag == "clarify")
        notice =
            "Нужны уточнения. Укажите занятие, дату и число участников или выберите сеанс вручную.";
    else if (flag == "budget")
        notice = "В этот бюджет подходящего сеанса нет. Можно изменить бюджет, дату или время.";
    else if (flag == "age-unavailable")
        notice = "Для указанного возраста подходящего сеанса нет. Можно выбрать другое занятие.";
    else if (flag == "none")
        notice =
            "В каталоге нет такого занятия или сеанса. В демо доступна керамика на 1–3 человек.";
    else if (flag == "no-session")
        notice =
            "Сеанса на указанную дату или время нет. В расписании демо — 5 декабря в 17:00 МСК.";
    else if (flag == "full")
        notice = "На этот сеанс недостаточно свободных мест для вашей группы.";
    else if (flag == "quota")
        notice = "Лимит свободных запросов исчерпан. Можно выбрать сеанс вручную.";
    else if (flag == "manual")
        notice = "Сервис поиска временно недоступен. Можно выбрать сеанс вручную.";
    else if (flag == "input")
        notice = "Введите короткий запрос в одну строку.";
    if (*notice)
        html += "<p class='notice search-result' role='status'>" + std::string(notice) + "</p>";
    std::string token = "<input type='hidden' name='csrf' value='" + csrf + "'>";
    if (replace_current)
        token += "<input type='hidden' name='replace_current' value='" +
                 std::to_string(*replace_current) + "'>";
    else if (previous)
        token += "<input type='hidden' name='previous' value='" + std::to_string(previous) + "'>";
    html += "<form method='post' action='/search' class='search-form'>" + token +
            "<label for='query'>Укажите занятие, дату и число участников.</label>"
            "<input type='text' id='query' name='query' maxlength='240' required "
            "autocomplete='off' aria-describedby='query-hint'";
    if (!submitted.empty())
        html += " value='" + escape_html(submitted) + "'";
    if (!replace_current)
        html += " placeholder='Хочу на керамику втроём'";
    html += "><p id='query-hint'>Контактные данные не нужны.</p><button class='primary'>Найти "
            "занятие</button></form>";
    if (replace_current) {
        const bool expand = *notice || manual.date_error || manual.party_error;
        html += std::string("<details class='manual-choice'") + (expand ? " open" : "") +
                "><summary>Выбрать вручную</summary><form method='post' action='/choose' "
                "class='search-form' novalidate>";
    } else {
        html += "<form method='post' action='/choose' class='search-form manual' novalidate>"
                "<h2>Выбрать вручную</h2>";
    }
    html += token +
            "<label for='session-date'>Дата</label>"
            "<input type='date' id='session-date' name='session_date' required value='" +
            escape_html(manual.date) + "'";
    if (manual.date_error)
        html += " aria-invalid='true' aria-describedby='session-date-error'>"
                "<p class='field-error' id='session-date-error' role='alert'>" +
                std::string(manual.date_error) + "</p>";
    else
        html += '>';
    html += "<label for='party'>Число участников</label>"
            "<input type='text' id='party' name='party_size' inputmode='numeric' required value='" +
            escape_html(manual.party) + "'";
    if (manual.party_error)
        html += " aria-invalid='true' aria-describedby='party-error'>"
                "<p class='field-error' id='party-error' role='alert'>" +
                std::string(manual.party_error) + "</p>";
    else
        html += '>';
    html += "<button class='secondary'>Посмотреть стоимость</button></form>";
    if (replace_current)
        html += "</details>";
    if (previous)
        html += "<a class='return-link' href='" + order_url(previous) + "'>Вернуться к заказу № " +
                std::to_string(previous) + "</a>";
    return html + "</section></main></body></html>";
}

std::optional<Selection> try_search(const Interpret& interpret, const std::string& query) {
    try {
        return interpret(query);
    } catch (...) {
        return std::nullopt;
    }
}

std::string card_html(const Confirmation& card, long long id, const std::string& csrf,
                      const std::string& notice, bool public_demo, const std::string& studio_name,
                      std::optional<long long> current_demo) {
    const auto [state, seats] = describe(card.status);
    std::string html =
        page_header(studio_name, id) + "<section aria-labelledby='title' class='card";
    if (card.status == Status::succeeded)
        html += " paid";
    else if (card.status == Status::pending)
        html += " pending";
    html += "'><div class='state'><strong>" + std::string(state) + "</strong><span class='seats'>" +
            seats +
            "</span></div><h1 id='title'>Керамика для семьи</h1><dl><div><dt>Дата и время</dt>"
            "<dd>5 декабря, 17:00 МСК</dd></div><div><dt>Участники</dt><dd>" +
            participants(card.party_size) + "</dd></div><div><dt>" +
            (card.status == Status::succeeded ? "Оплачено" : "За всех") +
            "</dt><dd class='amount'>" + rubles(card.total_kopecks) + "</dd></div></dl>";
    if (card.status == Status::pending)
        html +=
            "<p class='notice'>В резерве мест: " + std::to_string(card.reserved_seats) + ".</p>";
    if (public_demo)
        html += "<p class='notice demo-note'><strong>Тестовый магазин ЮKassa.</strong> Для оплаты "
                "используйте "
                "только <a "
                "href='https://yookassa.ru/developers/payment-acceptance/testing-and-going-live/"
                "testing' "
                "target='_blank' rel='noopener noreferrer'>реквизиты тестовой карты</a>.</p>";
    const bool unknown_payment = card.status == Status::reconciling && card.payment_id.empty();
    if (unknown_payment) {
        html += "<p class='notice'>";
        if (card.reserved_seats == 3)
            html += "3 места остаются в резерве. ";
        else if (card.reserved_seats > 0)
            html += "В резерве мест: " + std::to_string(card.reserved_seats) + ". ";
        html += "Студия уточняет статус платежа.</p>";
    }
    if (!notice.empty())
        html += "<p class='notice' role='status'>" + notice + "</p>";
    html += "<div class='actions'>";
    if (card.status == Status::quoted && notice.empty())
        html += form("confirm", "Подтвердить заказ", "primary", id, csrf);
    if (card.status == Status::pending)
        html += pay_link(card.confirmation_url);
    if (card.status == Status::pending || (card.status == Status::reconciling && !unknown_payment))
        html += form("check", "Проверить оплату", "secondary", id, csrf);
    else if (card.status == Status::creating || unknown_payment)
        html += "<a class='secondary button' href='" +
                (current_demo && *current_demo != id ? order_url(id) : "/") +
                "'>Обновить карточку</a>";
    if (current_demo && !completed(card.status))
        html += "<a class='return-link' href='/welcome'>К поиску</a>";
    if (current_demo && completed(card.status)) {
        if (*current_demo == id)
            html += form("start", "Начать новую запись", "primary", id, csrf);
        else
            html += "<a class='secondary button' href='/'>" +
                    std::string(*current_demo ? "К текущей записи" : "Вернуться к поиску") + "</a>";
    }
    return html + "</div></section></main></body></html>";
}

void message(httplib::Response& response, int code, const char* text) {
    response.status = code;
    response.set_content(text, "text/plain; charset=utf-8");
}

const char* notice_for(const std::string& flag) {
    if (flag == "full")
        return "Свободных мест уже недостаточно. Подтверждение заказа недоступно.";
    if (flag == "price")
        return "Стоимость изменилась. Перед оплатой требуется новый выбор.";
    if (flag == "checked")
        return "Статус оплаты проверен.";
    return "";
}
} // namespace

void configure_web(httplib::Server& server, std::string shop,
                   std::function<Payment(long long amount_kopecks, long long order_id)> create,
                   std::function<Payment(const std::string&)> get, std::string public_origin,
                   Interpret interpret, StudioSettings studio, bool limited_interpret) {
    constexpr std::string_view slug_chars = "abcdefghijklmnopqrstuvwxyz0123456789_-";
    if (studio.session_id <= 0 || !valid_line(studio.name, 128) || studio.id.empty() ||
        studio.id.size() > 64 || studio.id.front() == '_' || studio.id.front() == '-' ||
        studio.id.find_first_not_of(slug_chars) != std::string::npos)
        throw std::invalid_argument("Invalid studio configuration");
    const std::string studio_name = escape_html(studio.name);
    const auto origin = trusted_origin(std::move(public_origin));
    const bool public_demo = !origin.empty();
    const std::string suffix = studio.id == StudioSettings{}.id ? "" : "_" + studio.id;
    const std::string owner_cookie =
        (public_demo ? "__Host-do_oplaty_owner" : "do_oplaty_owner") + suffix;
    const std::string csrf_cookie =
        (public_demo ? "__Host-do_oplaty_csrf" : "do_oplaty_csrf") + suffix;
    server.new_task_queue = [] { return new httplib::ThreadPool(4, 4, 16); };
    server.set_payload_max_length(4096);
    server.set_read_timeout(5);
    server.set_write_timeout(10);
    server.set_default_headers(
        {{"Cache-Control", "no-store"},
         {"Referrer-Policy", "same-origin"},
         {"X-Content-Type-Options", "nosniff"},
         {"Content-Security-Policy", "default-src 'none'; style-src 'self'; form-action 'self'; "
                                     "base-uri 'none'; frame-ancestors 'none'"}});
    server.set_pre_routing_handler([origin](const httplib::Request& req, httplib::Response& res) {
        const auto host = req.get_header_value("Host");
        const auto port = std::to_string(req.local_port);
        const bool valid_host = origin.empty()
                                    ? (host == "127.0.0.1:" + port || host == "localhost:" + port)
                                    : "https://" + host == origin;
        const auto expected = origin.empty() ? "http://" + host : origin;
        const bool needs_origin = req.method == "POST" || req.has_header("Origin");
        if (req.get_header_value_count("Host") != 1 || !valid_host ||
            (needs_origin && (req.get_header_value_count("Origin") != 1 ||
                              req.get_header_value("Origin") != expected))) {
            message(res, 403, "Источник запроса не подтверждён.");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server.set_exception_handler([](const auto&, auto& res, std::exception_ptr) {
        message(res, 503, "Сервис временно недоступен. Обновите карточку.");
    });
    server.Get("/card.css", [](const auto&, auto& res) {
        res.set_file_content("web/card.css", "text/css; charset=utf-8");
    });
    const bool search_enabled = bool(interpret);
    const bool repeat_booking = public_demo && search_enabled;
    const auto show = [shop, studio, studio_name, public_demo, owner_cookie, csrf_cookie,
                       search_enabled,
                       repeat_booking](const httplib::Request& req, httplib::Response& res) {
        const bool permalink = req.path == "/order";
        const auto owner = permalink ? cookie(req, owner_cookie)
                                     : ensure_cookie(req, res, owner_cookie, public_demo);
        if (owner.empty())
            return message(res, 404, "Заказ не найден.");
        const auto csrf = ensure_cookie(req, res, csrf_cookie, public_demo);
        auto db = connect();
        const auto current = find_quote(*db, studio.id, owner);
        if (req.path == "/welcome")
            return res.set_content(
                search_html(csrf, req.get_param_value("search"), studio_name, 0, current),
                "text/html; charset=utf-8");
        auto id = permalink ? read_id(req, "order_id") : current;
        if (permalink && !id)
            return message(res, 400, "Некорректный номер заказа.");
        if (!id && search_enabled) {
            auto previous = repeat_booking ? read_id(req, "previous") : 0;
            if (previous && !completed(order_card(*db, studio.id, owner, previous, shop).status))
                previous = 0;
            return res.set_content(
                search_html(csrf, req.get_param_value("search"), studio_name, previous),
                "text/html; charset=utf-8");
        }
        if (!id) {
            const auto quote = public_demo ? issue_demo_quote : issue_quote;
            id = quote(*db, studio.id, owner, studio.session_id, 3);
        }
        if (!id)
            return message(res, 404, "Сеанс недоступен.");
        const auto card = order_card(*db, studio.id, owner, id, shop);
        if (card.status == Status::not_found)
            return message(res, 404, "Заказ не найден.");
        const auto flag = req.get_param_value("notice");
        const bool show_notice =
            (card.status == Status::quoted && (flag == "full" || flag == "price")) ||
            (card.status == Status::pending && flag == "checked");
        res.set_content(card_html(card, id, csrf, show_notice ? notice_for(flag) : "", public_demo,
                                  studio_name,
                                  repeat_booking ? std::optional{current} : std::nullopt),
                        "text/html; charset=utf-8");
    };
    server.Get("/", show);
    server.Get("/order", show);
    if (repeat_booking)
        server.Get("/welcome", show);
    server.Get(R"(/(?:search|choose))", [repeat_booking](const auto&, auto& res) {
        res.set_redirect(repeat_booking ? "/welcome" : "/", 303);
    });
    if (interpret) {
        auto choose = [shop, studio, studio_name, public_demo, owner_cookie, csrf_cookie, get,
                       limited_interpret, interpret = std::move(interpret)](
                          const httplib::Request& req, httplib::Response& res) {
            const auto owner = cookie(req, owner_cookie);
            const auto csrf = cookie(req, csrf_cookie);
            if (!valid_form(req, owner, csrf))
                return message(res, 403, "Обновите страницу и повторите запрос.");
            const bool welcome = public_demo && req.has_param("replace_current");
            const auto replace_current = welcome ? read_id(req, "replace_current") : 0;
            if (welcome &&
                (req.get_param_value_count("replace_current") != 1 ||
                 (replace_current == 0 && req.get_param_value("replace_current") != "0")))
                return message(res, 400, "Некорректный номер заказа.");
            auto previous = public_demo && !welcome ? read_id(req, "previous") : 0;
            const auto report = [&](int status, const char* reason,
                                    std::string_view safe_query = {},
                                    const ManualChoice& manual = {}) {
                res.status = status;
                res.set_content(search_html(csrf, reason, studio_name, previous,
                                            welcome ? std::optional{replace_current} : std::nullopt,
                                            safe_query, manual),
                                "text/html; charset=utf-8");
            };
            const bool search = req.path == "/search";
            const auto query = req.get_param_value("query");
            const bool payment_check =
                search && req.get_param_value_count("query") == 1 &&
                (query == "Я оплатил" || query == "я оплатил" || query == "Я оплатил!" ||
                 query == "я оплатил!" || query == "Я оплатила" || query == "я оплатила");
            bool call_interpreter = true;
            std::string interpreted_query = query;
            {
                auto db = connect();
                const auto active = find_quote(*db, studio.id, owner);
                if (payment_check && active) {
                    const auto checked = check_payment(*db, studio.id, owner, active, shop, get);
                    if (checked.status == Status::not_found)
                        return message(res, 404, "Заказ не найден.");
                    return res.set_redirect(
                        checked.status == Status::pending ? "/?notice=checked" : "/", 303);
                }
                if (active != replace_current)
                    return res.set_redirect(active ? "/" : "/welcome", 303);
                if (previous &&
                    !completed(order_card(*db, studio.id, owner, previous, shop).status))
                    previous = 0;
                if (search) {
                    if (req.get_param_value_count("query") != 1 || !valid_line(query, 480))
                        return report(422, "input");
                    const auto context = load_dialogue(*db, studio.id, owner);
                    if (!context.empty())
                        interpreted_query = context + " " + query;
                    if (interpreted_query.size() > 1920) {
                        interpreted_query = query;
                        clear_dialogue(*db, studio.id, owner);
                    }
                    if (limited_interpret)
                        call_interpreter = allow_search(*db, studio.id, owner);
                }
            }
            ManualChoice manual;
            int party = 0;
            Selection selected{Selection::Action::search};
            if (!search) {
                manual.date = req.get_param_value("session_date");
                manual.party = req.get_param_value("party_size");
                if (manual.date.empty())
                    manual.date_error = "Выберите дату в календаре.";
                else if (req.get_param_value_count("session_date") != 1 ||
                         manual.date != demo_session_date)
                    manual.date_error = "На эту дату сеанса нет. Выберите 5 декабря.";
                const auto count = read_id(req, "party_size");
                if (count < 1 || count > 3)
                    manual.party_error = "Введите целое число от 1 до 3.";
                if (!valid_line(manual.date, 10))
                    manual.date.clear();
                if (!valid_line(manual.party, 32))
                    manual.party.clear();
                if (manual.date_error || manual.party_error)
                    return report(422, "", {}, manual);
                party = static_cast<int>(count);
            } else {
                auto selection =
                    call_interpreter ? try_search(interpret, interpreted_query) : std::nullopt;
                if (!selection) {
                    selection = interpret_local(interpreted_query);
                    if (selection->action != Selection::Action::search &&
                        selection->clarification != Selection::Clarification::age &&
                        selection->clarification != Selection::Clarification::party)
                        return report(call_interpreter ? 503 : 429,
                                      call_interpreter ? "manual" : "quota", query);
                }
                if (selection->action == Selection::Action::clarify) {
                    const bool age = selection->clarification == Selection::Clarification::age;
                    const bool party_question =
                        selection->clarification == Selection::Clarification::party;
                    if (age || party_question) {
                        auto db = connect();
                        save_dialogue(*db, studio.id, owner, interpreted_query);
                    }
                    return report(422, age ? "age" : (party_question ? "party" : "clarify"), query);
                }
                const auto mismatch_reason = [](const Selection& value) {
                    if (value.budget_kopecks)
                        return "budget";
                    if (value.child_age >= 0)
                        return "age-unavailable";
                    if (!value.date.empty() || !value.time.empty() || !value.not_before.empty() ||
                        value.weekday || value.action == Selection::Action::no_session)
                        return "no-session";
                    return "full";
                };
                if (selection->action == Selection::Action::no_session)
                    return report(422, mismatch_reason(*selection), query);
                if (selection->action != Selection::Action::search)
                    return report(422, "none", query);
                selected = *selection;
                party = selected.party_size;
            }
            if (party < 1)
                return report(422, "none", query);
            auto db = connect();
            const auto id = search ? issue_matching_quote(*db, studio.id, owner, studio.session_id,
                                                          selected, public_demo, replace_current)
                                   : issue_available_quote(*db, studio.id, owner, studio.session_id,
                                                           party, public_demo, replace_current);
            if (id) {
                clear_dialogue(*db, studio.id, owner);
                return res.set_redirect("/", 303);
            }
            if (search) {
                const char* reason = "full";
                if (selected.budget_kopecks)
                    reason = "budget";
                else if (selected.child_age >= 0)
                    reason = "age-unavailable";
                else if (!selected.date.empty() || !selected.time.empty() ||
                         !selected.not_before.empty() || selected.weekday)
                    reason = "no-session";
                return report(422, reason, query);
            }
            manual.party_error = "На эту дату недостаточно свободных мест для вашей группы.";
            report(422, "", {}, manual);
        };
        server.Post("/search", choose);
        server.Post("/choose", choose);
    }
    const auto submit = [shop, studio, create, get, owner_cookie,
                         csrf_cookie](const httplib::Request& req, httplib::Response& res) {
        const auto owner = cookie(req, owner_cookie);
        const auto csrf = cookie(req, csrf_cookie);
        if (!valid_form(req, owner, csrf) || req.get_param_value_count("order_id") != 1)
            return message(res, 403, "Обновите карточку и повторите действие.");
        const auto id = read_id(req, "order_id");
        if (!id)
            return message(res, 400, "Некорректный номер заказа.");
        auto db = connect();
        if (req.path == "/start") {
            const bool released = release_completed_quote(*db, studio.id, owner, id, shop);
            return res.set_redirect(released ? "/?previous=" + std::to_string(id) : "/", 303);
        }
        const bool check = req.path == "/check";
        const auto create_for_order = [&create, id](long long amount) {
            return create(amount, id);
        };
        const auto result = check ? check_payment(*db, studio.id, owner, id, shop, get)
                                  : confirm(*db, studio.id, owner, id, shop, create_for_order);
        if (result.status == Status::not_found)
            return message(res, 404, "Заказ не найден.");
        const bool current = find_quote(*db, studio.id, owner) == id;
        std::string path = current ? "/" : order_url(id);
        const std::string notice_prefix = current ? "?notice=" : "&notice=";
        if (result.status == Status::no_seats)
            path += notice_prefix + "full";
        else if (result.status == Status::price_changed)
            path += notice_prefix + "price";
        else if (check && result.status == Status::pending)
            path += notice_prefix + "checked";
        res.set_redirect(path, 303);
    };
    server.Post("/confirm", submit);
    server.Post("/check", submit);
    if (repeat_booking)
        server.Post("/start", submit);
}
} // namespace booking
