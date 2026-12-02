CREATE TABLE IF NOT EXISTS "users" (
	id integer primary key autoincrement,
	username text,
	email text null,
	hashword text, 
	salt text,
	-- service used for search and playback when more than one is linked
	default_service text check (default_service in ('spotify', 'apple'))
);
CREATE TABLE IF NOT EXISTS "sessions" (
	id integer primary key autoincrement,
	session_token text not null,
	user_id integer not null,
	expires date not null,
	foreign key (user_id) references users(id)
);
CREATE TABLE IF NOT EXISTS "spotify_state" (
	id integer primary key autoincrement,
	user_id integer not null,
	state text not null,
	created_at datetime default current_timestamp,
	valid int default 0
);
CREATE TABLE IF NOT EXISTS "sharedlists" (
	id integer primary key autoincrement,
	owner_id integer not null,
	origin_type text not null,
	origin_id text not null,
	spotify_id text,
	apple_id text,
	created_at datetime default current_timestamp,
	name text,
	description text,
	image_url text,
	origin_owner text,
	snapshot_id text,
	unique(owner_id, origin_id)
);
-- one row per recording. track_key is "isrc:<ISRC>" when known (shared across services),
-- else "<service>:<id>". spotify_id / apple_id are each service's id for it.
CREATE TABLE IF NOT EXISTS "tracks" (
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
-- one row per linked music service per user. tokens are sealed with Crypto::sealToken
-- (AES-256-GCM, key from SHAREDLIST_TOKEN_KEY), never stored in plain text.
CREATE TABLE IF NOT EXISTS "service_links" (
	user_id integer not null,
	service text not null check (service in ('spotify', 'apple')),
	access_token text,   -- spotify access token / apple music user token (sealed)
	refresh_token text,  -- spotify only (sealed)
	expires_at integer,  -- unix seconds; spotify access token expiry
	external_id text,    -- the account's id on that service
	display_name text,
	image_url text,
	product text,        -- e.g. spotify "premium"
	region text,         -- spotify country / apple music storefront
	linked_at datetime default current_timestamp,
	updated_at datetime default current_timestamp,
	primary key (user_id, service),
	foreign key (user_id) references users(id) on delete cascade
);
-- older queries read spotify profile fields through this name
CREATE VIEW IF NOT EXISTS "spotify_profiles" AS
	SELECT user_id, external_id AS spotify_id, display_name, image_url, product, region AS country, updated_at
	FROM service_links WHERE service = 'spotify';
CREATE TABLE IF NOT EXISTS "sharedlist_tracks" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	track_key text not null,
	position integer not null default 0,
	unique(sharedlist_id, track_key)
);
-- who can see/edit a list. exactly one 'owner' row per list (owner_id on sharedlists mirrors it)
CREATE TABLE IF NOT EXISTS "sharedlist_members" (
	sharedlist_id integer not null,
	user_id integer not null,
	role text not null check (role in ('owner', 'editor', 'viewer')),
	added_at datetime default current_timestamp,
	primary key (sharedlist_id, user_id),
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (user_id) references users(id) on delete cascade
);
-- append-only log. id order == apply order. sharedlist_tracks / sharedlist_members are
-- projections of this log. payload carries old values so every action can be inverted.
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
	-- who caused it: a person ('user') or syncing with the origin playlist ('sync')
	source text not null default 'user' check (source in ('user', 'sync')),
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade
);
-- edits proposed by editors. nothing here touches the list until an owner approves it;
-- approval applies the actions as one batch in sharedlist_actions (batch_id), credited to the author.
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
CREATE TABLE IF NOT EXISTS "sharedlist_invites" (
	id integer primary key autoincrement,
	sharedlist_id integer not null,
	token text not null unique,
	created_by integer not null,
	created_at datetime default current_timestamp,
	expires_at integer not null,
	role text not null default 'editor' check (role in ('editor', 'viewer')),
	revoked integer not null default 0,
	foreign key (sharedlist_id) references sharedlists(id) on delete cascade,
	foreign key (created_by) references users(id) on delete cascade
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_users_username ON users(username);
CREATE UNIQUE INDEX IF NOT EXISTS idx_sessions_token ON sessions(session_token);
CREATE INDEX IF NOT EXISTS idx_sharedlist_tracks_position ON sharedlist_tracks(sharedlist_id, position);
CREATE INDEX IF NOT EXISTS idx_sharedlist_members_user ON sharedlist_members(user_id);
CREATE INDEX IF NOT EXISTS idx_actions_list ON sharedlist_actions(sharedlist_id, id);
CREATE INDEX IF NOT EXISTS idx_suggestions_list ON sharedlist_suggestions(sharedlist_id, status);
CREATE INDEX IF NOT EXISTS idx_tracks_isrc ON tracks(isrc);
