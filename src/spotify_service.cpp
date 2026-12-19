#include <ctime>
#include <iostream>
#include "include/spotify_service.hpp"

using namespace std;

static string envOr(const char* name, const char* fallback) {
	const char* v = getenv(name);
	return v ? string(v) : string(fallback);
}
static const string API = envOr("SPOTIFY_API_BASE", "https://api.spotify.com/v1/");
static const string ACCOUNTS = envOr("SPOTIFY_ACCOUNTS_BASE", "https://accounts.spotify.com/");

SpotifyService::SpotifyService(HttpFn h, string id, string secret)
	: http(std::move(h)), client_id(std::move(id)), client_secret(std::move(secret)) {}

unique_ptr<SpotifyService> SpotifyService::fromEnv(HttpFn http) {
	auto svc = make_unique<SpotifyService>(std::move(http), envOr("SPOTIFY_CLIENT_ID", ""), envOr("SPOTIFY_CLIENT_SECRET", ""));
	if (!svc->configured()) cerr << "SPOTIFY_CLIENT_ID/SECRET not set: spotify sign-in and search won't work" << endl;
	return svc;
}

string SpotifyService::get(const string& url, const string& token) {
	HttpRequest r;
	r.url = url;
	r.bearer = token;
	return http(r);
}

// --- parsing ---

static string firstImage(const crow::json::rvalue& obj, int* w = nullptr, int* h = nullptr) {
	if (obj.t() != crow::json::type::Object || !obj.has("images") || obj["images"].t() != crow::json::type::List
		|| obj["images"].size() == 0) return "";
	const auto& img = obj["images"][0];
	if (w) *w = static_cast<int>(jsonInt(img, "width"));
	if (h) *h = static_cast<int>(jsonInt(img, "height"));
	return jsonStr(img, "url");
}

CatalogTrack SpotifyService::parseTrack(const crow::json::rvalue& item) {
	CatalogTrack t;
	t.service = "spotify";
	t.id = jsonStr(item, "id");
	t.name = jsonStr(item, "name");
	t.duration_ms = jsonInt(item, "duration_ms");
	t.explicit_ = item.has("explicit") && item["explicit"].t() == crow::json::type::True;
	if (item.has("album")) {
		t.album = jsonStr(item["album"], "name");
		t.album_id = jsonStr(item["album"], "id");
		t.release_date = jsonStr(item["album"], "release_date");
		t.image_url = firstImage(item["album"]);
	}
	if (item.has("artists") && item["artists"].t() == crow::json::type::List) {
		for (auto& a : item["artists"]) t.artists.push_back(jsonStr(a, "name"));
	}
	if (item.has("external_ids")) {
		t.isrc = jsonStr(item["external_ids"], "isrc");
		for (auto& c : t.isrc) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	}
	if (item.has("external_urls")) t.url = jsonStr(item["external_urls"], "spotify");
	if (t.url.empty() && !t.id.empty()) t.url = "https://open.spotify.com/track/" + t.id;
	return t;
}

vector<CatalogTrack> SpotifyService::parseSearch(const string& body) {
	vector<CatalogTrack> out;
	auto res = crow::json::load(body);
	if (!res || res.t() != crow::json::type::Object || !res.has("tracks") || !res["tracks"].has("items")) return out;
	for (auto& item : res["tracks"]["items"]) {
		if (item.t() != crow::json::type::Object || jsonStr(item, "id").empty()) continue;
		out.push_back(parseTrack(item));
	}
	return out;
}

CatalogPlaylist SpotifyService::parsePlaylist(const crow::json::rvalue& item) {
	CatalogPlaylist p;
	p.service = "spotify";
	p.id = jsonStr(item, "id");
	p.name = jsonStr(item, "name");
	p.description = jsonStr(item, "description");
	p.snapshot = jsonStr(item, "snapshot_id");
	p.image_url = firstImage(item, &p.image_width, &p.image_height);
	if (item.has("owner")) {
		p.owner = jsonStr(item["owner"], "display_name");
		p.owner_id = jsonStr(item["owner"], "id");
	}
	if (item.has("tracks")) p.track_count = static_cast<int>(jsonInt(item["tracks"], "total", -1));
	return p;
}

// --- catalog: app credentials ---

optional<TokenGrant> SpotifyService::tokenRequest(const string& form) {
	if (!configured()) return nullopt;
	HttpRequest r;
	r.method = "POST";
	r.url = ACCOUNTS + "api/token";
	r.body = form;
	r.basic_user = client_id;
	r.basic_pass = client_secret;
	string reply = http(r);
	auto body = crow::json::load(reply);
	if (!body || jsonStr(body, "access_token").empty()) {
		cerr << "spotify token request failed: " << reply.substr(0, 200) << endl;
		return nullopt;
	}
	return TokenGrant{jsonStr(body, "access_token"), jsonStr(body, "refresh_token"), static_cast<int>(jsonInt(body, "expires_in"))};
}

