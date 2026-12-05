BEGIN;

ALTER TABLE sessions
    ADD COLUMN session_date date NOT NULL DEFAULT '2026-12-05',
    ADD COLUMN session_time time NOT NULL DEFAULT '17:00',
    ADD COLUMN min_age integer NOT NULL DEFAULT 6 CHECK (min_age >= 0),
    ADD COLUMN max_age integer NOT NULL DEFAULT 12 CHECK (max_age >= min_age);

CREATE TABLE search_dialogues (
    studio text NOT NULL,
    owner_id text NOT NULL,
    context text NOT NULL CHECK (length(context) BETWEEN 1 AND 1920),
    PRIMARY KEY (studio, owner_id)
);

COMMIT;
