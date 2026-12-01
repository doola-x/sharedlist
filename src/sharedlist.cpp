#include <iostream>
#include <unordered_set>
#include "include/sharedlist.hpp"

using namespace std;

const string SPOTIFY_BASE_URL = "https://api.spotify.com/v1/";

Sharedlist::Sharedlist(const Database* _db, const HttpClient* _http) : db(_db), http(_http) {}

Sharedlist::Sharedlist() {}

Sharedlist::~Sharedlist() {}

int Sharedlist::createSharedlist(int user_id, const string& origin_type, const string& origin_id) const {
	const string sql = "insert or ignore into sharedlists"
		" (owner_id, origin_type, origin_id, spotify_id, apple_id)"
		" values (?, ?, ?, '', '')";
	DbParams params = {user_id, origin_type, origin_id};

	if (db->prepareStatement(sql, params) == 1) {
		return -1;
	}

	const string fetch_sql = "select id, owner_id, origin_type, origin_id, spotify_id, apple_id from sharedlists"
		" where owner_id = ? and origin_id = ? order by id desc limit 1";
	DbParams fetch_params = {user_id, origin_id};
	vector<SharedlistModel> sharedlists = db->query<SharedlistModel>(fetch_sql, fetch_params);
	if (sharedlists.empty()) {
		cerr << "could not read back sharedlist for owner " << user_id
			<< " origin " << origin_id << endl;
		return -1;
	}
	int sharedlist_id = sharedlists[0].id;

	const string member_sql = "insert or ignore into sharedlist_members (sharedlist_id, user_id, role)"
		" values (?, ?, 'owner')";
	DbParams member_params = {sharedlist_id, user_id};
	if (db->prepareStatement(member_sql, member_params) == 1) {
		cerr << "could not add owner " << user_id << " as member of sharedlist " << sharedlist_id << endl;
		return -1;
	}

	cout << "created sharedlist id: " << sharedlist_id << endl;
	return sharedlist_id;
}

vector<SharedlistTrackModel> Sharedlist::fetchSpotifyTracks(
	const string& user_token,
	const string& origin_id
) const {
	const string url = SPOTIFY_BASE_URL + "playlists/" + origin_id +
		"/items?fields=next,total,items(item(album(id,name,release_date,images),artists(id,name),id,name,duration_ms,explicit))";
	string response = http->request(url, "GET", "", "", "", user_token);

	auto tracks = crow::json::load(response);
	crow::json::rvalue next = tracks["next"];
	crow::json::rvalue total = tracks["total"];

	vector<SharedlistTrackModel> tracks_vec;
	tracks_vec.reserve(total.i());
	bool done = false;

	while (!done) {
		for (auto& item : tracks["items"]) {
			if (auto val = item["item"]["id"]; val.t() == crow::json::type::Null || val.s() == "") {
				cout << "track id is null, skipping" << endl;
				continue;
			}
			tracks_vec.emplace_back(SharedlistTrackModel::fromJson(item["item"]));
		}
		if (auto val = tracks["next"]; val.t() == crow::json::type::Null) {
			done = true;
			continue;
		} else {
			next = tracks["next"];
		}
		response = http->request(next.s(), "GET", "", "", "", user_token);
		tracks = crow::json::load(response);
	}

	return tracks_vec;
}

bool Sharedlist::fetchSpotifyPlaylistMeta(const string& user_token, const string& origin_id, SharedlistMetaModel& meta) const {
	const string url = SPOTIFY_BASE_URL + "playlists/" + origin_id +
		"?fields=name,description,snapshot_id,images(url),owner(display_name)";
	auto body = crow::json::load(http->request(url, "GET", "", "", "", user_token));
	if (!body || !body.has("name")) return false;
	meta = SharedlistMetaModel::fromJson(body);
	return true;
}

int Sharedlist::saveSharedlistMeta(int sharedlist_id, const SharedlistMetaModel& meta) const {
	const string sql = "update sharedlists set name = ?, description = ?, image_url = ?,"
		" origin_owner = ?, snapshot_id = ? where id = ?";
	DbParams params = {meta.name, meta.description, meta.image_url, meta.owner, meta.snapshot_id, sharedlist_id};
	return db->prepareStatement(sql, params);
}

