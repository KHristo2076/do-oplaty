BEGIN;

CREATE TABLE search_daily_usage (
    utc_day date NOT NULL,
    daily_slot smallint NOT NULL CHECK (daily_slot BETWEEN 1 AND 100),
    studio text NOT NULL CHECK (octet_length(studio) BETWEEN 1 AND 64),
    owner_hash bytea NOT NULL CHECK (octet_length(owner_hash) = 32),
    owner_slot smallint NOT NULL CHECK (owner_slot BETWEEN 1 AND 3),
    PRIMARY KEY (utc_day, daily_slot),
    UNIQUE (utc_day, studio, owner_hash, owner_slot)
);

COMMIT;
