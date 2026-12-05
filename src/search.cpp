#include "search.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <vector>

namespace booking {
namespace {

bool separate(unsigned char c) {
    return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == ',' || c == '.' || c == '?' ||
           c == '!' || c == '-';
}

std::string normalize(std::string_view request) {
    std::string normalized;
    for (std::size_t i = 0; i < request.size(); ++i) {
        const auto first = static_cast<unsigned char>(request[i]);
        if (separate(first)) {
            normalized += ' ';
        } else if (first >= '0' && first <= '9') {
            normalized += static_cast<char>(first);
        } else if (first == ':') {
            normalized += ':';
        } else if (first == 0xe2 && i + 2 < request.size() &&
                   static_cast<unsigned char>(request[i + 1]) == 0x82 &&
                   static_cast<unsigned char>(request[i + 2]) == 0xbd) {
            normalized += ' ';
            i += 2;
        } else if ((first == 0xd0 || first == 0xd1) && i + 1 < request.size()) {
            const auto second = static_cast<unsigned char>(request[++i]);
            if (second < 0x80 || second > 0xbf)
                return {};
            auto letter = static_cast<unsigned>(first & 0x1f) * 64 + (second & 0x3f);
            if (letter >= 0x410 && letter <= 0x42f)
                letter += 32;
            if (letter == 0x401 || letter == 0x451)
                letter = 0x435;
            if (letter < 0x430 || letter > 0x44f)
                return {};
            normalized += static_cast<char>(0xc0 | (letter >> 6));
            normalized += static_cast<char>(0x80 | (letter & 0x3f));
        } else {
            return {};
        }
    }
    return normalized;
}

int digits(std::string_view word) {
    int value = 0;
    const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), value);
    return error == std::errc{} && end == word.data() + word.size() ? value : -1;
}

int word_number(std::string_view word) {
    constexpr std::array<std::string_view, 17> numbers{
        "один",       "два",          "три",        "четыре",      "пять",        "шесть",
        "семь",       "восемь",       "девять",     "десять",      "одиннадцать", "двенадцать",
        "тринадцать", "четырнадцать", "пятнадцать", "шестнадцать", "семнадцать"};
    const auto found = std::find(numbers.begin(), numbers.end(), word);
    return found == numbers.end() ? -1 : static_cast<int>(found - numbers.begin()) + 1;
}

bool person_word(std::string_view word) {
    constexpr std::array people{"человек", "человека", "участник", "участника", "участников"};
    return std::find(people.begin(), people.end(), word) != people.end();
}

int group_size(std::string_view word, std::string_view next) {
    constexpr std::array<std::string_view, 8> groups{
        "один", "вдвоем", "втроем", "вчетвером", "впятером", "вшестером", "всемером", "ввосьмером"};
    constexpr std::array<std::string_view, 8> counts{"одна", "два",   "три",  "четыре",
                                                     "пять", "шесть", "семь", "восемь"};
    constexpr std::array<std::string_view, 8> collectives{
        "одному", "двое", "трое", "четверо", "пятеро", "шестеро", "семеро", "восьмеро"};
    constexpr std::array<std::string_view, 8> for_group{
        "одного", "двоих", "троих", "четверых", "пятерых", "шестерых", "семерых", "восьмерых"};
    for (std::size_t i = 0; i < groups.size(); ++i) {
        if ((i > 0 && word == groups[i]) || word == collectives[i] || word == for_group[i] ||
            ((word == groups[i] || word == counts[i]) && person_word(next)))
            return static_cast<int>(i + 1);
    }
    if (word.size() == 1 && word[0] >= '1' && word[0] <= '8' && person_word(next))
        return word[0] - '0';
    return 0;
}

bool age_word(std::string_view word) { return word == "лет" || word == "год" || word == "года"; }

bool child_word(std::string_view word) {
    constexpr std::array<std::string_view, 10> words{"ребенок", "ребенка", "ребенку", "ребенком",
                                                     "дети",    "детей",   "детям",   "детьми",
                                                     "сын",     "дочь"};
    return std::find(words.begin(), words.end(), word) != words.end();
}

bool clock_time(std::string_view word) {
    return word.size() == 5 && word[2] == ':' && digits(word.substr(0, 2)) >= 0 &&
           digits(word.substr(0, 2)) < 24 && digits(word.substr(3)) >= 0 &&
           digits(word.substr(3)) < 60;
}

} // namespace

