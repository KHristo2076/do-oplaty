#include "dialogue.hpp"

#include <memory>
#include <stdexcept>
#include <vector>

namespace booking {
namespace {
using Result = std::unique_ptr<PGresult, decltype(&PQclear)>;

Result query(PGconn& db, const char* sql, const std::vector<std::string>& values) {
    std::vector<const char*> params;
    for (const auto& value : values) {
        if (value.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid dialogue parameter");
        params.push_back(value.c_str());
    }
    Result result(PQexecParams(&db, sql, static_cast<int>(params.size()), nullptr, params.data(),
                               nullptr, nullptr, 0),
                  PQclear);
    if (!result || (PQresultStatus(result.get()) != PGRES_TUPLES_OK &&
                    PQresultStatus(result.get()) != PGRES_COMMAND_OK))
        throw std::runtime_error("Dialogue database operation failed");
    return result;
}
} // namespace

std::string load_dialogue(PGconn& db, const std::string& studio, const std::string& owner) {
    const auto result =
        query(db, "SELECT context FROM search_dialogues WHERE studio=$1 AND owner_id=$2",
              {studio, owner});
    return PQntuples(result.get()) ? PQgetvalue(result.get(), 0, 0) : "";
}

void save_dialogue(PGconn& db, const std::string& studio, const std::string& owner,
                   const std::string& context) {
    if (context.empty() || context.size() > 1920)
        throw std::invalid_argument("Invalid dialogue context");
    query(db,
          "INSERT INTO search_dialogues(studio,owner_id,context) VALUES($1,$2,$3) "
          "ON CONFLICT(studio,owner_id) DO UPDATE SET context=EXCLUDED.context",
          {studio, owner, context});
}

void clear_dialogue(PGconn& db, const std::string& studio, const std::string& owner) {
    query(db, "DELETE FROM search_dialogues WHERE studio=$1 AND owner_id=$2", {studio, owner});
}

} // namespace booking
