BEGIN;

CREATE TABLE sessions (
    id bigint PRIMARY KEY,
    studio text NOT NULL,
    available integer NOT NULL CHECK (available >= 0),
    price_kopecks bigint NOT NULL CHECK (price_kopecks BETWEEN 1 AND 100000000000),
    UNIQUE (studio, id)
);

CREATE TABLE orders (
    id bigint PRIMARY KEY,
    studio text NOT NULL,
    owner_id text NOT NULL,
    session_id bigint NOT NULL,
    party_size integer NOT NULL CHECK (party_size BETWEEN 1 AND 1000),
    unit_kopecks bigint NOT NULL CHECK (unit_kopecks BETWEEN 1 AND 100000000000),
    FOREIGN KEY (studio, session_id) REFERENCES sessions (studio, id)
);

CREATE TABLE reservations (
    order_id bigint PRIMARY KEY REFERENCES orders (id),
    seats integer NOT NULL CHECK (seats > 0)
);

CREATE TABLE payment_attempts (
    order_id bigint PRIMARY KEY REFERENCES reservations (order_id),
    state text NOT NULL CHECK (state IN ('creating', 'pending', 'reconciling')),
    payment_id text,
    CHECK ((state = 'pending') = (payment_id IS NOT NULL)),
    CHECK (payment_id <> '')
);

COMMIT;

\ir migrations/002_payments.sql
\ir migrations/003_demo_sessions.sql
\ir migrations/004_search_limits.sql
\ir migrations/005_search_visitor_limit.sql
\ir migrations/006_intelligent_search.sql
