#include <iostream>
#include <algorithm>
#include <unordered_set>
#include "include/sharedlist.hpp"

using namespace std;

Sharedlist::Sharedlist(const Database* _db) : db(_db) {}

Sharedlist::Sharedlist() {}

Sharedlist::~Sharedlist() {}

// appends one row to the log; returns its id, or -1. batch_id 0 = none yet.
static long long logAction(const Database* db, int list_id, int actor_id, const Action& a,
		long long batch_id, const string& status, const string& reason, const string& source = "user") {
	const string sql = "insert into sharedlist_actions (sharedlist_id, actor_id, kind, payload, batch_id, status, reason, source)"
		" values (?, ?, ?, ?, ?, ?, ?, ?)";
	DbValue batch = batch_id > 0 ? DbValue(static_cast<int64_t>(batch_id)) : DbValue(nullptr);
	DbParams params = {list_id, actor_id, kindName(a.kind), a.toJson(), batch, status, reason, source};
	if (db->prepareStatement(sql, params) == 1) return -1;
	return db->lastInsertId();
}

static string scalarString(const Database* db, const string& sql, const DbParams& params) {
	auto rows = db->query<StringModel>(sql, params);
	return rows.empty() ? "" : rows[0].value;
}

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
	int id = sharedlists[0].id;

	// first creation: the owner becomes a member, recorded in the log like any other action.
	// (add_member can't mint owners, so this bypasses apply() deliberately)
	if (roleOf(id, user_id).empty()) {
		db->execute("BEGIN IMMEDIATE");
		DbParams member = {id, user_id};
		Action a;
		a.kind = ActionKind::AddMember;
		a.user_id = user_id;
		a.new_value = "owner";
		if (db->prepareStatement("insert into sharedlist_members (sharedlist_id, user_id, role) values (?, ?, 'owner')", member) == 1
			|| logAction(db, id, user_id, a, 0, "applied", "") < 0) {
			db->execute("ROLLBACK");
			return -1;
		}
		db->execute("COMMIT");
	}
	cout << "created sharedlist id: " << id << endl;
	return id;
}

// one applied log entry and who caused it ("user" | "sync")
struct LoggedAction {
	optional<Action> action;
	string source;
	static LoggedAction fromRow(sqlite3_stmt* stmt) {
		auto text = [&](int i) {
			const unsigned char* t = sqlite3_column_text(stmt, i);
			return t ? string(reinterpret_cast<const char*>(t)) : string();
		};
		return {Action::fromRecord(text(0), text(1)), text(2)};
	}
};

static vector<LoggedAction> contentLog(const Database* db, int sharedlist_id) { // oldest first
	return db->query<LoggedAction>("select kind, payload, source from sharedlist_actions where sharedlist_id = ?"
		" and status = 'applied' and kind in ('add_track', 'remove_track', 'change_meta') order by id", {sharedlist_id});
}

int Sharedlist::saveSharedlistMeta(int sharedlist_id, const CatalogPlaylist& meta) const {
	unordered_set<string> edited;
	for (auto& e : contentLog(db, sharedlist_id)) {
		if (e.action && e.action->kind == ActionKind::ChangeMeta && e.source == "user") edited.insert(e.action->field);
	}
	auto keep = [&](const char* field) { return static_cast<int>(edited.count(field)); };
	const string sql = "update sharedlists set name = case when ? then name else ? end,"
		" description = case when ? then description else ? end, image_url = case when ? then image_url else ? end,"
		" origin_owner = ?, snapshot_id = ? where id = ?";
	DbParams params = {keep("name"), meta.name, keep("description"), meta.description, keep("image_url"), meta.image_url,
		meta.owner, meta.snapshot, sharedlist_id};
	return db->prepareStatement(sql, params);
}

// the column holding each service's own id for a track
static const char* serviceIdColumn(const string& service) {
	if (service == "spotify") return "spotify_id";
	if (service == "apple") return "apple_id";
	return nullptr;
}

