// Exercises Sharedlist::apply / sync / invert against an in-memory sqlite db.
// build + run (from repo root, same flags as etc/buildcmds.txt, minus the server):
//   g++ -std=c++20 -I src/include -o /tmp/test_actions tests/test_actions.cpp \
//       src/sharedlist.cpp src/actions.cpp src/dal.cpp src/http_client.cpp \
//       src/include/sqlite3.o -lcurl -lcrypto && /tmp/test_actions database/schema.sql
#include <fstream>
#include <sstream>
#include "../src/include/sharedlist.hpp"
#include "../src/include/spotify_service.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { cerr << "FAIL line " << __LINE__ << ": " #cond << endl; failures++; } } while (0)

static string join(const vector<string>& v) {
	string s;
	for (auto& x : v) s += (s.empty() ? "" : ",") + x;
	return s;
}

int main(int argc, char** argv) {
	if (argc < 2) { cerr << "usage: test_actions schema.sql" << endl; return 2; }
	ifstream f(argv[1]);
	stringstream schema;
	schema << f.rdbuf();

	Database db(":memory:");
	db.open();
	db.execute(schema.str());
	db.execute("insert into users (id, username, hashword, salt) values (1,'alice','',''),(2,'bob','',''),(3,'carol','','')");
	// tracks without an ISRC are keyed "spotify:<id>"; the helpers below add / strip that prefix
	db.execute("insert into tracks (track_key, spotify_id, name) values ('spotify:t1','t1','one'),('spotify:t2','t2','two'),"
		"('spotify:t3','t3','three'),('spotify:t4','t4','four')");

	Sharedlist sl(&db);
	// a track as a service would hand it over (no ISRC: keyed "spotify:<id>")
	auto sp = [](const string& id, const string& isrc = "", const string& name = "") {
		CatalogTrack t; t.service = "spotify"; t.id = id; t.isrc = isrc; t.name = name; return t;
	};
	const int ALICE = 1, BOB = 2, CAROL = 3;

	auto order = [&](int id) {
		vector<string> v;
		for (auto& r : db.query<StringModel>(
				"select track_key from sharedlist_tracks where sharedlist_id = ? order by position", {id}))
			v.push_back(r.value.rfind("spotify:", 0) == 0 ? r.value.substr(8) : r.value);
		return join(v);
	};
	auto act = [](ActionKind k, const string& track = "", int pos = -1) {
		Action a; a.kind = k; a.track_id = track.empty() || track.find(':') != string::npos ? track : "spotify:" + track;
		a.position = pos; return a;
	};
	auto member = [](ActionKind k, int user, const string& role = "") {
		Action a; a.kind = k; a.user_id = user; a.new_value = role; return a;
	};
	auto lastStatus = [](const Sharedlist::ApplyResult& r) { return r.results.empty() ? string("-") : r.results.back().status; };

	// create + sync: owner membership, dedupe, origin order
	int id = sl.createSharedlist(ALICE, "spotify", "pl1");
	CHECK(id > 0);
	CHECK(sl.roleOf(id, ALICE) == "owner");
	CHECK(sl.createSharedlist(ALICE, "spotify", "pl1") == id); // idempotent, no second owner row
	CHECK(sl.getMembers(id).size() == 1);

	vector<CatalogTrack> origin = {sp("t1"), sp("t2"), sp("t3"), sp("t1")}; // dup
	CHECK(sl.syncSharedlistTracks(origin, id, ALICE) == 0);
	CHECK(order(id) == "t1,t2,t3");
	CHECK(sl.syncSharedlistTracks(origin, id, ALICE) == 0); // no diff, nothing logged
	long long since = sl.history(id, 0, 1000).back().id;

	// permissions: non-member and viewer-to-be are refused, whole batch, nothing written
	auto r = sl.apply(id, BOB, {act(ActionKind::AddTrack, "t4")});
	CHECK(!r.ok && r.http == 403);
	r = sl.apply(id, ALICE, {member(ActionKind::AddMember, BOB, "editor")});
	CHECK(r.ok && lastStatus(r) == "applied");
	r = sl.apply(id, ALICE, {member(ActionKind::AddMember, BOB, "editor")});
	CHECK(lastStatus(r) == "rejected"); // already a member
	r = sl.apply(id, ALICE, {member(ActionKind::AddMember, CAROL, "owner")});
	CHECK(lastStatus(r) == "rejected"); // owners can't be minted

	// editor: content only through suggestions an owner approves; membership never
	r = sl.apply(id, BOB, {act(ActionKind::AddTrack, "t4", 0)});
	CHECK(!r.ok && r.http == 403); // no direct edits
	CHECK(canSuggest("editor", act(ActionKind::AddTrack, "t4")));
	CHECK(!canSuggest("viewer", act(ActionKind::AddTrack, "t4")));
	CHECK(!canSuggest("editor", member(ActionKind::AddMember, CAROL, "viewer")));
	long long sid = sl.suggest(id, BOB, {act(ActionKind::AddTrack, "t4", 0), act(ActionKind::RemoveTrack, "t9")});
	CHECK(sid > 0 && order(id) == "t1,t2,t3"); // nothing applied while pending
	CHECK(sl.listSuggestions(id, "pending", 10).size() == 1);
	CHECK(sl.decideSuggestion(id, sid, BOB, "approve", "").http == 403); // authors can't self-approve
	auto d = sl.decideSuggestion(id, sid, ALICE, "approve", "");
	CHECK(d.ok && d.applied.results.size() == 2);
	CHECK(d.applied.results.size() == 2 && d.applied.results[0].status == "applied" && d.applied.results[1].status == "rejected");
	CHECK(!d.applied.results.empty() && d.applied.results[0].id == d.applied.batch_id); // batch named after first action
	CHECK(order(id) == "t4,t1,t2,t3");
	CHECK(sl.history(id, 0, 1000).back().actor_id == BOB); // credited to the author
	CHECK(sl.decideSuggestion(id, sid, ALICE, "approve", "").http == 409); // never applied twice
	auto approved = sl.listSuggestions(id, "approved", 10);
	CHECK(approved.size() == 1 && approved[0].batch_id == d.applied.batch_id && approved[0].decided_by == "alice");
	r = sl.apply(id, BOB, {member(ActionKind::AddMember, CAROL, "viewer")});
	CHECK(!r.ok && r.http == 403);
	r = sl.apply(id, ALICE, {act(ActionKind::AddTrack, "t4")});
	CHECK(lastStatus(r) == "rejected"); // already in list
	r = sl.apply(id, ALICE, {act(ActionKind::AddTrack, "nope")});
	CHECK(lastStatus(r) == "rejected"); // unknown track

	// reject + withdraw
	sid = sl.suggest(id, BOB, {act(ActionKind::RemoveTrack, "t1")});
	CHECK(sl.decideSuggestion(id, sid, ALICE, "withdraw", "").http == 403); // only the author withdraws
	CHECK(sl.decideSuggestion(id, sid, ALICE, "reject", "keep it").ok);
	CHECK(order(id) == "t4,t1,t2,t3");
	CHECK(sl.decideSuggestion(id, sid, BOB, "withdraw", "").http == 409); // already decided
	sid = sl.suggest(id, BOB, {act(ActionKind::RemoveTrack, "t1")});
	CHECK(sl.decideSuggestion(id, sid, ALICE, "bogus", "").http == 400);
	CHECK(sl.decideSuggestion(id, sid, BOB, "withdraw", "").ok);
	CHECK(sl.decideSuggestion(id, sid, ALICE, "approve", "").http == 409);
	CHECK(sl.decideSuggestion(id, 999999, ALICE, "approve", "").http == 404);
	CHECK(sl.listSuggestions(id, "pending", 10).empty());
	CHECK(sl.listSuggestions(id, "", 10).size() == 3);

	// move (owner, direct) + meta (editor, via suggestion)
	r = sl.apply(id, ALICE, {act(ActionKind::MoveTrack, "t3", 0)});
	CHECK(lastStatus(r) == "applied" && order(id) == "t3,t4,t1,t2");
	Action meta; meta.kind = ActionKind::ChangeMeta; meta.field = "name"; meta.new_value = "mix";
	d = sl.decideSuggestion(id, sl.suggest(id, BOB, {meta}), ALICE, "approve", "");
	CHECK(d.ok && lastStatus(d.applied) == "applied");
	meta.field = "owner_id";
	d = sl.decideSuggestion(id, sl.suggest(id, BOB, {meta}), ALICE, "approve", "");
	CHECK(d.ok && lastStatus(d.applied) == "rejected"); // whitelist only, even when approved

	// activity feed: people's applied content changes only, newest first; sync and rejected rows excluded
	auto feed = sl.activity(id, 100);
	CHECK(feed.size() == 3);
	if (feed.size() == 3) {
		CHECK(feed[0].kind == "change_meta" && feed[0].actor_id == BOB && feed[0].approved_by == "alice");
		CHECK(feed[1].kind == "move_track" && feed[1].actor_id == ALICE && feed[1].approved_by.empty());
		CHECK(feed[2].kind == "add_track" && feed[2].actor_id == BOB && feed[2].approved_by == "alice");
	}
	// the home feed: the same rows across every list the user belongs to, tagged with the list
	auto home = sl.activityForUser(ALICE, 100);
	CHECK(home.size() == 3 && !home.empty() && home[0].sharedlist_id == id);
	CHECK(sl.activityForUser(BOB, 100).size() == 3);  // members see it too
	CHECK(sl.activityForUser(CAROL, 100).empty());    // not a member: nothing
	CHECK(sl.activityForUser(ALICE, 2).size() == 2);  // limit applies

	auto synced = db.query<IntModel>("select count(*) from sharedlist_actions where sharedlist_id = ? and source = 'sync'", {id});
	CHECK(!synced.empty() && synced[0].value == 3); // the initial t1,t2,t3 import

	// role changes + owner is untouchable; viewer is read-only; anyone can leave
	CHECK(lastStatus(sl.apply(id, ALICE, {member(ActionKind::ChangeRole, BOB, "viewer")})) == "applied");
	CHECK(sl.apply(id, BOB, {act(ActionKind::AddTrack, "t4")}).http == 403);
	CHECK(lastStatus(sl.apply(id, ALICE, {member(ActionKind::RemoveMember, ALICE)})) == "rejected");
	CHECK(lastStatus(sl.apply(id, ALICE, {member(ActionKind::ChangeRole, ALICE, "viewer")})) == "rejected");
	CHECK(lastStatus(sl.apply(id, ALICE, {member(ActionKind::AddMember, CAROL, "viewer")})) == "applied");
	CHECK(lastStatus(sl.apply(id, CAROL, {member(ActionKind::RemoveMember, CAROL)})) == "applied");
	CHECK(sl.roleOf(id, CAROL).empty());
	CHECK(sl.apply(id, CAROL, {act(ActionKind::AddTrack, "t4")}).http == 403);

	// undo everything since the sync by inverting the log in reverse
	auto log = sl.history(id, since, 1000);
	int undone = 0;
	for (auto it = log.rbegin(); it != log.rend(); ++it) {
		if (it->status != "applied") continue;
		auto a = Action::fromRecord(it->kind, it->payload);
		CHECK(a.has_value());
		auto res = sl.apply(id, ALICE, {invert(*a)});
		CHECK(res.ok && lastStatus(res) == "applied");
		undone++;
	}
	CHECK(undone > 0);
	CHECK(order(id) == "t1,t2,t3");
	CHECK(sl.roleOf(id, BOB).empty() && sl.getMembers(id).size() == 1);
	SharedlistInfoModel info;
	CHECK(sl.getSharedlistInfo(id, info) && info.name == "");

	// sync diff: origin drops t2, adds t4
	origin = {sp("t1"), sp("t3"), sp("t4")};
	CHECK(sl.syncSharedlistTracks(origin, id, ALICE) == 0);
	CHECK(order(id) == "t1,t3,t4");

	// picking the same playlist again must not undo people's edits
	{
		int list = sl.createSharedlist(ALICE, "spotify", "pl-again");
		vector<CatalogTrack> source = {sp("t1"), sp("t2"), sp("t3")};
		CHECK(sl.syncSharedlistTracks(source, list, ALICE) == 0);
		CHECK(sl.saveSharedlistMeta(list, {.name = "theirs", .description = "old"}) == 0);
		Action rename; rename.kind = ActionKind::ChangeMeta; rename.field = "name"; rename.new_value = "ours";
		CHECK(sl.apply(list, ALICE, {act(ActionKind::AddTrack, "t4", 0), act(ActionKind::RemoveTrack, "t2"), rename}).ok);
		CHECK(order(list) == "t4,t1,t3");
		CHECK(sl.syncSharedlistTracks(source, list, ALICE) == 0);
		CHECK(order(list) == "t4,t1,t3");                       // t4 kept, t2 stays removed
		CHECK(sl.syncSharedlistTracks({}, list, ALICE, false) == 0);
		CHECK(order(list) == "t4,t1,t3");                       // a failed read removes nothing
		CHECK(sl.syncSharedlistTracks({sp("t1"), sp("t2")}, list, ALICE) == 0);
		CHECK(order(list) == "t4,t1");                          // the origin really dropped t3
		CHECK(sl.saveSharedlistMeta(list, {.name = "theirs", .description = "new"}) == 0);
		SharedlistInfoModel again;
		CHECK(sl.getSharedlistInfo(list, again) && again.name == "ours" && again.description == "new");
		// put back by a person, then taken out again: still theirs to decide
		CHECK(sl.apply(list, ALICE, {act(ActionKind::AddTrack, "t2")}).ok);
		CHECK(sl.apply(list, ALICE, {act(ActionKind::RemoveTrack, "t2")}).ok);
		CHECK(sl.syncSharedlistTracks(source, list, ALICE) == 0 && order(list) == "t4,t1,t3");
	}

	// invites: the token authorizes exactly one add_member of the joiner, with the invite's role
	const int64_t NOW = 1000000;
	CHECK(sl.createInvite(id, ALICE, "tok-view", "viewer", NOW + 60) == 0);
	CHECK(sl.createInvite(id, ALICE, "tok-old", "editor", NOW - 1) == 0);
	CHECK(sl.joinByInvite("tok-old", BOB, NOW).sharedlist_id == -1); // expired
	CHECK(sl.joinByInvite("nope", BOB, NOW).sharedlist_id == -1);    // unknown
	auto j = sl.joinByInvite("tok-view", BOB, NOW);
	CHECK(j.sharedlist_id == id && j.role == "viewer" && !j.already_member);
	CHECK(sl.roleOf(id, BOB) == "viewer");
	auto last = sl.history(id, 0, 1000).back();
	CHECK(last.kind == "add_member" && last.actor_id == BOB && last.status == "applied");
	j = sl.joinByInvite("tok-view", BOB, NOW); // rejoin: no-op, role kept
	CHECK(j.sharedlist_id == id && j.already_member && j.role == "viewer");
	CHECK(sl.history(id, 0, 1000).back().id == last.id); // nothing new logged
	j = sl.joinByInvite("tok-view", ALICE, NOW); // the owner can't be demoted by an invite
	CHECK(j.already_member && sl.roleOf(id, ALICE) == "owner");
	CHECK(sl.revokeInvites(id) == 0);
	CHECK(sl.joinByInvite("tok-view", CAROL, NOW).sharedlist_id == -1); // revoked
	CHECK(sl.roleOf(id, CAROL).empty());

	// "invitee" only ever covers adding yourself with an assignable role
	CHECK(canPerform("invitee", member(ActionKind::AddMember, CAROL, "editor"), CAROL));
	CHECK(!canPerform("invitee", member(ActionKind::AddMember, CAROL, "owner"), CAROL));
	CHECK(!canPerform("invitee", member(ActionKind::AddMember, BOB, "editor"), CAROL));
	CHECK(!canPerform("invitee", act(ActionKind::AddTrack, "t2"), CAROL));

	// listing: newest membership first, with the role per list
	auto mine = sl.getMemberSharedlists(BOB);
	CHECK(mine.size() == 1 && mine[0].id == id && mine[0].role == "viewer" && mine[0].track_count == 3);
	CHECK(sl.getMemberSharedlists(CAROL).empty());

	// track keys: one recording, one track. two spotify releases sharing an ISRC become one
	// list entry; the first release's spotify id stays the playable one.
	CHECK(trackKey("usabc1234567", "spotify", "x") == "isrc:USABC1234567");
	CHECK(trackKey("", "spotify", "x") == "spotify:x");
	int id2 = sl.createSharedlist(ALICE, "spotify", "pl2");
	vector<CatalogTrack> releases = {sp("single", "USABC1234567", "hit"), sp("album", "USABC1234567", "hit"),
		sp("other", "GBXYZ0000001", "b-side")};
	CHECK(sl.addSharedlistTracks(releases) == 0);
	CHECK(sl.syncSharedlistTracks(releases, id2, ALICE) == 0);
	CHECK(order(id2) == "isrc:USABC1234567,isrc:GBXYZ0000001");
	auto hit = db.query<StringModel>("select spotify_id from tracks where track_key = 'isrc:USABC1234567'", {});
	CHECK(!hit.empty() && hit[0].value == "single");
	// the same recording from another service joins that row: its id goes in its own column
	CatalogTrack apple_hit = sp("1440806041", "USABC1234567", "hit");
	apple_hit.service = "apple";
	CHECK(sl.addSharedlistTracks({apple_hit}) == 0);
	hit = db.query<StringModel>("select spotify_id || '|' || apple_id from tracks where track_key = 'isrc:USABC1234567'", {});
	CHECK(!hit.empty() && hit[0].value == "single|1440806041");
	// filling ids at import never replaces one someone chose
	CHECK(sl.setServiceId("isrc:USABC1234567", "apple", "999", true) == 0);
	hit = db.query<StringModel>("select apple_id from tracks where track_key = 'isrc:USABC1234567'", {});
	CHECK(!hit.empty() && hit[0].value == "1440806041");
	CHECK(sl.setServiceId("isrc:GBXYZ0000001", "apple", "777", true) == 0); // was empty: filled
	hit = db.query<StringModel>("select apple_id from tracks where track_key = 'isrc:GBXYZ0000001'", {});
	CHECK(!hit.empty() && hit[0].value == "777");
	CHECK(sl.setServiceId("isrc:GBXYZ0000001", "apple", "") == 0); // "" clears
	CHECK(db.query<StringModel>("select coalesce(apple_id, 'null') from tracks where track_key = 'isrc:GBXYZ0000001'", {})[0].value == "null");
	CHECK(sl.setServiceId("isrc:GBXYZ0000001", "tidal", "1") == 1);
	CatalogTrack unknown = sp("x"); unknown.service = "tidal";
	CHECK(sl.addSharedlistTracks({unknown}) == -1); // no column for it: refused

	// spotify search parsing: skips null items, keeps isrc
	auto found = SpotifyService::parseSearch(R"({"tracks":{"items":[
		{"id":"s1","name":"song","duration_ms":1000,"explicit":true,
		 "album":{"id":"a1","name":"alb","release_date":"2020","images":[{"url":"http://img"}]},
		 "artists":[{"name":"x"},{"name":"y"}],"external_ids":{"isrc":"USABC1234567"}},
		null]}})");
	CHECK(found.size() == 1);
	CHECK(!found.empty() && found[0].id == "s1" && found[0].key() == "isrc:USABC1234567" && found[0].artists.size() == 2
		&& found[0].image_url == "http://img" && found[0].explicit_);
	CHECK(SpotifyService::parseSearch("{\"error\":{\"status\":401}}").empty());
	CHECK(SpotifyService::parseSearch("not json").empty());

	cout << (failures ? "FAILED" : "all passed") << endl;
	return failures ? 1 : 0;
}
