#include "web.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <curl/curl.h>
#include <fstream>
#include <httplib.h>
#include <memory>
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

std::string pay_link(const std::string& url) {
    if (!url.starts_with("https://") || url.find_first_of("\r\n\t <>\"'\\") != std::string::npos)
        return {};
    std::string attr;
    for (char c : url)
        attr += c == '&' ? "&amp;" : std::string(1, c);
    return "<a class='primary button' target='_blank' rel='noopener noreferrer' href='" + attr +
           "'>Перейти к оплате</a>";
}

std::string card_html(const Confirmation& card, long long id, const std::string& csrf,
                      const std::string& notice, bool public_demo) {
    const auto [state, seats] = describe(card.status);
    std::string html =
        "<!doctype html><html lang='ru'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'><title>Запись · Студия "
        "Круг</title>"
        "<link rel='stylesheet' href='/card.css'></head><body><main><header><span class='brand'>"
        "<i class='mark' aria-hidden='true'></i>Студия Круг</span><span class='number'>Заказ № ";
    html += std::to_string(id) + "</span></header><section aria-labelledby='title' class='card";
    if (card.status == Status::succeeded)
        html += " paid";
    html += "'><div class='state'><strong>" + std::string(state) + "</strong><span class='seats'>" +
            seats +
            "</span></div><h1 id='title'>Керамика для семьи</h1><dl><div><dt>Дата и время</dt>"
            "<dd>5 декабря, 17:00 МСК</dd></div><div><dt>Участники</dt><dd>" +
            std::to_string(card.party_size) + " участника</dd></div><div><dt>" +
            (card.status == Status::succeeded ? "Оплачено" : "За всех") +
            "</dt><dd class='amount'>" + rubles(card.total_kopecks) + "</dd></div></dl>";
    if (card.status == Status::pending)
        html +=
            "<p class='notice'>В резерве мест: " + std::to_string(card.reserved_seats) + ".</p>";
    if (public_demo)
        html +=
            "<p class='notice'><strong>Тестовый магазин ЮKassa.</strong> Для оплаты используйте "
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
        html += "<a class='secondary button' href='/'>Обновить карточку</a>";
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
                   std::function<Payment(const std::string&)> get, std::string public_origin) {
    const auto origin = trusted_origin(std::move(public_origin));
    const bool public_demo = !origin.empty();
    const std::string owner_cookie = public_demo ? "__Host-do_oplaty_owner" : "do_oplaty_owner";
    const std::string csrf_cookie = public_demo ? "__Host-do_oplaty_csrf" : "do_oplaty_csrf";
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
    server.Get("/", [shop, public_demo, owner_cookie, csrf_cookie](const httplib::Request& req,
                                                                   httplib::Response& res) {
        const auto owner = ensure_cookie(req, res, owner_cookie, public_demo);
        const auto csrf = ensure_cookie(req, res, csrf_cookie, public_demo);
        auto db = connect();
        const auto quote = public_demo ? issue_demo_quote : issue_quote;
        const auto id = quote(*db, web_studio, owner, web_session_id, 3);
        if (!id)
            return message(res, 404, "Сеанс недоступен.");
        const auto card = order_card(*db, web_studio, owner, id, shop);
        if (card.status == Status::not_found)
            return message(res, 404, "Заказ не найден.");
        const auto flag = req.get_param_value("notice");
        const bool show_notice =
            (card.status == Status::quoted && (flag == "full" || flag == "price")) ||
            (card.status == Status::pending && flag == "checked");
        res.set_content(card_html(card, id, csrf, show_notice ? notice_for(flag) : "", public_demo),
                        "text/html; charset=utf-8");
    });
    const auto submit = [shop, create, get, owner_cookie, csrf_cookie](const httplib::Request& req,
                                                                       httplib::Response& res) {
        const auto owner = cookie(req, owner_cookie);
        const auto csrf = cookie(req, csrf_cookie);
        if (owner.empty() || csrf.empty() || req.get_param_value_count("csrf") != 1 ||
            req.get_param_value("csrf") != csrf || req.get_param_value_count("order_id") != 1)
            return message(res, 403, "Обновите карточку и повторите действие.");
        const auto raw = req.get_param_value("order_id");
        long long id = 0;
        const auto [end, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), id);
        if (ec != std::errc{} || end != raw.data() + raw.size() || id <= 0)
            return message(res, 400, "Некорректный номер заказа.");
        auto db = connect();
        const bool check = req.path == "/check";
        const auto create_for_order = [&create, id](long long amount) {
            return create(amount, id);
        };
        const auto result = check ? check_payment(*db, web_studio, owner, id, shop, get)
                                  : confirm(*db, web_studio, owner, id, shop, create_for_order);
        if (result.status == Status::not_found)
            return message(res, 404, "Заказ не найден.");
        std::string path = "/";
        if (result.status == Status::no_seats)
            path += "?notice=full";
        else if (result.status == Status::price_changed)
            path += "?notice=price";
        else if (check && result.status == Status::pending)
            path += "?notice=checked";
        res.set_redirect(path, 303);
    };
    server.Post("/confirm", submit);
    server.Post("/check", submit);
}
} // namespace booking
