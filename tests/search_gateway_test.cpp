#include "search_gateway.hpp"
#include <json-c/json_tokener.h>
#include <memory>
#include <stdexcept>

namespace {
using Action = booking::Selection::Action;
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

void expect(bool b) {
    if (!b)
        throw std::logic_error("Unexpected search result");
}

template <class F> void expect_failure(F operation) {
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::logic_error("Expected search fallback");
}

std::string decision(std::string_view action = "search", std::string_view activity = "ceramics",
                     std::string_view size = "3", std::string_view date = "null",
                     std::string_view time = "null", std::string_view unsupported = "false",
                     std::string_view mentioned = "false", std::string_view age = "null",
                     std::string_view budget = "null", std::string_view not_before = "null",
                     std::string_view weekday = "null") {
    return "{\"action\":\"" + std::string(action) + "\",\"activity\":\"" + std::string(activity) +
           "\",\"party_size\":" + std::string(size) + ",\"date\":" + std::string(date) +
           ",\"time\":" + std::string(time) + ",\"not_before\":" + std::string(not_before) +
           ",\"weekday\":" + std::string(weekday) +
           ",\"child_mentioned\":" + std::string(mentioned) + ",\"child_age\":" + std::string(age) +
           ",\"budget_kopecks\":" + std::string(budget) +
           ",\"unsupported_conditions\":" + std::string(unsupported) + "}";
}

std::string envelope(const std::string& text) {
    Json part(json_object_new_string_len(text.data(), static_cast<int>(text.size())),
              json_object_put);
    return std::string(
               R"({"status":"completed","output":[{"type":"reasoning"},{"type":"message","status":"completed","content":[{"type":"output_text","text":)") +
           json_object_to_json_string_ext(part.get(), JSON_C_TO_STRING_PLAIN) + "}]}]}";
}

void bad_configuration(const std::string& endpoint, const std::string& model,
                       const std::string& key) {
    try {
        booking::make_search_gateway(endpoint, model, key);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::logic_error("Invalid search configuration accepted");
}
} // namespace

void test_search_gateway() {
    std::string response = envelope(decision()), body;
    int calls = 0;
    auto lookup = booking::make_search_gateway("configured-id", [&](const std::string& request) {
        ++calls;
        body = request;
        return response;
    });
    const std::string phrase = "Хотим слепить чашки втроём. \"привет\"";
    auto result = lookup(phrase);
    expect(result.action == Action::search && result.party_size == 3 && calls == 1);
    Json sent(json_tokener_parse(body.c_str()), json_object_put);
    expect(sent && std::string_view(json_object_get_string(
                       json_object_object_get(sent.get(), "input"))) == phrase);
    expect(std::string_view(json_object_get_string(json_object_object_get(sent.get(), "model"))) ==
           "configured-id");
    expect(json_object_is_type(json_object_object_get(sent.get(), "store"), json_type_boolean) &&
           !json_object_get_boolean(json_object_object_get(sent.get(), "store")));
    expect(json_object_get_int(json_object_object_get(sent.get(), "max_output_tokens")) == 200 &&
           !json_object_object_get(sent.get(), "tools"));
    auto* format = json_object_object_get(json_object_object_get(sent.get(), "text"), "format");
    expect(json_object_get_boolean(json_object_object_get(format, "strict")));
    auto* schema = json_object_object_get(format, "schema");
    expect(json_object_array_length(json_object_object_get(schema, "required")) == 11 &&
           !json_object_get_boolean(json_object_object_get(schema, "additionalProperties")));
    expect(!json_object_object_get(sent.get(), "previous_response_id"));
    const auto choose = [&](const std::string& output) {
        response = envelope(output);
        return lookup(phrase);
    };
    const auto missing_age =
        choose(decision("clarify", "unspecified", "3", "null", "null", "false", "true"));
    expect(missing_age.action == Action::clarify &&
           missing_age.clarification == booking::Selection::Clarification::age &&
           missing_age.party_size == 3);
    const auto answered = choose(decision("search", "unspecified", "3", "null", "null", "false",
                                          "true", "8", "600000", R"("16:00")", "6"));
    expect(answered.action == Action::search && answered.child_age == 8 &&
           answered.budget_kopecks == 600000 && answered.not_before == "16:00" &&
           answered.weekday == 6);
    expect(
        choose(decision("search", "ceramics", "3", "null", "null", "false", "true", "8", "500000"))
            .action == Action::search);
    expect(choose(decision("search", "ceramics", "8", "\"2026-12-05\"", "\"17:00\"")).party_size ==
           8);
    expect(choose(decision("search", "ceramics", "1", "\"2026-12-06\"")).action == Action::search);
    expect(choose(decision("search", "ceramics", "1", "null", "\"18:00\"")).action ==
           Action::search);
    response = envelope(decision("search", "ceramics", "3", R"("12-05")", R"("17:00")"));
    const auto december = lookup("Хотим втроём полепить из глины 5 декабря в 17:00");
    expect(december.action == Action::search && december.party_size == 3);
    response = envelope(decision("search", "ceramics", "3", R"("12-23")", R"("17:00")"));
    expect(lookup("Хотим втроём полепить из глины 23 декабря в 17:00").action == Action::search);
    expect(choose(decision("search", "ceramics", "3", R"("12-05")", R"("16:00")")).action ==
           Action::search);
    expect(choose(decision("search", "ceramics", "3", R"("2027-12-05")", R"("17:00")")).action ==
           Action::search);
    expect(choose(decision("search", "ceramics", "3", R"("12-05")", R"("17:00")", "true")).action ==
           Action::clarify);
    expect_failure(
        [&] { choose(decision("search", "ceramics", "3", R"("02-30")", R"("17:00")")); });
    expect(choose(decision("unavailable", "other")).action == Action::unavailable);
    expect(choose(decision("search", "other")).action == Action::unavailable);
    response = envelope(decision("clarify", "other", "10", "null", "\"13:00\"", "true"));
    expect(
        lookup("Хотим всей сеьей из 10 человек по прыгать с паращутом 5 декабря в 13:00").action ==
        Action::unavailable);
    expect(choose(decision("clarify", "other", "null", "null", "null", "true")).action ==
           Action::unavailable);
    response = envelope(decision("search", "ceramics", "10"));
    const auto large = lookup("Нас десять человек, хотим на керамику");
    expect(large.action == Action::search && large.party_size == 10);
    expect(choose(decision("unavailable", "ceramics", "10")).party_size == 10);
    expect(choose(decision("search", "ceramics", "1000")).party_size == 1000);
    expect(choose(decision("search", "ceramics", "10", "null", "\"13:00\"")).action ==
           Action::search);
    expect(choose(decision("clarify")).action == Action::clarify);
    expect(choose(decision("search", "ceramics", "null")).action == Action::clarify);
    expect(choose(decision("search", "unspecified")).action == Action::search);
    expect(choose(decision("search", "ceramics", "3", "null", "null", "true")).action ==
           Action::clarify);
    for (
        const auto& output :
        {decision("book"), decision("search", "bad"), decision("search", "ceramics", "1001"),
         decision("search", "ceramics", "1.0"), decision("search", "ceramics", "1", "false"),
         decision("search", "ceramics", "2", "\"2026-02-30\""),
         decision("search", "ceramics", "2", "\"20xx-12-05\""),
         decision("search", "ceramics", "2", "\"завтра\""),
         decision("search", "ceramics", "2", "null", "\"24:00\""),
         decision("search", "ceramics", "2", "null", "\"17:60\""),
         decision("search", "ceramics", "2", "null", "null", "null"), std::string(R"({"other":1})"),
         std::string(
             R"({"action":"search","activity":"ceramics","party_size":2,"time":null,"date":null,"other":false})"),
         std::string("oops"), std::string(2049, ' '), decision() + " trailing"})
        expect_failure([&] { choose(output); });
    for (
        const auto& raw :
        {std::string{}, std::string(16385, 'x'), std::string(R"({"status":"incomplete"})"),
         std::string(R"({"status":"completed","output":[]})"),
         std::string(R"({"status":"completed","output":[{"type":"function_call"}]})"),
         std::string(
             R"({"status":"completed","output":[{"type":"message","status":"completed","content":[{"type":"refusal"}]}]})")}) {
        response = raw;
        expect_failure([&] { lookup(phrase); });
    }
    const auto before = calls;
    for (const auto& invalid : {std::string(" \t"), std::string(1921, 'a'), std::string("a\0b", 3),
                                std::string(1, static_cast<char>(0xff))})
        expect(lookup(invalid).action == Action::clarify);
    expect(calls == before);
    auto failing =
        booking::make_search_gateway("configured-id", [](const std::string&) -> std::string {
            throw std::runtime_error("Transport unavailable");
        });
    bool failed = false;
    try {
        failing(phrase);
    } catch (const std::runtime_error&) {
        failed = true;
    }
    expect(failed);
    const std::string url = "https://example.invalid/v1/responses";
    expect(static_cast<bool>(booking::make_search_gateway(url, "configured-id", "test-only-key")));
    for (const char* bad :
         {"http://example.invalid/v1/responses", "https://user@example.invalid/v1/responses",
          "https://example.invalid/v1/responses?key=x", "https://example.invalid/v1/responses#part",
          "https://example.invalid/v1/other", "https:///v1/responses",
          "https://example.invalid/\\v1/responses"})
        bad_configuration(bad, "name", "test");
    bad_configuration(url, "", "test");
    bad_configuration(url, "name", "token\nheader");
}
