\set ON_ERROR_STOP on
SELECT pg_advisory_lock(719230, 1);
SELECT to_regclass('public.sessions') IS NULL AS fresh \gset
\if :fresh
  \ir ../db/schema.sql
\endif
SELECT to_regclass('public.demo_quotes') IS NULL AS needs_payments \gset
\if :needs_payments
  \ir ../db/migrations/002_payments.sql
\endif
SELECT to_regclass('public.demo_session_id_seq') IS NULL AS needs_demo \gset
\if :needs_demo
  \ir ../db/migrations/003_demo_sessions.sql
\endif
SELECT to_regclass('public.search_daily_usage') IS NULL AS needs_search \gset
\if :needs_search
  \ir ../db/migrations/004_search_limits.sql
\endif
SELECT NOT EXISTS (
  SELECT 1 FROM pg_constraint WHERE conrelid = 'public.search_daily_usage'::regclass
    AND conname = 'search_daily_usage_owner_slot_limit_12'
) AS needs_visitor_limit \gset
\if :needs_visitor_limit
  \ir ../db/migrations/005_search_visitor_limit.sql
\endif

BEGIN;
SELECT (:'studio' COLLATE "C" ~ '^[a-z0-9][a-z0-9_-]{0,63}$'
        AND :'session_id' ~ '^[0-9]+$' AND :'session_id'::bigint > 0
        AND :'capacity'::integer >= 0
        AND :'price'::bigint BETWEEN 1 AND 100000000000) AS valid_session \gset
\if :valid_session
  INSERT INTO sessions(id,studio,available,price_kopecks)
  VALUES (:'session_id'::bigint, :'studio', :'capacity'::integer, :'price'::bigint)
  ON CONFLICT (id) DO NOTHING;
\else
  DO $$ BEGIN
    RAISE EXCEPTION 'Invalid studio slug, positive session ID, nonnegative capacity or price in kopecks';
  END $$;
\endif
SELECT studio = :'studio' AND demo_template_id IS NULL AS same_studio
FROM sessions WHERE id = :'session_id'::bigint \gset
\if :same_studio
\else
  DO $$ BEGIN
    RAISE EXCEPTION 'DO_OPLATY_SESSION_ID already belongs to a different studio or a visitor session';
  END $$;
\endif

\if :{?local_demo}
\else
SELECT NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname='do_oplaty_web') AS new_role \gset
\if :new_role
  CREATE ROLE do_oplaty_web LOGIN;
\endif
\if :{?app_password}
  ALTER ROLE do_oplaty_web PASSWORD :'app_password';
\endif
REVOKE CREATE ON SCHEMA public FROM PUBLIC;
GRANT USAGE ON SCHEMA public TO do_oplaty_web;
GRANT SELECT, INSERT, UPDATE ON sessions, payment_attempts TO do_oplaty_web;
GRANT SELECT, INSERT ON orders, demo_quotes, reservations, bookings TO do_oplaty_web;
GRANT UPDATE(id) ON orders TO do_oplaty_web;
GRANT DELETE ON reservations, demo_quotes TO do_oplaty_web;
GRANT SELECT, INSERT, DELETE ON search_daily_usage TO do_oplaty_web;
GRANT USAGE ON SEQUENCE order_id_seq, demo_session_id_seq TO do_oplaty_web;
\endif
COMMIT;
SELECT pg_advisory_unlock(719230, 1);
