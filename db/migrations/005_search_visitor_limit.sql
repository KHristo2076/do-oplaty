BEGIN;

ALTER TABLE search_daily_usage
    DROP CONSTRAINT search_daily_usage_owner_slot_check,
    ADD CONSTRAINT search_daily_usage_owner_slot_limit_12 CHECK (owner_slot BETWEEN 1 AND 12);

COMMIT;