int Sharedlist::addSharedlistTracks(const vector<CatalogTrack>& tracks_vec) const {
	// keyed by recording (ISRC): releases of one recording share a row. the first id seen for a
	// service stays as its playable one; metadata follows the latest fetch.
	int failed = 0;
	db->execute("BEGIN");
	for (auto& track : tracks_vec) {
		const char* id_col = serviceIdColumn(track.service);
		if (!id_col) { failed++; continue; }
		const string col = id_col;
		const string sql = "insert into tracks (track_key, " + col + ", name, artists, album, album_id, duration_ms, image_url, explicit, release_date, isrc)"
			" values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"
			" on conflict(track_key) do update set " + col + " = coalesce(nullif(tracks." + col + ", ''), excluded." + col + "),"
			" name = excluded.name, artists = excluded.artists, album = excluded.album,"
			" album_id = excluded.album_id, duration_ms = excluded.duration_ms, image_url = excluded.image_url,"
			" explicit = excluded.explicit, release_date = excluded.release_date,"
			" isrc = coalesce(nullif(excluded.isrc, ''), tracks.isrc)";
		DbParams params = {track.key(), track.id, track.name, track.artistNames(), track.album, track.album_id,
			static_cast<int64_t>(track.duration_ms), track.image_url, static_cast<int>(track.explicit_), track.release_date,
			track.isrc};
		if (db->prepareStatement(sql, params) == 1) failed++;
	}
	db->execute("COMMIT");

	if (failed) {
		cerr << "failed to insert " << failed << " of " << tracks_vec.size() << " tracks" << endl;
		return -1;
	}
	return 0;
}

string Sharedlist::roleOf(int sharedlist_id, int user_id) const {
	return scalarString(db, "select role from sharedlist_members where sharedlist_id = ? and user_id = ?",
		{sharedlist_id, user_id});
}

vector<MemberModel> Sharedlist::getMembers(int sharedlist_id) const {
	const string sql = "select m.user_id, u.username, coalesce(sp.display_name, u.username),"
		" coalesce(sp.image_url, ''), m.role, coalesce(m.added_at, '')"
		" from sharedlist_members m join users u on u.id = m.user_id"
		" left join spotify_profiles sp on sp.user_id = m.user_id"
		" where m.sharedlist_id = ? order by m.role = 'owner' desc, m.added_at, m.user_id";
	return db->query<MemberModel>(sql, {sharedlist_id});
}

vector<SharedlistSummaryModel> Sharedlist::getMemberSharedlists(int user_id) const {
	const string sql =
		"select sl.id, coalesce(sl.name, ''), coalesce(sl.image_url, ''), m.role,"
		" coalesce(sp.display_name, u.username, ''),"
		" (select count(*) from sharedlist_tracks st where st.sharedlist_id = sl.id)"
		" from sharedlist_members m"
		" join sharedlists sl on sl.id = m.sharedlist_id"
		" join users u on u.id = sl.owner_id"
		" left join spotify_profiles sp on sp.user_id = sl.owner_id"
		" where m.user_id = ? order by m.added_at desc, sl.id desc";
	return db->query<SharedlistSummaryModel>(sql, {user_id});
}

int Sharedlist::createInvite(int sharedlist_id, int created_by, const string& token, const string& role, int64_t expires_at) const {
	const string sql = "insert into sharedlist_invites (sharedlist_id, token, created_by, role, expires_at) values (?, ?, ?, ?, ?)";
	return db->prepareStatement(sql, {sharedlist_id, token, created_by, role, expires_at});
}

int Sharedlist::revokeInvites(int sharedlist_id) const {
	return db->prepareStatement("update sharedlist_invites set revoked = 1 where sharedlist_id = ? and revoked = 0", {sharedlist_id});
}