Selection interpret_local(std::string_view request) {
    using Action = Selection::Action;
    using Clarification = Selection::Clarification;
    Selection result{Action::clarify};
    result.clarification = Clarification::general;
    if (request.empty() || request.size() > 1920)
        return result;
    const auto text = normalize(request);
    std::vector<std::string_view> words;
    for (auto remaining = std::string_view(text); !remaining.empty();) {
        if (remaining.starts_with(' ')) {
            remaining.remove_prefix(1);
            continue;
        }
        auto next = remaining.find(' ');
        const auto word = remaining.substr(0, next);
        words.push_back(word);
        remaining.remove_prefix(word.size());
    }

    constexpr std::array<std::string_view, 5> activities{"керамика", "керамику", "керамике",
                                                         "керамики", "керамикой"};
    constexpr std::array<std::string_view, 80> known{"здравствуйте", "привет",
                                                     "мы",           "я",
                                                     "нас",          "нам",
                                                     "хочу",         "хотим",
                                                     "хотелось",     "бы",
                                                     "можно",        "пожалуйста",
                                                     "на",           "по",
                                                     "для",          "мастер",
                                                     "класс",        "занятие",
                                                     "запишите",     "записаться",
                                                     "попасть",      "забронировать",
                                                     "человек",      "человека",
                                                     "участник",     "участника",
                                                     "участников",   "с",
                                                     "со",           "в",
                                                     "во",           "после",
                                                     "до",           "всех",
                                                     "всем",         "ему",
                                                     "ей",           "лет",
                                                     "год",          "года",
                                                     "рублей",       "рубля",
                                                     "рубль",        "бюджет",
                                                     "общий",        "общая",
                                                     "субботу",      "понедельник",
                                                     "вторник",      "среду",
                                                     "четверг",      "пятницу",
                                                     "воскресенье",  "полепить",
                                                     "лепить",       "лепка",
                                                     "лепку",        "глины",
                                                     "из",           "глиняные",
                                                     "чашки",        "чашку",
                                                     "мастерить",    "семья",
                                                     "семьей",       "семье",
                                                     "нужно",        "надо",
                                                     "хотели"};

    bool ceramics = false, unsupported = false;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto word = words[i];
        const auto previous = i ? words[i - 1] : std::string_view{};
        const auto next = i + 1 < words.size() ? words[i + 1] : std::string_view{};
        if (child_word(word)) {
            result.child_mentioned = true;
            continue;
        }
        const int numeric = digits(word);
        const int written = word_number(word);
        const int number = numeric >= 0 ? numeric : written;
        if (number >= 0 && number <= 17 &&
            (age_word(next) || previous == "ему" || previous == "ей" || child_word(previous))) {
            if (result.child_age >= 0 && result.child_age != number)
                unsupported = true;
            result.child_age = number;
            result.child_mentioned = true;
            continue;
        }
        if (std::find(activities.begin(), activities.end(), word) != activities.end()) {
            ceramics = true;
            continue;
        }
        if (clock_time(word)) {
            if (previous == "после" || previous == "с" || previous == "со")
                result.not_before = word;
            else
                result.time = word;
            continue;
        }
        if (word == "до" && numeric < 0) {
            const auto first = i + 1 < words.size() ? digits(words[i + 1]) : -1;
            if (first >= 0) {
                long long rubles = first;
                std::size_t consumed = 1;
                if (i + 2 < words.size() && words[i + 1].size() <= 3 && words[i + 2].size() == 3) {
                    const auto tail = digits(words[i + 2]);
                    if (tail >= 0) {
                        rubles = rubles * 1000 + tail;
                        consumed = 2;
                    }
                }
                if (rubles <= 1000000000) {
                    result.budget_kopecks = rubles * 100;
                    i += consumed;
                    continue;
                }
            }
        }
        if (const auto count = group_size(word, next); count) {
            if (result.party_size && result.party_size != count)
                unsupported = true;
            result.party_size = count;
            continue;
        }
        constexpr std::array<std::string_view, 7> weekdays{
            "понедельник", "вторник", "среду", "четверг", "пятницу", "субботу", "воскресенье"};
        if (const auto day = std::find(weekdays.begin(), weekdays.end(), word);
            day != weekdays.end()) {
            result.weekday = static_cast<int>(day - weekdays.begin()) + 1;
            continue;
        }
        if (numeric >= 0 || written >= 0 ||
            std::find(known.begin(), known.end(), word) != known.end())
            continue;
        unsupported = true;
    }

    if (result.child_mentioned && result.child_age < 0) {
        result.clarification = Clarification::age;
        return result;
    }
    if (unsupported)
        return result;
    if (!result.party_size) {
        if (ceramics || result.child_mentioned || result.budget_kopecks || !result.time.empty() ||
            !result.not_before.empty() || result.weekday)
            result.clarification = Clarification::party;
        return result;
    }
    result.action = Action::search;
    result.clarification = Clarification::none;
    return result;
}

} // namespace booking
