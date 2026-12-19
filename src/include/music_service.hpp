#pragma once
// One shape for every music service (spotify, apple music, ...), so routes, accounts and
// matching are written once instead of per service. See docs/music-services-design.md.
//
// Dispatch is a runtime interface: which service a request uses comes from the user's
// settings and what's configured, so it can't be a compile-time choice. Templates are used
// only for shared mechanics (fetchAllPages).
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "crow.h"
#include "http_client.hpp"

using namespace std;

// --- http, injectable so every service can be tested against fakes ---

struct HttpRequest {
	string method = "GET";
	string url;
	string body;          // form-encoded for POST
	string basic_user;    // basic auth (oauth client credentials)
	string basic_pass;
	string bearer;        // bearer token
	vector<string> headers; // extra "Name: value" lines
};
using HttpFn = function<string(const HttpRequest&)>;
HttpFn httpVia(const HttpClient& client);

// --- what services hand back ---

struct CatalogTrack {
	string service; // "spotify" | "apple"
	string id;      // that service's id
	string isrc;    // upper case; the cross-service match key
	string name;
	vector<string> artists;
	string album;
	string album_id;
	string image_url;
	string url;     // a link to the track on its service
	string release_date;
	long long duration_ms = 0;
	bool explicit_ = false;

	string key() const;          // our tracks table key: isrc:<ISRC>, else <service>:<id>
	string artistNames() const;  // "a, b"
};

struct CatalogPlaylist {
	string service;
	string id;
	string name;
	string description;
	string image_url;
	int image_width = 0;
	int image_height = 0;
	string owner;
	string owner_id;      // the account that made it (spotify user id); "" when the service doesn't say
	bool editable = true; // false: someone else's playlist the user only saved (apple's canEdit)
	string snapshot; // changes whenever the playlist does (spotify snapshot_id)
	int track_count = -1;
};

// whether the playlist picker shows it: the user's own playlist (account_id is their id on that
// service, from the stored link), with a cover we know is square so every tile is the same size.
// spotify gives sizes only for the 2x2 mosaics it makes; uploaded and editorial covers have none.
bool pickable(const CatalogPlaylist& p, const string& account_id);

struct AccountProfile { // who a linked account is
	string id;
	string display_name;
	string image_url;
	string product; // e.g. spotify "premium"
	string region;  // spotify country / apple storefront
};

struct UserAuth {      // one user's usable credentials for one service
	string token;      // "" when not linked
	string region;
	explicit operator bool() const { return !token.empty(); }
};

struct TokenGrant {
	string access_token;
	string refresh_token; // may be empty: keep the old one
	int expires_in = 0;   // seconds; 0 = doesn't expire
};

struct Match {
	CatalogTrack track;
	string method;      // "isrc": same recording | "fuzzy": closest by title/artist/duration
	double score = 0.0; // 1.0 for isrc
};

class MusicService {
public:
	virtual ~MusicService() = default;
	virtual string name() const = 0;          // "spotify" | "apple"
	virtual bool configured() const = 0;      // credentials present on this server
	virtual string defaultRegion() const { return "us"; }

	// catalog, with the app's own credentials (no user needed)
	virtual vector<CatalogTrack> search(const string& query, int limit, const string& region) = 0;
	virtual vector<CatalogTrack> lookupIsrcs(const vector<string>& isrcs, const string& region) = 0;

	// a user's library, with their credentials
	virtual vector<CatalogPlaylist> playlists(const UserAuth& auth) = 0;
	virtual optional<CatalogPlaylist> playlist(const UserAuth& auth, const string& playlist_id) = 0;
	// complete, when given: false if the service failed part way, so the list may be missing tracks
	virtual vector<CatalogTrack> playlistTracks(const UserAuth& auth, const string& playlist_id, bool* complete = nullptr) = 0;

	// keep a stored link usable. nullopt: this service can't refresh (the user re-links instead)
	virtual optional<TokenGrant> refresh(const string& refresh_token) = 0;
};

// every configured service, by name
class ServiceRegistry {
public:
	MusicService* add(unique_ptr<MusicService> service);
	MusicService* get(const string& name) const; // nullptr if unknown
	vector<MusicService*> all() const;
private:
	vector<unique_ptr<MusicService>> services;
};

// --- matching across services, written once for every direction ---

// 0..1, how likely `candidate` is the same song as `query` (title, primary artist, duration)
double similarity(const CatalogTrack& query, const CatalogTrack& candidate);
inline constexpr double FUZZY_THRESHOLD = 0.8;       // good enough to call it a match unattended
inline constexpr double ALTERNATIVE_THRESHOLD = 0.5; // good enough to offer a person as an option

// options for one track on `target`, best first: same recording (ISRC) first, then the closest
// search results. at most `limit`; two requests at most.
vector<Match> candidates(MusicService& target, const CatalogTrack& query, const string& region, size_t limit = 3);

// best match per track on `target`, in order: one batched ISRC lookup, then a search for the
// ones it missed, at most fuzzy_budget of them.
vector<optional<Match>> matchOn(MusicService& target, const vector<CatalogTrack>& tracks,
	const string& region, int fuzzy_budget = 5);

// --- shared mechanics ---

// follows a service's "next page" links: the items of each page until next_of() returns "" or
// max_pages is reached. a page that isn't JSON, or is an error ("error" from spotify, "errors" from
// apple), ends it. complete, when given, says whether every page was read.
template <class Item>
vector<Item> fetchAllPages(const function<string(const string&)>& get, string url,
		const function<vector<Item>(const crow::json::rvalue&)>& items_of,
		const function<string(const crow::json::rvalue&)>& next_of, bool* complete = nullptr, int max_pages = 100) {
	vector<Item> out;
	if (complete) *complete = false;
	for (int page = 0; page < max_pages && !url.empty(); page++) {
		auto body = crow::json::load(get(url));
		if (!body || body.t() != crow::json::type::Object || body.has("error") || body.has("errors")) return out;
		for (auto& item : items_of(body)) out.push_back(std::move(item));
		url = next_of(body);
	}
	if (complete) *complete = url.empty();
	return out;
}

// json helpers shared by the service parsers
string jsonStr(const crow::json::rvalue& obj, const char* key);
long long jsonInt(const crow::json::rvalue& obj, const char* key, long long fallback = 0);
string urlEscape(const string& s);