// the invite authorizes one add_member of the joiner, logged with the joiner as actor.
// joining a list you're already in is a no-op success (your role is unchanged).
Sharedlist::JoinResult Sharedlist::joinByInvite(const string& token, int user_id, int64_t now) const {
	JoinResult out;
	auto list = db->query<IntModel>("select sharedlist_id from sharedlist_invites"
		" where token = ? and revoked = 0 and expires_at > ?", {token, now});
	if (list.size() != 1) return out;
	int list_id = static_cast<int>(list[0].value);
	string invite_role = scalarString(db, "select role from sharedlist_invites where token = ?", {token});

	string current = roleOf(list_id, user_id);
	if (!current.empty()) {
		out.sharedlist_id = list_id;
		out.role = current;
		out.already_member = true;
		return out;
	}

	Action a;
	a.kind = ActionKind::AddMember;
	a.user_id = user_id;
	a.new_value = invite_role;
	ApplyResult res = applyAs(list_id, user_id, "invitee", {a});
	if (!res.ok || res.results.size() != 1) return out;
	if (res.results[0].status != "applied") {
		// lost a race with another join of the same user: still a member, so still a success
		current = roleOf(list_id, user_id);
		if (current.empty()) return out;
		out.already_member = true;
		invite_role = current;
	}
	out.sharedlist_id = list_id;
	out.role = invite_role;
	return out;
}

int Sharedlist::findUserId(const string& username) const {
	auto rows = db->query<IntModel>("select id from users where username = ?", {username});
	return rows.empty() ? -1 : static_cast<int>(rows[0].value);
}

// applied content changes made by people (not sync), newest batch first, in apply order within it
static const string ACTIVITY_SELECT =
	"select a.id, coalesce(a.batch_id, a.id), a.actor_id, coalesce(sp.display_name, u.username, ''), a.kind, a.payload,"
	" coalesce(a.created_at, ''), coalesce(dsp.display_name, du.username, ''), a.sharedlist_id, coalesce(sl.name, '')"
	" from sharedlist_actions a"
	" join sharedlists sl on sl.id = a.sharedlist_id"
	" left join users u on u.id = a.actor_id"
	" left join spotify_profiles sp on sp.user_id = a.actor_id"
	" left join sharedlist_suggestions s on s.sharedlist_id = a.sharedlist_id and s.batch_id = a.batch_id"
	" left join users du on du.id = s.decided_by"
	" left join spotify_profiles dsp on dsp.user_id = s.decided_by"
	" where a.status = 'applied' and a.source = 'user'"
	" and a.kind in ('add_track', 'remove_track', 'move_track', 'change_meta')";
static const string ACTIVITY_ORDER = " order by coalesce(a.batch_id, a.id) desc, a.id limit ?";

vector<ActivityModel> Sharedlist::activity(int sharedlist_id, int limit) const {
	return db->query<ActivityModel>(ACTIVITY_SELECT + " and a.sharedlist_id = ?" + ACTIVITY_ORDER, {sharedlist_id, limit});
}

vector<ActivityModel> Sharedlist::activityForUser(int user_id, int limit) const {
	return db->query<ActivityModel>(ACTIVITY_SELECT
		+ " and a.sharedlist_id in (select sharedlist_id from sharedlist_members where user_id = ?)" + ACTIVITY_ORDER,
		{user_id, limit});
}

vector<ActionRecordModel> Sharedlist::history(int sharedlist_id, long long since_id, int limit) const {
	const string sql = "select a.id, a.actor_id, coalesce(u.username, ''), a.kind, a.payload,"
		" coalesce(a.batch_id, 0), a.status, coalesce(a.reason, ''), a.created_at"
		" from sharedlist_actions a left join users u on u.id = a.actor_id"
		" where a.sharedlist_id = ? and a.id > ? order by a.id limit ?";
	return db->query<ActionRecordModel>(sql, {sharedlist_id, static_cast<int64_t>(since_id), limit});
}

