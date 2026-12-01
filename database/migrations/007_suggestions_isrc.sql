-- editor suggestions that wait for owner approval, and ISRCs for cross-service matching.
-- run once against a db that has 006 applied:
--   sqlite3 database/sharedlist.db < database/migrations/007_suggestions_isrc.sql
BEGIN;

ALTER TABLE tracks ADD COLUMN isrc text;
CREATE INDEX IF NOT EXISTS idx_tracks_isrc ON tracks(isrc);

CREATE TABLE IF NOT EXISTS "sharedlist_suggestions" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	author_id integer not null,
	actions text not null,
	status text not null default 'pending' check (status in ('pending', 'approved', 'rejected', 'withdrawn')),
	note text,
	created_at datetime default current_timestamp,
	decided_by integer,
	decided_at datetime,
	batch_id integer,
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (author_id) references users(id) on delete cascade
);
CREATE INDEX IF NOT EXISTS idx_suggestions_list ON sharedlist_suggestions(sharedlist_id, status);

COMMIT;
