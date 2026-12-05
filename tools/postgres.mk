PG_CONFIG ?= pg_config

define WITH_TEST_POSTGRES
with_test_postgres() ( \
	set -eu; umask 077; schema=$$1; shift; \
	bin=$$("$(PG_CONFIG)" --bindir); sandbox=$$(mktemp -d /tmp/do-oplaty-pg.XXXXXXXX); \
	pg_env() { env -i PATH="$$PATH" HOME="$$sandbox" PGHOST="$$sandbox" PGPORT=5432 \
		PGDATABASE=postgres PGUSER=postgres PGCONNECT_TIMEOUT=5 "$$@"; }; \
	cleanup() { \
		if test -f "$$sandbox/data/postmaster.pid"; then \
			pg_env "$$bin/pg_ctl" -D "$$sandbox/data" -m fast -w stop >/dev/null || exit 1; \
		fi; \
		rm -rf "$$sandbox"; \
	}; \
	trap cleanup 0; trap 'exit 1' HUP INT TERM; \
	pg_env "$$bin/initdb" -D "$$sandbox/data" -A trust -U postgres --locale=C -E UTF8 >/dev/null; \
	printf '%s\n' "listen_addresses = ''" "unix_socket_directories = '$$sandbox'" "port = 5432" \
		>> "$$sandbox/data/postgresql.conf"; \
	pg_env "$$bin/pg_ctl" -D "$$sandbox/data" -l "$$sandbox/server.log" -w -t 20 start >/dev/null \
		|| { cat "$$sandbox/server.log" >&2; exit 1; }; \
	if test -n "$$schema"; then \
		pg_env "$$bin/psql" -X -q -v ON_ERROR_STOP=1 -f "$$schema"; \
	fi; \
	pg_env "$$@"; \
)
endef

define POSTGRES_PROBE
#include <libpq-fe.h>
#include <iostream>
#include <memory>
#include <string_view>

int main() {
    std::unique_ptr<PGconn, decltype(&PQfinish)> db(PQconnectdb(""), PQfinish);
    if (!db || PQstatus(db.get()) != CONNECTION_OK) {
        if (db) std::cerr << PQerrorMessage(db.get());
        return 1;
    }
    std::unique_ptr<PGresult, decltype(&PQclear)> result(PQexec(db.get(), "SELECT 1"), PQclear);
    if (!result || PQresultStatus(result.get()) != PGRES_TUPLES_OK ||
        PQntuples(result.get()) != 1 || PQnfields(result.get()) != 1 ||
        std::string_view(PQgetvalue(result.get(), 0, 0)) != "1") {
        std::cerr << "Unexpected SELECT 1 result\n" << PQerrorMessage(db.get());
        return 1;
    }
    std::cout << "C++ / libpq: SELECT 1 returned 1\n";
}
endef
export POSTGRES_PROBE

.PHONY: check-postgres
check-postgres:
	@set -eu; umask 077; \
	inc=$$("$(PG_CONFIG)" --includedir); lib=$$("$(PG_CONFIG)" --libdir); \
	tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	printf '%s\n' "$$POSTGRES_PROBE" > "$$tmp/probe.cpp"; \
	$(CXX) -std=c++20 -Wall -Wextra -Werror -I"$$inc" "$$tmp/probe.cpp" -L"$$lib" -lpq -o "$$tmp/probe"; \
	$(WITH_TEST_POSTGRES); \
	with_test_postgres '' "$$tmp/probe"
