// The MusicService layer: SpotifyService against a fake spotify (paging, tokens, oauth), the
// service registry, and fetchAllPages. AppleMusicService has its own suite (test_apple).
//
// build + run (from repo root; on macOS add -I/-L for homebrew openssl/asio):
//   g++ -std=c++20 -I src/include -o /tmp/test_services tests/test_services.cpp src/music_service.cpp \
//       src/spotify_service.cpp src/apple_music.cpp src/http_client.cpp -lcrypto -lcurl && /tmp/test_services
#include <iostream>
#include <map>
#include "../src/include/spotify_service.hpp"
#include "../src/include/apple_music.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { cerr << "FAIL line " << __LINE__ << ": " #cond << endl; failures++; } } while (0)

static const string API = "https://api.spotify.com/v1/";

static const string PLAYLISTS_1 = R"json({"items":[
	{"id":"pl1","name":"Gull Lake","description":"summer","snapshot_id":"s1","owner":{"id":"sp_me","display_name":"me"},
	 "images":[{"url":"http://img/1","width":640,"height":640}],"tracks":{"total":58}},
	{"id":"pl2","name":"Mosaic","images":[{"url":"http://img/2","width":null,"height":null}],"tracks":{"total":3}}],
	"next":"https://api.spotify.com/v1/me/playlists?offset=2&limit=50"})json";
static const string PLAYLISTS_2 = R"json({"items":[{"id":"pl3","name":"No Cover","images":[]}],"next":null})json";

static const string TRACKS_1 = R"json({"items":[
	{"item":{"id":"t1","name":"Song One","duration_ms":1000,"explicit":true,"artists":[{"name":"A"},{"name":"B"}],
	 "album":{"id":"al","name":"Album","release_date":"2020","images":[{"url":"http://art"}]},"external_ids":{"isrc":"usabc0000001"}}},
	{"item":{"id":null,"name":"a local file"}},
	{"item":null}],
	"next":"https://api.spotify.com/v1/playlists/pl1/items?offset=3"})json";
static const string TRACKS_2 = R"json({"items":[{"item":{"id":"t2","name":"Song Two","artists":[{"name":"C"}],"album":{"name":"X"}}}],"next":null})json";