bool Sharedlist::getSharedlistInfo(int sharedlist_id, SharedlistInfoModel& info) const {
	const string sql =
		"select coalesce(sp.display_name, u.username), coalesce(sl.created_at, ''), sl.origin_type, sl.origin_id,"
		" (select count(*) from sharedlist_tracks st where st.sharedlist_id = sl.id),"
		" (select coalesce(sum(t.duration_ms), 0) from sharedlist_tracks st"
		"  join tracks t on t.track_key = st.track_key where st.sharedlist_id = sl.id),"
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
		// tracks from another service may have no spotify id (or any of these): never read a null
		"select coalesce(t.name, ''), coalesce(t.artists, ''), coalesce(t.album, ''), coalesce(t.spotify_id, ''),"
		" coalesce(t.duration_ms, 0), coalesce(t.image_url, ''), coalesce(t.explicit, 0), coalesce(t.apple_id, '')"
		" from tracks t"
		" join sharedlist_tracks st on st.track_key = t.track_key"
		" where st.sharedlist_id = ? order by st.position, st.id"
		" limit ? offset ?";
	DbParams params = {sharedlist_id, limit + 1, offset};
	return db->query<TrackModel>(sql, params);
}

static vector<string> loadOrder(const Database* db, int sharedlist_id) {
	auto rows = db->query<StringModel>(
		"select track_key from sharedlist_tracks where sharedlist_id = ? order by position, id", {sharedlist_id});
	vector<string> order;
	order.reserve(rows.size());
	for (auto& r : rows) order.push_back(std::move(r.value));
	return order;
}

int Sharedlist::syncSharedlistTracks(const vector<CatalogTrack>& tracks_vec, int sharedlist_id, int actor_id, bool complete) const {
	vector<string> current = loadOrder(db, sharedlist_id);
	unordered_set<string> have(current.begin(), current.end());

	// origin may list a track twice; the list holds each once, first occurrence wins
	unordered_set<string> want;
	vector<string> want_order;
	for (auto& t : tracks_vec) {
		string key = t.key();
		if (want.insert(key).second) want_order.push_back(key);
	}

	// where each track came from, replayed from the log
	unordered_set<string> from_origin; // in the list because the origin had it
	unordered_set<string> ever_origin; // the origin has brought it in at some point
	unordered_set<string> dismissed;   // the origin brought it in and a person took it out
	for (auto& e : contentLog(db, sharedlist_id)) {
		if (!e.action) continue;
		const string& key = e.action->track_id;
		if (e.action->kind == ActionKind::AddTrack) {
			dismissed.erase(key);
			if (e.source == "sync") { from_origin.insert(key); ever_origin.insert(key); }
			else from_origin.erase(key);
		} else if (e.action->kind == ActionKind::RemoveTrack) {
			from_origin.erase(key);
			if (e.source == "user" && ever_origin.count(key)) dismissed.insert(key);
		}
	}

	vector<Action> batch;
	for (auto& id : current) {
		if (complete && !want.count(id) && from_origin.count(id)) {
			Action a;
			a.kind = ActionKind::RemoveTrack;
			a.track_id = id;
			batch.push_back(std::move(a));
		}
	}
	for (auto& id : want_order) {
		if (!have.count(id) && !dismissed.count(id)) {
			Action a;
			a.kind = ActionKind::AddTrack;
			a.track_id = id;
			batch.push_back(std::move(a));
		}
	}
	if (batch.empty()) return 0;

	ApplyResult res = apply(sharedlist_id, actor_id, std::move(batch), "sync");
	if (!res.ok) {
		cerr << "failed to sync sharedlist " << sharedlist_id << ": " << res.error << endl;
		return -1;
	}
	int rejected = 0;
	for (auto& r : res.results) if (r.status == "rejected") rejected++;
	if (rejected) {
		cerr << "sync of sharedlist " << sharedlist_id << ": " << rejected << " of "
			<< res.results.size() << " actions rejected" << endl;
		return -1;
	}
	return 0;
}

Sharedlist::ApplyResult Sharedlist::apply(int list_id, int actor_id, vector<Action> actions, const string& source) const {
	string role = roleOf(list_id, actor_id);
	if (role.empty()) {
		ApplyResult out;
		out.http = 403;
		out.error = "forbidden";
		return out;
	}
	return applyAs(list_id, actor_id, std::move(role), std::move(actions), source);
}

