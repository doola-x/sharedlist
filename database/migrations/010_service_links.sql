-- per-service account links (spotify and/or apple music) and a default service per user.
-- replaces tokens + spotify_profiles. existing spotify tokens move over as they are and the
-- server encrypts them the first time it reads them (SHAREDLIST_TOKEN_KEY must be set).
-- run once against a db that has 009 applied:
--   sudo -u api sqlite3 /data/sharedlist/database/sharedlist.db < database/migrations/010_service_links.sql
BEGIN;

CREATE TABLE IF NOT EXISTS "service_links" (
	user_id integer not null,
	service text not null check (service in ('spotify', 'apple')),
	access_token text,
	refresh_token text,
	expires_at integer,
	external_id text,
	display_name text,
	image_url text,
	product text,
	region text,
	linked_at datetime default current_timestamp,
	updated_at datetime default current_timestamp,
	primary key (user_id, service),
	foreign key (user_id) references users(id) on delete cascade
);

INSERT INTO service_links (user_id, service, access_token, refresh_token, expires_at,
		external_id, display_name, image_url, product, region, linked_at, updated_at)
	SELECT t.user_id, 'spotify', t.access_token, t.refresh_token, t.expires_at,
		p.spotify_id, p.display_name, p.image_url, p.product, p.country,
		coalesce(t.created_at, current_timestamp), coalesce(p.updated_at, current_timestamp)
	FROM tokens t LEFT JOIN spotify_profiles p ON p.user_id = t.user_id;

DROP TABLE tokens;
DROP TABLE spotify_profiles;
CREATE VIEW IF NOT EXISTS "spotify_profiles" AS
	SELECT user_id, external_id AS spotify_id, display_name, image_url, product, region AS country, updated_at
	FROM service_links WHERE service = 'spotify';

ALTER TABLE users ADD COLUMN default_service text check (default_service in ('spotify', 'apple'));
UPDATE users SET default_service = 'spotify'
	WHERE id IN (SELECT user_id FROM service_links WHERE service = 'spotify');

COMMIT;
