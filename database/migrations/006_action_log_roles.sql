-- converge onto the action-log model: owner/editor/viewer roles, an append-only
-- sharedlist_actions log, and a role on each invite.
-- run once against a db that has 004 + 005 applied:
--   sqlite3 database/sharedlist.db < database/migrations/006_action_log_roles.sql
BEGIN;

-- members: 'member' becomes 'editor', joined_at becomes added_at, keyed by (list, user)
CREATE TABLE "sharedlist_members_new" (
	sharedlist_id integer not null,
	user_id integer not null,
	role text not null check (role in ('owner', 'editor', 'viewer')),
	added_at datetime default current_timestamp,
	primary key (sharedlist_id, user_id),
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (user_id) references users(id) on delete cascade
);
INSERT INTO sharedlist_members_new (sharedlist_id, user_id, role, added_at)
	SELECT sharedlist_id, user_id, CASE role WHEN 'owner' THEN 'owner' ELSE 'editor' END, joined_at
	FROM sharedlist_members;
DROP TABLE sharedlist_members;
ALTER TABLE sharedlist_members_new RENAME TO sharedlist_members;
CREATE INDEX IF NOT EXISTS idx_sharedlist_members_user ON sharedlist_members(user_id);

CREATE TABLE IF NOT EXISTS "sharedlist_actions" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	actor_id integer not null,
	kind text not null,
	payload text not null,
	batch_id integer,
	status text not null default 'applied' check (status in ('applied', 'pending', 'rejected')),
	reason text,
	created_at datetime default current_timestamp,
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade
);
CREATE INDEX IF NOT EXISTS idx_actions_list ON sharedlist_actions(sharedlist_id, id);

-- seed the log so existing members and tracks are reproducible from it:
-- owners first, then the other members, then tracks in order, all by the owner
INSERT INTO sharedlist_actions (sharedlist_id, actor_id, kind, payload, status, created_at)
	SELECT m.sharedlist_id, sl.owner_id, 'add_member',
		json_object('user_id', m.user_id, 'role', m.role), 'applied', m.added_at
	FROM sharedlist_members m JOIN sharedlists sl ON sl.id = m.sharedlist_id
	ORDER BY m.sharedlist_id, m.role != 'owner', m.added_at;
INSERT INTO sharedlist_actions (sharedlist_id, actor_id, kind, payload, status)
	SELECT st.sharedlist_id, sl.owner_id, 'add_track',
		json_object('track_id', st.origin_id, 'position', st.position), 'applied'
	FROM sharedlist_tracks st JOIN sharedlists sl ON sl.id = st.sharedlist_id
	ORDER BY st.sharedlist_id, st.position;
-- each seeded row is its own batch
UPDATE sharedlist_actions SET batch_id = id WHERE batch_id IS NULL;

ALTER TABLE sharedlist_invites ADD COLUMN role text not null default 'editor' check (role in ('editor', 'viewer'));

COMMIT;
