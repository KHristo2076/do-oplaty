DEMO_HOME ?= $(HOME)/.local/share/do-oplaty
PG_CONFIG ?= pg_config
DEMO_PGPORT := 55432
DEMO_DB_ENV = export PGHOST="$(DEMO_HOME)/socket" PGPORT="$(DEMO_PGPORT)" PGUSER=postgres PGDATABASE=postgres PGCONNECT_TIMEOUT=5

.PHONY: demo-db demo demo-db-stop
demo-db:
	@set -eu; umask 077; $(DEMO_DB_ENV); \
	bin=$$("$(PG_CONFIG)" --bindir); data="$(DEMO_HOME)/pgdata"; \
	mkdir -p "$(DEMO_HOME)" "$$PGHOST"; chmod 700 "$(DEMO_HOME)" "$$PGHOST"; \
	if test ! -f "$$data/PG_VERSION"; then \
		"$$bin/initdb" -D "$$data" --auth-local=trust --auth-host=reject -U postgres --locale=C -E UTF8 >/dev/null; \
		printf '%s\n' "listen_addresses = ''" "port = $$PGPORT" "unix_socket_directories = '$$PGHOST'" >> "$$data/postgresql.conf"; \
	fi; \
	if ! "$$bin/pg_ctl" -D "$$data" status >/dev/null; then \
		"$$bin/pg_ctl" -D "$$data" -l "$(DEMO_HOME)/postgres.log" -w -t 20 start >/dev/null; \
	fi; \
	sql() { "$$bin/psql" -X -q -v ON_ERROR_STOP=1 "$$@"; }; \
	if test "$$(sql -Atc "SELECT to_regclass('public.sessions') IS NULL")" = t; then \
		sql -f db/schema.sql >/dev/null; \
	elif test "$$(sql -Atc "SELECT to_regclass('public.demo_quotes') IS NULL")" = t; then \
		sql -f db/migrations/002_payments.sql >/dev/null; \
	fi; \
	if test "$$(sql -Atc "SELECT to_regclass('public.demo_session_id_seq') IS NULL")" = t; then \
		sql -f db/migrations/003_demo_sessions.sql >/dev/null; \
	fi; \
	sql -c "INSERT INTO sessions (id, studio, available, price_kopecks) VALUES (891001, 'krug', 3, 200000) ON CONFLICT (id) DO NOTHING"

demo: build demo-db
	@set -eu; umask 077; $(DEMO_DB_ENV); \
	if test -z "$${YOOKASSA_MCP_TOKEN:-}" || test -z "$${YOOKASSA_SHOP_ID:-}"; then \
		file="$${DO_OPLATY_SECRETS_FILE:-$$HOME/.config/do-oplaty/secrets.env}"; \
		test -r "$$file" || { echo 'Укажите файл настроек тестового магазина.' >&2; exit 1; }; \
		YOOKASSA_MCP_TOKEN=$$(. "$$file"; printf %s "$${YOOKASSA_MCP_TOKEN_STUDIO_A:?}"); \
		YOOKASSA_SHOP_ID=$$(. "$$file"; printf %s "$${YOOKASSA_SHOP_ID_STUDIO_A:?}"); \
		export YOOKASSA_MCP_TOKEN YOOKASSA_SHOP_ID; \
	fi; \
	exec ./build/do-oplaty

demo-db-stop:
	@set -eu; bin=$$("$(PG_CONFIG)" --bindir); "$$bin/pg_ctl" -D "$(DEMO_HOME)/pgdata" -m fast -w stop