int Sharedlist::addSharedlistTracks(const vector<SharedlistTrackModel>& tracks_vec) const {
	// upsert so tracks cached before the metadata columns existed get backfilled
	const string sql = "insert into tracks (origin_id, spotify_id, name, artists, album, album_id, duration_ms, image_url, explicit, release_date)"
		" values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"
		" on conflict(origin_id) do update set name = excluded.name, artists = excluded.artists, album = excluded.album,"
		" album_id = excluded.album_id, duration_ms = excluded.duration_ms, image_url = excluded.image_url,"
		" explicit = excluded.explicit, release_date = excluded.release_date";

	int failed = 0;
	db->execute("BEGIN");
	for (auto& track : tracks_vec) {
		string artists_str;
		for (size_t i = 0; i < track.artists.size(); i++) {
			if (i > 0) artists_str += ", ";
			artists_str += track.artists[i];
		}
		DbParams params = {track.id, track.id, track.name, artists_str, track.album, track.albumId,
			static_cast<int64_t>(track.duration_ms), track.image_url, static_cast<int>(track.explicit_), track.release_date};
		if (db->prepareStatement(sql, params) == 1) failed++;
	}
	db->execute("COMMIT");

	if (failed) {
		cerr << "failed to insert " << failed << " of " << tracks_vec.size() << " tracks" << endl;
		return -1;
	}
	return 0;
}

bool Sharedlist::isOwner(int sharedlist_id, int user_id) const {
	const string sql = "select id, owner_id, origin_type, origin_id, coalesce(spotify_id, ''), coalesce(apple_id, '')"
		" from sharedlists where id = ? and owner_id = ?";
	DbParams params = {sharedlist_id, user_id};
	return db->query<SharedlistModel>(sql, params).size() == 1;
}

bool Sharedlist::isMember(int sharedlist_id, int user_id) const {
	const string sql = "select id from sharedlist_members where sharedlist_id = ? and user_id = ?";
	DbParams params = {sharedlist_id, user_id};
	return db->query<IdModel>(sql, params).size() == 1;
}

int Sharedlist::createInvite(int sharedlist_id, int created_by, const string& token, int64_t expires_at) const {
	const string sql = "insert into sharedlist_invites (sharedlist_id, token, created_by, expires_at) values (?, ?, ?, ?)";
	DbParams params = {sharedlist_id, token, created_by, expires_at};
	return db->prepareStatement(sql, params);
}

int Sharedlist::revokeInvites(int sharedlist_id) const {
	const string sql = "update sharedlist_invites set revoked = 1 where sharedlist_id = ? and revoked = 0";
	DbParams params = {sharedlist_id};
	return db->prepareStatement(sql, params);
}

// returns the joined sharedlist id, or -1 if the token is unknown, expired, revoked,
// or the insert failed. joining a list you're already in is a no-op success.
int Sharedlist::joinByInvite(const string& token, int user_id, int64_t now) const {
	const string sql = "select sharedlist_id from sharedlist_invites"
		" where token = ? and revoked = 0 and expires_at > ?";
	DbParams params = {token, now};
	vector<IdModel> rows = db->query<IdModel>(sql, params);
	if (rows.size() != 1) return -1;
	int sharedlist_id = rows[0].id;

	const string join_sql = "insert or ignore into sharedlist_members (sharedlist_id, user_id, role)"
		" values (?, ?, 'member')";
	DbParams join_params = {sharedlist_id, user_id};
	if (db->prepareStatement(join_sql, join_params) == 1) return -1;
	return sharedlist_id;
}

vector<MemberModel> Sharedlist::getMembers(int sharedlist_id) const {
	const string sql =
		"select m.user_id, coalesce(sp.display_name, u.username, ''), coalesce(sp.image_url, ''),"
		" m.role, coalesce(m.joined_at, '')"
		" from sharedlist_members m join users u on u.id = m.user_id"
		" left join spotify_profiles sp on sp.user_id = m.user_id"
		" where m.sharedlist_id = ? order by m.role = 'owner' desc, m.joined_at, m.id";
	DbParams params = {sharedlist_id};
	return db->query<MemberModel>(sql, params);
}

