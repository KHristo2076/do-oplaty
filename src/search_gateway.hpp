#pragma once

#include "search.hpp"

namespace booking {
using SearchPost = std::function<std::string(const std::string&)>;

// Interprets a single phrase against the workshop schedule. Ambiguous conditions prompt
// clarification. Malformed replies and transport errors throw so the caller can fall back to the
// local search.
Interpret make_search_gateway(std::string endpoint, std::string model, std::string key);
Interpret make_search_gateway(std::string model, SearchPost post);
} // namespace booking
