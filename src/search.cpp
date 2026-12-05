#include "search.hpp"

#include <algorithm>
#include <array>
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

int group_size(std::string_view word, std::string_view next) {
    constexpr std::array<std::string_view, 8> groups{
        "один", "вдвоем", "втроем", "вчетвером", "впятером", "вшестером", "всемером", "ввосьмером"};
    constexpr std::array<std::string_view, 8> counts{"одна", "два",   "три",  "четыре",
                                                     "пять", "шесть", "семь", "восемь"};
    constexpr std::array people{"человек", "человека", "участник", "участника", "участников"};
    constexpr std::array<std::string_view, 8> collectives{
        "одному", "двое", "трое", "четверо", "пятеро", "шестеро", "семеро", "восьмеро"};
    constexpr std::array<std::string_view, 8> for_group{
        "одного", "двоих", "троих", "четверых", "пятерых", "шестерых", "семерых", "восьмерых"};
    for (std::size_t i = 0; i < groups.size(); ++i) {
        if (word == groups[i] || word == counts[i] || word == collectives[i] ||
            word == for_group[i])
            return static_cast<int>(i + 1);
    }
    if (word.size() == 1 && word[0] >= '1' && word[0] <= '8' &&
        std::find(people.begin(), people.end(), next) != people.end())
        return word[0] - '0';
    return 0;
}

} // namespace

Selection interpret_local(std::string_view request) {
    constexpr auto clarify = Selection::Action::clarify;
    if (request.empty() || request.size() > 480)
        return {clarify};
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
    constexpr std::array<std::string_view, 27> known{
        "здравствуйте",  "привет",   "мы",       "я",        "нас",        "нам",        "хочу",
        "хотим",         "хотелось", "бы",       "можно",    "пожалуйста", "на",         "по",
        "для",           "мастер",   "класс",    "занятие",  "запишите",   "записаться", "попасть",
        "забронировать", "человек",  "человека", "участник", "участника",  "участников"};

    bool ceramics = false;
    int size = 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto word = words[i];
        if (std::find(activities.begin(), activities.end(), word) != activities.end()) {
            ceramics = true;
            continue;
        }
        const auto next = i + 1 < words.size() ? words[i + 1] : std::string_view{};
        if (const auto count = group_size(word, next); count) {
            if (size)
                return {clarify};
            size = count;
        } else if (std::find(known.begin(), known.end(), word) == known.end()) {
            return {clarify};
        }
    }
    return ceramics && size ? Selection{Selection::Action::search, size} : Selection{clarify};
}

} // namespace booking