// every sharedlist the user belongs to, most recently joined first
vector<SharedlistSummaryModel> Sharedlist::getMemberSharedlists(int user_id) const {
	const string sql =
		"select sl.id, coalesce(sl.name, ''), coalesce(sl.image_url, ''), m.role,"
		" coalesce(sp.display_name, u.username, ''),"
		" (select count(*) from sharedlist_tracks st where st.sharedlist_id = sl.id)"
		" from sharedlist_members m"
		" join sharedlists sl on sl.id = m.sharedlist_id"
		" join users u on u.id = sl.owner_id"
		" left join spotify_profiles sp on sp.user_id = sl.owner_id"
		" where m.user_id = ? order by m.joined_at desc, m.id desc";
	DbParams params = {user_id};
	return db->query<SharedlistSummaryModel>(sql, params);
}

// never removes the owner; that would orphan the sharedlist
int Sharedlist::removeMember(int sharedlist_id, int user_id) const {
	const string sql = "delete from sharedlist_members where sharedlist_id = ? and user_id = ? and role != 'owner'";
	DbParams params = {sharedlist_id, user_id};
	return db->prepareStatement(sql, params);
}

bool Sharedlist::getSharedlistInfo(int sharedlist_id, SharedlistInfoModel& info) const {
	const string sql =
		"select coalesce(sp.display_name, u.username), coalesce(sl.created_at, ''), sl.origin_type, sl.origin_id,"
		" (select count(*) from sharedlist_tracks st where st.sharedlist_id = sl.id),"
		" (select coalesce(sum(t.duration_ms), 0) from sharedlist_tracks st"
		"  join tracks t on t.origin_id = st.origin_id where st.sharedlist_id = sl.id),"
		" coalesce(sl.name, ''), coalesce(sl.description, ''), coalesce(sl.image_url, ''), coalesce(sl.origin_owner, '')"
		" from sharedlists sl join users u on u.id = sl.owner_id"
		" left join spotify_profiles sp on sp.user_id = sl.owner_id where sl.id = ?";
	DbParams params = {sharedlist_id};
	vector<SharedlistInfoModel> rows = db->query<SharedlistInfoModel>(sql, params);
	if (rows.size() != 1) return false;
	info = rows[0];
	return true;
}

vector<TrackModel> Sharedlist::getSharedlistTracks(int sharedlist_id, int offset, int limit) const {
	const string sql =
		"select t.name, t.artists, t.album, t.spotify_id,"
		" coalesce(t.duration_ms, 0), coalesce(t.image_url, ''), coalesce(t.explicit, 0)"
		" from tracks t"
		" join sharedlist_tracks st on st.origin_id = t.origin_id"
		" where st.sharedlist_id = ? order by st.position, st.id"
		" limit ? offset ?";
	DbParams params = {sharedlist_id, limit + 1, offset};
	return db->query<TrackModel>(sql, params);
}

int Sharedlist::syncSharedlistTracks(const vector<SharedlistTrackModel>& tracks_vec, int sharedlist_id) const {
	// positions follow the order the origin returned. a track listed twice keeps its
	// first slot (one row per track per sharedlist), so positions stay dense.
	const string sql = "insert into sharedlist_tracks (sharedlist_id, origin_id, position)"
		" values (?, ?, ?)"
		" on conflict(sharedlist_id, origin_id) do update set position = excluded.position";

	int failed = 0;
	int position = 0;
	unordered_set<string> seen;
	db->execute("BEGIN");
	for (auto& track : tracks_vec) {
		if (!seen.insert(track.id).second) continue;
		DbParams params = {sharedlist_id, track.id, position++};
		if (db->prepareStatement(sql, params) == 1) failed++;
	}
	db->execute("COMMIT");

	if (failed) {
		cerr << "failed to sync " << failed << " of " << tracks_vec.size()
			<< " tracks to sharedlist " << sharedlist_id << endl;
		return -1;
	}
	return 0;
}