Sharedlist::ApplyResult Sharedlist::applyAs(int list_id, int actor_id, string role, vector<Action> actions,
		const string& source) const {
	ApplyResult out;
	for (auto& a : actions) {
		if (!canPerform(role, a, actor_id)) {
			out.http = 403;
			out.error = string("forbidden: ") + kindName(a.kind);
			return out;
		}
	}
	if (actions.empty()) {
		out.ok = true;
		return out;
	}

	if (!db->execute("BEGIN IMMEDIATE")) {
		out.http = 500;
		out.error = "db busy";
		return out;
	}

	// track order is loaded once, mutated in memory, and written back once at the end
	vector<string> order;
	unordered_set<string> have;
	bool loaded = false, dirty = false, fail = false;
	auto load = [&]() {
		if (loaded) return;
		order = loadOrder(db, list_id);
		have.insert(order.begin(), order.end());
		loaded = true;
	};
	auto exec = [&](const string& sql, const DbParams& p) {
		if (db->prepareStatement(sql, p) == 1) { fail = true; return false; }
		return true;
	};

	for (auto& a : actions) {
		string reason; // non-empty => rejected, state untouched

		if (!canPerform(role, a, actor_id)) {
			reason = "no longer a member"; // the actor left earlier in this batch
		} else switch (a.kind) {
		case ActionKind::AddTrack: {
			load();
			if (scalarString(db, "select track_key from tracks where track_key = ?", {a.track_id}).empty()) {
				reason = "unknown track";
			} else if (have.count(a.track_id)) {
				reason = "already in list";
			} else {
				int size = static_cast<int>(order.size());
				int pos = (a.position < 0 || a.position > size) ? size : a.position;
				order.insert(order.begin() + pos, a.track_id);
				have.insert(a.track_id);
				a.position = pos;
				dirty = true;
			}
			break;
		}
		case ActionKind::RemoveTrack: {
			load();
			auto it = find(order.begin(), order.end(), a.track_id);
			if (it == order.end()) {
				reason = "not in list";
			} else {
				a.position = static_cast<int>(it - order.begin());
				order.erase(it);
				have.erase(a.track_id);
				dirty = true;
			}
			break;
		}
		case ActionKind::MoveTrack: {
			load();
			auto it = find(order.begin(), order.end(), a.track_id);
			if (it == order.end()) {
				reason = "not in list";
				break;
			}
			int from = static_cast<int>(it - order.begin());
			int to = min(a.position, static_cast<int>(order.size()) - 1);
			if (to == from) {
				reason = "no change";
				break;
			}
			order.erase(it);
			order.insert(order.begin() + to, a.track_id);
			a.from = from;
			a.position = to;
			dirty = true;
			break;
		}
		case ActionKind::ChangeMeta: {
			const char* col = a.field == "name" ? "name"
				: a.field == "description" ? "description"
				: a.field == "image_url" ? "image_url" : nullptr;
			if (!col) {
				reason = "unknown field";
				break;
			}
			string old = scalarString(db, string("select coalesce(") + col + ", '') from sharedlists where id = ?", {list_id});
			if (old == a.new_value) {
				reason = "no change";
				break;
			}
			exec(string("update sharedlists set ") + col + " = ? where id = ?", {a.new_value, list_id});
			a.old_value = old;
			break;
		}
		case ActionKind::AddMember: {
			if (!isAssignableRole(a.new_value)) {
				reason = "invalid role";
			} else if (scalarString(db, "select username from users where id = ?", {a.user_id}).empty()) {
				reason = "no such user";
			} else if (!roleOf(list_id, a.user_id).empty()) {
				reason = "already a member";
			} else {
				exec("insert into sharedlist_members (sharedlist_id, user_id, role) values (?, ?, ?)",
					{list_id, a.user_id, a.new_value});
			}
			break;
		}
		case ActionKind::RemoveMember: {
			string target = roleOf(list_id, a.user_id);
			if (target.empty()) {
				reason = "not a member";
			} else if (target == "owner") {
				reason = "cannot remove the owner";
			} else if (exec("delete from sharedlist_members where sharedlist_id = ? and user_id = ?", {list_id, a.user_id})) {
				a.old_value = target;
				if (a.user_id == actor_id) role = "";
			}
			break;
		}
		case ActionKind::ChangeRole: {
			string target = roleOf(list_id, a.user_id);
			if (target.empty()) {
				reason = "not a member";
			} else if (target == "owner") {
				reason = "cannot change the owner's role";
			} else if (!isAssignableRole(a.new_value)) {
				reason = "invalid role";
			} else if (target == a.new_value) {
				reason = "no change";
			} else if (exec("update sharedlist_members set role = ? where sharedlist_id = ? and user_id = ?",
					{a.new_value, list_id, a.user_id})) {
				a.old_value = target;
			}
			break;
		}
		}
		if (fail) break;

		string status = reason.empty() ? "applied" : "rejected";
		long long id = logAction(db, list_id, actor_id, a, out.batch_id, status, reason, source);
		if (id < 0) { fail = true; break; }
		if (out.batch_id == 0) {
			// a batch is named after its first action
			out.batch_id = id;
			if (!exec("update sharedlist_actions set batch_id = id where id = ?", {static_cast<int64_t>(id)})) break;
		}
		out.results.push_back({id, a.kind, status, reason});
	}

	if (!fail && dirty) {
		exec("delete from sharedlist_tracks where sharedlist_id = ?", {list_id});
		for (size_t i = 0; i < order.size() && !fail; i++) {
			exec("insert into sharedlist_tracks (sharedlist_id, track_key, position) values (?, ?, ?)",
				{list_id, order[i], static_cast<int>(i)});
		}
	}

	if (fail) {
		db->execute("ROLLBACK");
		out.results.clear();
		out.http = 500;
		out.error = "db error";
		return out;
	}
	db->execute("COMMIT");
	out.ok = true;
	return out;
}

