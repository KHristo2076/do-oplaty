#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace booking {

inline constexpr std::string_view demo_session_date = "2026-12-05";

struct Selection {
    enum class Action { search, clarify, unavailable, no_session };
    enum class Clarification { none, age, party, general };
    Action action;
    int party_size = 0;
    Clarification clarification = Clarification::none;
    bool child_mentioned = false;
    int child_age = -1;
    long long budget_kopecks = 0;
    std::string date{}, time{}, not_before{};
    int weekday = 0;
};

using Interpret = std::function<Selection(const std::string&)>;

// Recognizes a ceramics request with one unambiguous group size. Unrecognized
// conditions require clarification so that the booking cannot silently ignore them.
Selection interpret_local(std::string_view request);

} // namespace booking
