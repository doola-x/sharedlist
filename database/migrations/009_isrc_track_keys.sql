-- key tracks by recording (ISRC) instead of spotify id, so the same song from spotify and
-- apple music is one track. track_key = 'isrc:<ISRC>' when known, else 'spotify:<id>'.
-- releases of one recording merge into one track; a list that held two of them keeps the first.
-- history and suggestion payloads are rewritten to the new keys so undo / approval still work.
-- run once against a db that has 008 applied:
--   sqlite3 database/sharedlist.db < database/migrations/009_isrc_track_keys.sql
BEGIN;

CREATE TEMP TABLE key_map AS
	SELECT origin_id AS old_id,
		CASE WHEN coalesce(isrc, '') <> '' THEN 'isrc:' || upper(isrc) ELSE 'spotify:' || origin_id END AS new_key
	FROM tracks;
-- list rows whose track was never cached still need a key
INSERT INTO key_map (old_id, new_key)
	SELECT DISTINCT st.origin_id, 'spotify:' || st.origin_id FROM sharedlist_tracks st
	WHERE st.origin_id NOT IN (SELECT old_id FROM key_map);

CREATE TABLE "tracks_new" (
	id integer primary key,
	track_key text not null unique,
	spotify_id text,
	apple_id text,
	name text,
	artists text,
	album text,
	album_id text,
	duration_ms integer,
	image_url text,
	explicit integer,
	release_date text,
	isrc text
);
-- one row per key: the earliest cached release keeps its spotify id (the playable one)
INSERT INTO tracks_new (track_key, spotify_id, apple_id, name, artists, album, album_id, duration_ms, image_url, explicit, release_date, isrc)
	SELECT m.new_key, t.spotify_id, t.apple_id, t.name, t.artists, t.album, t.album_id, t.duration_ms,
		t.image_url, t.explicit, t.release_date, upper(nullif(t.isrc, ''))
	FROM tracks t JOIN key_map m ON m.old_id = t.origin_id
	WHERE t.id = (SELECT min(t2.id) FROM tracks t2 JOIN key_map m2 ON m2.old_id = t2.origin_id WHERE m2.new_key = m.new_key);
DROP TABLE tracks;
ALTER TABLE tracks_new RENAME TO tracks;
CREATE INDEX IF NOT EXISTS idx_tracks_isrc ON tracks(isrc);

CREATE TABLE "sharedlist_tracks_new" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	track_key text not null,
	position integer not null default 0,
	unique(sharedlist_id, track_key)
);
-- insert in list order; OR IGNORE keeps the first of two merged releases
INSERT OR IGNORE INTO sharedlist_tracks_new (sharedlist_id, track_key, position)
	SELECT st.sharedlist_id, m.new_key, st.position
	FROM sharedlist_tracks st JOIN key_map m ON m.old_id = st.origin_id
	ORDER BY st.sharedlist_id, st.position, st.id;
-- close any gaps left by merged rows
UPDATE sharedlist_tracks_new SET position = (
	SELECT count(*) FROM sharedlist_tracks_new s2
	WHERE s2.sharedlist_id = sharedlist_tracks_new.sharedlist_id AND s2.id < sharedlist_tracks_new.id
);
DROP TABLE sharedlist_tracks;
ALTER TABLE sharedlist_tracks_new RENAME TO sharedlist_tracks;
CREATE INDEX IF NOT EXISTS idx_sharedlist_tracks_position ON sharedlist_tracks(sharedlist_id, position);

UPDATE sharedlist_actions
	SET payload = json_set(payload, '$.track_id',
		(SELECT new_key FROM key_map WHERE old_id = json_extract(sharedlist_actions.payload, '$.track_id')))
	WHERE json_extract(payload, '$.track_id') IN (SELECT old_id FROM key_map);

UPDATE sharedlist_suggestions SET actions = (
	SELECT json_group_array(
		CASE WHEN m.new_key IS NULL THEN json(e.value)
		     ELSE json_set(e.value, '$.payload.track_id', m.new_key) END)
	FROM json_each(sharedlist_suggestions.actions) e
	LEFT JOIN key_map m ON m.old_id = json_extract(e.value, '$.payload.track_id')
);

DROP TABLE key_map;
COMMIT;
