-- invite links for sharedlists. expires_at is unix seconds; links are multi-use until they expire or are revoked.
-- run once against the live db: sqlite3 database/sharedlist.db < database/migrations/005_invites.sql
CREATE TABLE IF NOT EXISTS "sharedlist_invites" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	token text not null unique,
	created_by integer not null,
	created_at datetime default current_timestamp,
	expires_at integer not null,
	revoked integer not null default 0,
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (created_by) references users(id) on delete cascade
);