// --- suggestions ---

static string actionsToJson(const vector<Action>& actions) {
	vector<crow::json::wvalue> items;
	for (auto& a : actions) {
		crow::json::wvalue item;
		item["kind"] = kindName(a.kind);
		item["payload"] = crow::json::load(a.toJson());
		items.push_back(std::move(item));
	}
	return crow::json::wvalue(std::move(items)).dump();
}

vector<Action> Sharedlist::suggestionActions(const string& actions_json) {
	vector<Action> out;
	auto body = crow::json::load(actions_json);
	if (!body || body.t() != crow::json::type::List) return out;
	for (auto& item : body) {
		if (!item.has("kind") || !item.has("payload")) continue;
		auto a = Action::fromRecord(item["kind"].s(), crow::json::wvalue(item["payload"]).dump());
		if (a) out.push_back(std::move(*a));
	}
	return out;
}

long long Sharedlist::suggest(int list_id, int author_id, const vector<Action>& actions) const {
	if (actions.empty()) return -1;
	const string sql = "insert into sharedlist_suggestions (sharedlist_id, author_id, actions) values (?, ?, ?)";
	if (db->prepareStatement(sql, {list_id, author_id, actionsToJson(actions)}) == 1) return -1;
	return db->lastInsertId();
}

vector<SuggestionModel> Sharedlist::listSuggestions(int list_id, const string& status, int limit) const {
	const string sql =
		"select s.id, s.author_id, coalesce(sp.display_name, u.username, ''), s.actions, s.status,"
		" coalesce(s.note, ''), coalesce(s.created_at, ''), coalesce(dsp.display_name, du.username, ''),"
		" coalesce(s.decided_at, ''), coalesce(s.batch_id, 0)"
		" from sharedlist_suggestions s"
		" left join users u on u.id = s.author_id"
		" left join spotify_profiles sp on sp.user_id = s.author_id"
		" left join users du on du.id = s.decided_by"
		" left join spotify_profiles dsp on dsp.user_id = s.decided_by"
		" where s.sharedlist_id = ? and (? = '' or s.status = ?)"
		" order by s.id desc limit ?";
	return db->query<SuggestionModel>(sql, {list_id, status, status, limit});
}

