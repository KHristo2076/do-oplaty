BEGIN;

ALTER TABLE sessions ADD COLUMN demo_template_id bigint,
    ADD FOREIGN KEY (studio, demo_template_id) REFERENCES sessions (studio, id);
CREATE SEQUENCE demo_session_id_seq AS bigint INCREMENT BY -1 START WITH -1;
SELECT setval('demo_session_id_seq', LEAST(COALESCE(MIN(id), 0), 0) - 1, false) FROM sessions;

COMMIT;
