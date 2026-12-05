BEGIN;

CREATE SEQUENCE order_id_seq OWNED BY orders.id;
SELECT setval('order_id_seq', GREATEST(COALESCE(MAX(id), 0) + 1, 1), false) FROM orders;
ALTER TABLE orders ALTER COLUMN id SET DEFAULT nextval('order_id_seq');

CREATE TABLE demo_quotes (
    studio text NOT NULL,
    owner_id text NOT NULL,
    order_id bigint NOT NULL UNIQUE REFERENCES orders (id),
    PRIMARY KEY (studio, owner_id)
);
CREATE TABLE bookings (
    order_id bigint PRIMARY KEY REFERENCES orders (id),
    seats integer NOT NULL CHECK (seats > 0)
);

ALTER TABLE payment_attempts
    DROP CONSTRAINT payment_attempts_order_id_fkey,
    DROP CONSTRAINT payment_attempts_state_check,
    DROP CONSTRAINT payment_attempts_check,
    ADD FOREIGN KEY (order_id) REFERENCES orders (id),
    ADD COLUMN shop_id text CHECK (shop_id <> ''),
    ADD COLUMN confirmation_url text CHECK (confirmation_url <> ''),
    ADD COLUMN amount_kopecks bigint CHECK (amount_kopecks > 0),
    ADD COLUMN currency text NOT NULL DEFAULT 'RUB' CHECK (currency = 'RUB');

UPDATE payment_attempts AS a
SET state = 'reconciling', amount_kopecks = o.unit_kopecks * o.party_size
FROM orders AS o WHERE a.order_id = o.id;

ALTER TABLE payment_attempts
    ALTER COLUMN amount_kopecks SET NOT NULL,
    ADD CHECK (state IN ('creating', 'pending', 'reconciling', 'succeeded', 'canceled')),
    ADD CHECK (shop_id IS NOT NULL OR state = 'reconciling'),
    ADD CHECK (state NOT IN ('pending', 'succeeded', 'canceled') OR payment_id IS NOT NULL),
    ADD CHECK (state <> 'pending' OR confirmation_url IS NOT NULL);

CREATE UNIQUE INDEX payment_attempts_shop_payment ON payment_attempts (shop_id, payment_id);
COMMIT;
