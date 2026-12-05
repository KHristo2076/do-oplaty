#pragma once

#include <libpq-fe.h>
#include <string>

namespace booking {

// Returns only the draft owned by this browser and studio. Drafts contain no order or payment data.
std::string load_dialogue(PGconn& db, const std::string& studio, const std::string& owner);

// Saves a short clarification thread atomically for this browser. A later answer can therefore
// be interpreted together with the original conditions instead of starting a new request.
void save_dialogue(PGconn& db, const std::string& studio, const std::string& owner,
                   const std::string& context);

void clear_dialogue(PGconn& db, const std::string& studio, const std::string& owner);

} // namespace booking