Sharedlist::DecideResult Sharedlist::decideSuggestion(int list_id, long long suggestion_id, int actor_id,
		const string& decision, const string& note) const {
	DecideResult out;
	auto fail = [&](int http, const string& error) { out.http = http; out.error = error; return out; };

	auto rows = db->query<SuggestionModel>(
		"select id, author_id, '', actions, status, '', '', '', '', 0 from sharedlist_suggestions"
		" where id = ? and sharedlist_id = ?", {static_cast<int64_t>(suggestion_id), list_id});
	if (rows.size() != 1) return fail(404, "no such suggestion");
	const SuggestionModel& s = rows[0];

	string role = roleOf(list_id, actor_id);
	if (decision == "withdraw") {
		if (s.author_id != actor_id) return fail(403, "only the author can withdraw a suggestion");
	} else if (decision == "approve" || decision == "reject") {
		if (role != "owner") return fail(403, "only an owner can approve or reject");
	} else {
		return fail(400, "decision must be approve, reject, or withdraw");
	}

	// claim it: only one decision ever lands, even with two owners clicking at once
	string new_status = decision == "approve" ? "approved" : decision == "reject" ? "rejected" : "withdrawn";
	const string claim = "update sharedlist_suggestions set status = ?, note = ?, decided_by = ?,"
		" decided_at = current_timestamp where id = ? and status = 'pending'";
	if (db->prepareStatement(claim, {new_status, note, actor_id, static_cast<int64_t>(suggestion_id)}) == 1) {
		return fail(500, "db error");
	}
	if (db->changes() == 0) return fail(409, "suggestion was already " + s.status);

	if (decision == "approve") {
		// credited to the author, authorized by the approval. per-action conflicts (already in
		// list, ...) are logged as rejected like any batch; only a db failure undoes the claim.
		out.applied = applyAs(list_id, s.author_id, "approved", suggestionActions(s.actions));
		if (!out.applied.ok) {
			db->prepareStatement("update sharedlist_suggestions set status = 'pending', note = null,"
				" decided_by = null, decided_at = null where id = ?", {static_cast<int64_t>(suggestion_id)});
			return fail(out.applied.http, out.applied.error);
		}
		db->prepareStatement("update sharedlist_suggestions set batch_id = ? where id = ?",
			{static_cast<int64_t>(out.applied.batch_id), static_cast<int64_t>(suggestion_id)});
	}
	out.ok = true;
	return out;
}

// --- catalog ---

optional<TrackModel> Sharedlist::getTrack(const string& track_key) const {
	auto rows = db->query<TrackModel>(
		"select coalesce(name, ''), coalesce(artists, ''), coalesce(album, ''), coalesce(spotify_id, ''),"
		" coalesce(duration_ms, 0), coalesce(image_url, ''), coalesce(explicit, 0)"
		" from tracks where track_key = ?", {track_key});
	if (rows.empty()) return nullopt;
	return rows[0];
}

unordered_set<string> Sharedlist::trackIdsInList(int list_id) const {
	auto order = loadOrder(db, list_id);
	return unordered_set<string>(order.begin(), order.end());
}

string Sharedlist::userCountry(int user_id) const {
	return scalarString(db, "select coalesce(country, '') from spotify_profiles where user_id = ?", {user_id});
}

int Sharedlist::setServiceId(const string& track_key, const string& service, const string& id, bool only_if_missing) const {
	const char* col = serviceIdColumn(service);
	if (!col) return 1;
	DbValue v = id.empty() ? DbValue(nullptr) : DbValue(id);
	string sql = string("update tracks set ") + col + " = ? where track_key = ?";
	if (only_if_missing) sql += string(" and coalesce(") + col + ", '') = ''";
	return db->prepareStatement(sql, {v, track_key});
}

optional<TrackFactsModel> Sharedlist::getTrackFacts(const string& track_key) const {
	auto rows = db->query<TrackFactsModel>(
		"select coalesce(isrc, ''), coalesce(name, ''), coalesce(artists, ''), coalesce(duration_ms, 0),"
		" coalesce(apple_id, '') from tracks where track_key = ?", {track_key});
	if (rows.empty()) return nullopt;
	return rows[0];
}
