#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace booking {

inline constexpr std::string_view demo_session_date = "2026-12-05";

struct Selection {
    enum class Action { search, clarify, unavailable, no_session };
    Action action;
    int party_size = 0;
};

using Interpret = std::function<Selection(const std::string&)>;

// Recognizes a ceramics request with one unambiguous group size. Unrecognized
// conditions require clarification so that the booking cannot silently ignore them.
Selection interpret_local(std::string_view request);

} // namespace booking