string SpotifyService::appToken() {
	lock_guard<mutex> lock(app_token_mutex);
	long long now = static_cast<long long>(time(nullptr));
	if (app_token.empty() || now > app_token_expires_at - 60) {
		auto grant = tokenRequest("grant_type=client_credentials");
		if (!grant) return "";
		app_token = grant->access_token;
		app_token_expires_at = now + (grant->expires_in > 0 ? grant->expires_in : 3600);
	}
	return app_token;
}

vector<CatalogTrack> SpotifyService::search(const string& query, int limit, const string& region) {
	string token = appToken();
	if (token.empty()) return {};
	string url = API + "search?type=track&limit=" + to_string(limit) + "&q=" + urlEscape(query);
	if (!region.empty()) url += "&market=" + urlEscape(region);
	return parseSearch(get(url, token));
}

// spotify has no batch ISRC lookup: one "isrc:" search each
vector<CatalogTrack> SpotifyService::lookupIsrcs(const vector<string>& isrcs, const string& region) {
	vector<CatalogTrack> out;
	for (auto& isrc : isrcs) {
		for (auto& t : search("isrc:" + isrc, 3, region)) out.push_back(std::move(t));
	}
	return out;
}

// --- a user's library ---

vector<CatalogPlaylist> SpotifyService::playlists(const UserAuth& auth) {
	if (!auth) return {};
	return fetchAllPages<CatalogPlaylist>(
		[&](const string& url) { return get(url, auth.token); },
		API + "me/playlists?limit=50",
		[](const crow::json::rvalue& page) {
			vector<CatalogPlaylist> items;
			if (page.has("items") && page["items"].t() == crow::json::type::List) {
				for (auto& item : page["items"]) if (item.t() == crow::json::type::Object) items.push_back(parsePlaylist(item));
			}
			return items;
		},
		[](const crow::json::rvalue& page) { return jsonStr(page, "next"); });
}

optional<CatalogPlaylist> SpotifyService::playlist(const UserAuth& auth, const string& playlist_id) {
	if (!auth) return nullopt;
	auto body = crow::json::load(get(API + "playlists/" + urlEscape(playlist_id)
		+ "?fields=id,name,description,snapshot_id,images(url,width,height),owner(id,display_name),tracks(total)", auth.token));
	if (!body || body.t() != crow::json::type::Object || !body.has("name")) return nullopt;
	auto p = parsePlaylist(body);
	if (p.id.empty()) p.id = playlist_id;
	return p;
}

vector<CatalogTrack> SpotifyService::playlistTracks(const UserAuth& auth, const string& playlist_id, bool* complete) {
	if (complete) *complete = false;
	if (!auth) return {};
	return fetchAllPages<CatalogTrack>(
		[&](const string& url) { return get(url, auth.token); },
		API + "playlists/" + urlEscape(playlist_id) + "/items?fields=next,total,items(item(album(id,name,release_date,images),"
			"artists(id,name),id,name,duration_ms,explicit,external_ids,external_urls))",
		[](const crow::json::rvalue& page) {
			vector<CatalogTrack> items;
			if (!page.has("items") || page["items"].t() != crow::json::type::List) return items;
			for (auto& entry : page["items"]) {
				// local files and removed tracks come back without an id
				if (!entry.has("item") || entry["item"].t() != crow::json::type::Object || jsonStr(entry["item"], "id").empty()) continue;
				items.push_back(parseTrack(entry["item"]));
			}
			return items;
		},
		[](const crow::json::rvalue& page) { return jsonStr(page, "next"); }, complete);
}

// --- auth ---

optional<TokenGrant> SpotifyService::refresh(const string& refresh_token) {
	return tokenRequest("grant_type=refresh_token&refresh_token=" + urlEscape(refresh_token));
}

string SpotifyService::authorizeUrl(const string& redirect_uri, const string& state, const string& scope) const {
	return ACCOUNTS + "authorize?response_type=code&client_id=" + urlEscape(client_id) + "&scope=" + urlEscape(scope)
		+ "&redirect_uri=" + urlEscape(redirect_uri) + "&state=" + urlEscape(state);
}

optional<TokenGrant> SpotifyService::exchangeCode(const string& code, const string& redirect_uri) {
	auto grant = tokenRequest("grant_type=authorization_code&code=" + urlEscape(code) + "&redirect_uri=" + urlEscape(redirect_uri));
	if (grant && grant->refresh_token.empty()) return nullopt; // a sign-in must give us one
	return grant;
}

optional<AccountProfile> SpotifyService::profile(const string& user_token) {
	auto body = crow::json::load(get(API + "me", user_token));
	if (!body || jsonStr(body, "id").empty()) return nullopt;
	AccountProfile p;
	p.id = jsonStr(body, "id");
	p.display_name = jsonStr(body, "display_name");
	p.image_url = firstImage(body);
	p.product = jsonStr(body, "product");
	p.region = jsonStr(body, "country");
	return p;
}
