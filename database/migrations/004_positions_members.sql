-- track order within a sharedlist, plus a membership table.
-- run once against the live db: sqlite3 database/sharedlist.db < database/migrations/004_positions_members.sql
BEGIN;

ALTER TABLE sharedlist_tracks ADD COLUMN position integer not null default 0;

-- existing rows were inserted in spotify order, so id order within a sharedlist is the playlist order
UPDATE sharedlist_tracks SET position = (
	SELECT count(*) FROM sharedlist_tracks s2
	WHERE s2.sharedlist_id = sharedlist_tracks.sharedlist_id AND s2.id < sharedlist_tracks.id
);

CREATE INDEX IF NOT EXISTS idx_sharedlist_tracks_position ON sharedlist_tracks(sharedlist_id, position);

CREATE TABLE IF NOT EXISTS "sharedlist_members" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	user_id integer not null,
	role text not null default 'member' check (role in ('owner', 'member')),
	joined_at datetime default current_timestamp,
	unique(sharedlist_id, user_id),
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (user_id) references users(id) on delete cascade
);
CREATE INDEX IF NOT EXISTS idx_sharedlist_members_user ON sharedlist_members(user_id);

-- every existing owner becomes the owner member of their sharedlist
INSERT OR IGNORE INTO sharedlist_members (sharedlist_id, user_id, role, joined_at)
	SELECT id, owner_id, 'owner', coalesce(created_at, current_timestamp) FROM sharedlists;

COMMIT;
