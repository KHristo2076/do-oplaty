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

BEGIN;
INSERT INTO sessions(id,studio,available,price_kopecks)
VALUES (891001,'krug',3,200000) ON CONFLICT (id) DO NOTHING;
SELECT NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname='do_oplaty_web') AS new_role \gset
\if :new_role
  CREATE ROLE do_oplaty_web LOGIN;
\endif
\getenv app_password APP_DB_PASSWORD
\if :{?app_password}
  ALTER ROLE do_oplaty_web PASSWORD :'app_password';
\endif
REVOKE CREATE ON SCHEMA public FROM PUBLIC;
GRANT USAGE ON SCHEMA public TO do_oplaty_web;
GRANT SELECT, INSERT, UPDATE ON sessions, payment_attempts TO do_oplaty_web;
GRANT SELECT, INSERT ON orders, demo_quotes, reservations, bookings TO do_oplaty_web;
GRANT UPDATE(id) ON orders TO do_oplaty_web;
GRANT DELETE ON reservations TO do_oplaty_web;
GRANT USAGE ON SEQUENCE order_id_seq, demo_session_id_seq TO do_oplaty_web;
COMMIT;
SELECT pg_advisory_unlock(719230, 1);
