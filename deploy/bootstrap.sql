\set ON_ERROR_STOP on
\getenv studio DO_OPLATY_STUDIO
\getenv session_id DO_OPLATY_SESSION_ID
\getenv capacity DO_OPLATY_SESSION_CAPACITY
\getenv price DO_OPLATY_PRICE_KOPECKS
\getenv app_password APP_DB_PASSWORD

\if :{?studio}
\else
  \set studio krug
\endif
\if :{?session_id}
\else
  \set session_id 891001
\endif
\if :{?capacity}
\else
  \set capacity 3
\endif
\if :{?price}
\else
  \set price 200000
\endif

\ir initialize.sql