int main() {
	// --- a fake spotify: answers by url, records every request ---
	vector<HttpRequest> sent;
	int token_requests = 0;
	HttpFn fake = [&](const HttpRequest& r) -> string {
		sent.push_back(r);
		const string& u = r.url;
		if (u.find("api/token") != string::npos) {
			token_requests++;
			if (r.body.find("grant_type=client_credentials") == 0) return R"({"access_token":"app-token","expires_in":3600})";
			if (r.body.find("grant_type=authorization_code") == 0 && r.body.find("code=good") != string::npos)
				return R"({"access_token":"user-acc","refresh_token":"user-ref","expires_in":3600})";
			if (r.body.find("grant_type=authorization_code") == 0) return R"({"access_token":"x","expires_in":3600})"; // no refresh token
			return R"({"error":"invalid_grant"})";
		}
		if (u == API + "me/playlists?limit=50") return PLAYLISTS_1;
		if (u.find("me/playlists?offset=2") != string::npos) return PLAYLISTS_2;
		if (u.find("playlists/pl1/items?fields=") != string::npos) return TRACKS_1;
		if (u.find("playlists/pl1/items?offset=3") != string::npos) return TRACKS_2;
		if (u.find("playlists/pl1?fields=") != string::npos)
			return R"json({"id":"pl1","name":"Gull Lake","description":"summer","snapshot_id":"s1","owner":{"display_name":"me"},"images":[{"url":"http://img/1"}]})json";
		if (u.find("search?type=track") != string::npos)
			return R"json({"tracks":{"items":[{"id":"found","name":"Found","artists":[{"name":"Z"}],"external_ids":{"isrc":"GBXYZ0000009"}}]}})json";
		if (u == API + "me") return R"json({"id":"sp_me","display_name":"Me","product":"premium","country":"US","images":[{"url":"http://me"}]})json";
		return R"({"error":{"status":404}})";
	};
	SpotifyService spotify(fake, "cid", "csec");
	UserAuth auth{"user-acc", "US"};
	CHECK(spotify.name() == "spotify" && spotify.configured());
	CHECK(!SpotifyService(fake, "", "").configured());

	// playlists: two pages, one shape; spotify's missing cover sizes come back as 0
	auto lists = spotify.playlists(auth);
	CHECK(lists.size() == 3);
	if (lists.size() == 3) {
		CHECK(lists[0].service == "spotify" && lists[0].id == "pl1" && lists[0].name == "Gull Lake" && lists[0].image_url == "http://img/1"
			&& lists[0].image_width == 640 && lists[0].owner == "me" && lists[0].snapshot == "s1" && lists[0].track_count == 58);
		CHECK(lists[1].image_url == "http://img/2" && lists[1].image_width == 0);
		CHECK(lists[2].image_url.empty() && lists[2].track_count == -1);
		CHECK(lists[0].owner_id == "sp_me" && lists[1].owner_id.empty());
	}

	// the playlist picker: your own playlists with square, sized covers only
	{
		auto pl = [](string owner_id, int w, int h, string url = "http://img") {
			CatalogPlaylist p; p.owner_id = owner_id; p.image_url = url; p.image_width = w; p.image_height = h; return p;
		};
		CHECK(pickable(pl("sp_me", 640, 640), "sp_me"));
		CHECK(!pickable(pl("distrokid", 640, 640), "sp_me"));  // someone else's
		CHECK(!pickable(pl("sp_me", 640, 640), ""));           // can't confirm the owner
		CHECK(!pickable(pl("sp_me", 0, 0), "sp_me"));          // uploaded cover, no size
		CHECK(!pickable(pl("sp_me", 640, 300), "sp_me"));      // not square
		CHECK(!pickable(pl("sp_me", 640, 640, ""), "sp_me"));  // no cover
		CHECK(pickable(pl("", 640, 640), ""));                 // a service without owners (apple)
		auto saved = pl("", 640, 640);
		saved.editable = false;
		CHECK(!pickable(saved, ""));                            // apple: added from the catalog
	}
	CHECK(!sent.empty() && sent[0].bearer == "user-acc"); // the user's own token for their library
	CHECK(spotify.playlists(UserAuth{}).empty());          // not linked: no request
	auto meta = spotify.playlist(auth, "pl1");
	CHECK(meta && meta->name == "Gull Lake" && meta->snapshot == "s1");
	CHECK(!spotify.playlist(auth, "missing"));

	// playlist tracks: paged, local files / removed tracks (no id) skipped, isrc upper-cased
	bool complete = false;
	auto tracks = spotify.playlistTracks(auth, "pl1", &complete);
	CHECK(complete);
	CHECK(spotify.playlistTracks(auth, "missing", &complete).empty() && !complete); // an error isn't an empty playlist
	{ // the second page fails: what was read comes back, marked incomplete
		SpotifyService flaky([&](const HttpRequest& r) { return r.url.find("offset=3") != string::npos ? string() : fake(r); }, "cid", "csec");
		CHECK(!flaky.playlistTracks(auth, "pl1", &complete).empty() && !complete);
	}
	CHECK(tracks.size() == 2);
	if (tracks.size() == 2) {
		CHECK(tracks[0].id == "t1" && tracks[0].isrc == "USABC0000001" && tracks[0].key() == "isrc:USABC0000001");
		CHECK(tracks[0].artists.size() == 2 && tracks[0].artistNames() == "A, B" && tracks[0].album == "Album"
			&& tracks[0].image_url == "http://art" && tracks[0].explicit_ && tracks[0].url == "https://open.spotify.com/track/t1");
		CHECK(tracks[1].id == "t2" && tracks[1].key() == "spotify:t2");
	}

	// catalog: the app's own token, fetched once and reused; market passed through
	sent.clear();
	token_requests = 0;
	auto found = spotify.search("song name", 5, "GB");
	CHECK(found.size() == 1 && found[0].id == "found");
	spotify.search("another", 5, "");
	CHECK(token_requests == 1); // cached
	bool saw_market = false, saw_app_token = false;
	for (auto& r : sent) {
		if (r.url.find("search?type=track&limit=5&q=song%20name&market=GB") != string::npos) saw_market = true;
		if (r.url.find("search?") != string::npos && r.bearer == "app-token") saw_app_token = true;
	}
	CHECK(saw_market && saw_app_token);
	// isrc lookup: one search per isrc
	sent.clear();
	auto byIsrc = spotify.lookupIsrcs({"GBXYZ0000009", "USAAA0000001"}, "US");
	CHECK(byIsrc.size() == 2 && sent.size() == 2 && sent[0].url.find("q=isrc%3AGBXYZ0000009") != string::npos);

	// oauth: a sign-in must yield a refresh token; profile parsed; the url is escaped
	auto grant = spotify.exchangeCode("good", "https://sharedlist.us/api/sso_callback");
	CHECK(grant && grant->access_token == "user-acc" && grant->refresh_token == "user-ref" && grant->expires_in == 3600);
	CHECK(!spotify.exchangeCode("no-refresh", "https://x"));
	auto login = find_if(sent.begin(), sent.end(), [](const HttpRequest& r) { return r.body.find("code=good") != string::npos; });
	CHECK(login != sent.end() && login->method == "POST" && login->basic_user == "cid" && login->basic_pass == "csec"
		&& login->body.find("redirect_uri=https%3A%2F%2Fsharedlist.us%2Fapi%2Fsso_callback") != string::npos);
	auto refreshed = spotify.refresh("user-ref");
	CHECK(!refreshed); // the fake rejects refreshes: nullopt, not a half-filled grant
	auto me = spotify.profile("user-acc");
	CHECK(me && me->id == "sp_me" && me->display_name == "Me" && me->product == "premium" && me->region == "US" && me->image_url == "http://me");
	string url = spotify.authorizeUrl("https://sharedlist.us/api/sso_callback", "st8", "a b");
	CHECK(url.find("authorize?response_type=code&client_id=cid&scope=a%20b&redirect_uri=https%3A%2F%2F") != string::npos
		&& url.find("&state=st8") != string::npos);

	// parsing on its own: null items skipped
	CHECK(SpotifyService::parseSearch(R"({"tracks":{"items":[null,{"id":"a","name":"A"}]}})").size() == 1);
	CHECK(SpotifyService::parseSearch("not json").empty());

	// --- registry ---
	ServiceRegistry registry;
	MusicService* s = registry.add(make_unique<SpotifyService>(fake, "cid", "csec"));
	MusicService* a = registry.add(make_unique<AppleMusicService>(nullopt, fake));
	CHECK(registry.get("spotify") == s && registry.get("apple") == a && registry.get("tidal") == nullptr);
	CHECK(registry.all().size() == 2 && !a->configured());

	// --- fetchAllPages: stops at the last page, a bad page, or the page limit ---
	map<string, string> pages = {{"p1", R"({"items":[1,2],"next":"p2"})"}, {"p2", R"({"items":[3],"next":""})"}, {"loop", R"({"items":[9],"next":"loop"})"}};
	auto get = [&](const string& u) { return pages.count(u) ? pages[u] : string("<html>"); };
	auto items = [](const crow::json::rvalue& page) { vector<long long> v; for (auto& i : page["items"]) v.push_back(i.i()); return v; };
	auto next = [](const crow::json::rvalue& page) { return jsonStr(page, "next"); };
	CHECK((fetchAllPages<long long>(get, "p1", items, next) == vector<long long>{1, 2, 3}));
	CHECK(fetchAllPages<long long>(get, "missing", items, next).empty());
	CHECK(fetchAllPages<long long>(get, "loop", items, next, nullptr, 4).size() == 4);

	cout << (failures ? "FAILED" : "all passed") << endl;
	return failures ? 1 : 0;
}
