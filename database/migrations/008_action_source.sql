-- record whether a logged change was made by a person or by syncing with the origin playlist,
-- so the changes feed can show only people's edits.
-- run once against a db that has 007 applied:
--   sqlite3 database/sharedlist.db < database/migrations/008_action_source.sql
BEGIN;

ALTER TABLE sharedlist_actions ADD COLUMN source text not null default 'user' check (source in ('user', 'sync'));

-- best effort for rows logged before this column existed: the initial import is the owner's
-- add_tracks stamped with the same time as the list's first logged add_track (one statement,
-- so one timestamp). that covers lists created through sync and rows seeded by 006.
UPDATE sharedlist_actions SET source = 'sync'
WHERE kind = 'add_track'
	AND actor_id = (SELECT owner_id FROM sharedlists sl WHERE sl.id = sharedlist_actions.sharedlist_id)
	AND created_at = (
		SELECT min(a2.created_at) FROM sharedlist_actions a2
		WHERE a2.sharedlist_id = sharedlist_actions.sharedlist_id AND a2.kind = 'add_track'
	);

COMMIT;
