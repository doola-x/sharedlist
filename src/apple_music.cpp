#include <cctype>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>
#include <curl/curl.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include "include/apple_music.hpp"

using namespace std;

// APPLE_MUSIC_API_BASE overrides the api root (tests point it at a fake upstream)
static const string APPLE_ROOT = getenv("APPLE_MUSIC_API_BASE") ? getenv("APPLE_MUSIC_API_BASE") : "https://api.music.apple.com/v1/";
static const string APPLE_API = APPLE_ROOT + "catalog/";
static constexpr int64_t BROWSER_TOKEN_LIFETIME = 12 * 3600;
static constexpr int64_t BROWSER_TOKEN_REFRESH_MARGIN = 3600;
static constexpr int64_t TOKEN_LIFETIME = 30 * 24 * 3600; // apple allows up to ~6 months
static constexpr int64_t TOKEN_REFRESH_MARGIN = 24 * 3600;
static constexpr size_t ISRC_BATCH = 25; // apple's filter[isrc] limit

// --- config + token ---

static string envString(const char* name) {
	const char* v = getenv(name);
	return v ? string(v) : string();
}

optional<AppleMusicService::Config> AppleMusicService::configFromEnv() {
	Config c;
	c.team_id = envString("APPLE_MUSIC_TEAM_ID");
	c.key_id = envString("APPLE_MUSIC_KEY_ID");
	string path = envString("APPLE_MUSIC_PRIVATE_KEY_PATH");
	if (!path.empty()) {
		ifstream f(path);
		if (!f) {
			cerr << "apple music: can't read APPLE_MUSIC_PRIVATE_KEY_PATH " << path << endl;
			return nullopt;
		}
		stringstream ss;
		ss << f.rdbuf();
		c.private_key_pem = ss.str();
	} else {
		// inline PEM, with newlines written as \n so it fits on one Environment= line
		string pem = envString("APPLE_MUSIC_PRIVATE_KEY");
		for (size_t pos; (pos = pem.find("\\n")) != string::npos;) pem.replace(pos, 2, "\n");
		c.private_key_pem = pem;
	}
	string sf = envString("APPLE_MUSIC_STOREFRONT");
	if (!sf.empty()) c.storefront = sf;
	if (c.team_id.empty() || c.key_id.empty() || c.private_key_pem.empty()) return nullopt;
	return c;
}

AppleMusicService::AppleMusicService(optional<Config> c, HttpFn h) : config(std::move(c)), http(std::move(h)) {
	stringstream list(envString("SHAREDLIST_ORIGIN"));
	for (string o; getline(list, o, ',');) {
		o.erase(0, o.find_first_not_of(" "));
		o.erase(o.find_last_not_of(" /") + 1);
		if (!o.empty()) origins.push_back(o);
	}
	if (config) cout << "apple music: catalog matching enabled (key " << config->key_id << ")" << endl;
	else cout << "apple music: not configured, tracks won't get apple matches" << endl;
}

string AppleMusicService::developerToken() {
	if (!config) return "";
	lock_guard<mutex> lock(token_mutex);
	int64_t now = static_cast<int64_t>(time(nullptr));
	if (token.empty() || now > token_expires_at - TOKEN_REFRESH_MARGIN) {
		int64_t exp = now + TOKEN_LIFETIME;
		string signed_token = signDeveloperToken(config->team_id, config->key_id, config->private_key_pem, now, exp);
		if (signed_token.empty()) {
			cerr << "apple music: could not sign a developer token (check the .p8 key)" << endl;
			return "";
		}
		token = signed_token;
		token_expires_at = exp;
	}
	return token;
}

static string base64url(const unsigned char* data, size_t len) {
	static const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	string out;
	size_t i = 0;
	for (; i + 2 < len; i += 3) {
		uint32_t n = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63]; out += chars[(n >> 6) & 63]; out += chars[n & 63];
	}
	if (len - i == 1) {
		uint32_t n = data[i] << 16;
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63];
	} else if (len - i == 2) {
		uint32_t n = (data[i] << 16) | (data[i + 1] << 8);
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63]; out += chars[(n >> 6) & 63];
	}
	return out; // no padding in JWTs
}

static string base64url(const string& s) {
	return base64url(reinterpret_cast<const unsigned char*>(s.data()), s.size());
}

AppleMusicService::BrowserToken AppleMusicService::browserToken() {
	if (!config) return {};
	lock_guard<mutex> lock(token_mutex);
	int64_t now = static_cast<int64_t>(time(nullptr));
	if (browser_token.token.empty() || now > browser_token.expires_at - BROWSER_TOKEN_REFRESH_MARGIN) {
		int64_t exp = now + BROWSER_TOKEN_LIFETIME;
		string t = signDeveloperToken(config->team_id, config->key_id, config->private_key_pem, now, exp, origins);
		if (t.empty()) return {};
		browser_token = {t, exp};
	}
	return browser_token;
}

string AppleMusicService::storefrontUrl() {
	return APPLE_ROOT + "me/storefront";
}

string AppleMusicService::signDeveloperToken(const string& team_id, const string& key_id, const string& pem,
		int64_t issued_at, int64_t expires_at, const vector<string>& origins) {
	crow::json::wvalue header;
	header["alg"] = "ES256";
	header["kid"] = key_id;
	crow::json::wvalue claims;
	claims["iss"] = team_id;
	claims["iat"] = issued_at;
	claims["exp"] = expires_at;
	if (!origins.empty()) {
		vector<crow::json::wvalue> list;
		for (auto& o : origins) list.push_back(crow::json::wvalue(o));
		claims["origin"] = crow::json::wvalue(std::move(list));
	}
	string signing_input = base64url(header.dump()) + "." + base64url(claims.dump());

	BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
	EVP_PKEY* key = bio ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
	BIO_free(bio);
	if (!key) return "";

	string result;
	EVP_MD_CTX* ctx = EVP_MD_CTX_new();
	size_t der_len = 0;
	vector<unsigned char> der;
	if (ctx && EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1
		&& EVP_DigestSignUpdate(ctx, signing_input.data(), signing_input.size()) == 1
		&& EVP_DigestSignFinal(ctx, nullptr, &der_len) == 1) {
		der.resize(der_len);
		if (EVP_DigestSignFinal(ctx, der.data(), &der_len) == 1) {
			// openssl gives a DER ECDSA signature; JWS ES256 wants raw r || s, 32 bytes each
			const unsigned char* p = der.data();
			ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_len));
			if (sig) {
				const BIGNUM* r = nullptr;
				const BIGNUM* s = nullptr;
				ECDSA_SIG_get0(sig, &r, &s);
				unsigned char raw[64];
				if (BN_bn2binpad(r, raw, 32) == 32 && BN_bn2binpad(s, raw + 32, 32) == 32) {
					result = signing_input + "." + base64url(raw, 64);
				}
				ECDSA_SIG_free(sig);
			}
		}
	}
	EVP_MD_CTX_free(ctx);
	EVP_PKEY_free(key);
	return result;
}

// --- urls + parsing ---

static string cleanStorefront(const string& sf) {
	string out;
	for (char c : sf) if (isalpha(static_cast<unsigned char>(c))) out += static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return out.size() == 2 ? out : "us";
}

string AppleMusicService::isrcLookupUrl(const string& storefront, const vector<string>& isrcs) {
	string list;
	for (auto& i : isrcs) list += (list.empty() ? "" : ",") + i;
	return APPLE_API + cleanStorefront(storefront) + "/songs?filter%5Bisrc%5D=" + list;
}

string AppleMusicService::searchUrl(const string& storefront, const string& term, int limit) {
	char* q = curl_easy_escape(nullptr, term.c_str(), static_cast<int>(term.size()));
	string url = APPLE_API + cleanStorefront(storefront) + "/search?types=songs&limit=" + to_string(limit)
		+ "&term=" + (q ? q : "");
	curl_free(q);
	return url;
}

static void logApiError(const crow::json::rvalue& body) {
	if (body && body.t() == crow::json::type::Object && body.has("errors")) {
		cerr << "apple music api error: " << crow::json::wvalue(body["errors"]).dump() << endl;
	}
}

static CatalogTrack songFromJson(const crow::json::rvalue& item) {
	CatalogTrack t;
	t.service = "apple";
	t.id = jsonStr(item, "id");
	if (!item.has("attributes")) return t;
	const auto& a = item["attributes"];
	t.name = jsonStr(a, "name");
	string artist = jsonStr(a, "artistName"); // apple gives one combined string ("A & B")
	if (!artist.empty()) t.artists.push_back(artist);
	t.album = jsonStr(a, "albumName");
	t.url = jsonStr(a, "url");
	t.release_date = jsonStr(a, "releaseDate");
	t.isrc = jsonStr(a, "isrc");
	for (auto& c : t.isrc) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	t.duration_ms = jsonInt(a, "durationInMillis");
	t.explicit_ = jsonStr(a, "contentRating") == "explicit";
	if (a.has("artwork")) {
		string tmpl = jsonStr(a["artwork"], "url"); // ".../{w}x{h}bb.jpg"
		for (auto [from, to] : {pair<string, string>{"{w}", "300"}, {"{h}", "300"}}) {
			size_t pos = tmpl.find(from);
			if (pos != string::npos) tmpl.replace(pos, from.size(), to);
		}
		t.image_url = tmpl;
	}
	return t;
}

static vector<CatalogTrack> songsFromData(const crow::json::rvalue& data) {
	vector<CatalogTrack> out;
	if (data.t() != crow::json::type::List) return out;
	for (auto& item : data) {
		if (item.t() != crow::json::type::Object) continue;
		CatalogTrack t = songFromJson(item);
		if (!t.id.empty()) out.push_back(std::move(t));
	}
	return out;
}

vector<CatalogTrack> AppleMusicService::parseSongs(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return {};
	logApiError(body);
	return body.has("data") ? songsFromData(body["data"]) : vector<CatalogTrack>{};
}

vector<CatalogTrack> AppleMusicService::parseSearch(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return {};
	logApiError(body);
	if (!body.has("results") || !body["results"].has("songs") || !body["results"]["songs"].has("data")) return {};
	return songsFromData(body["results"]["songs"]["data"]);
}

optional<string> AppleMusicService::parseStorefront(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return nullopt;
	logApiError(body);
	if (!body.has("data") || body["data"].t() != crow::json::type::List || body["data"].size() == 0) return nullopt;
	string id = jsonStr(body["data"][0], "id");
	if (id.empty()) return nullopt;
	return id;
}

// --- the MusicService interface ---

string AppleMusicService::get(const string& url, const vector<string>& headers) {
	HttpRequest r;
	r.url = url;
	r.bearer = developerToken();
	r.headers = headers;
	if (r.bearer.empty()) return "";
	return http(r);
}

vector<CatalogTrack> AppleMusicService::search(const string& query, int limit, const string& region) {
	if (!configured() || query.empty()) return {};
	return parseSearch(get(searchUrl(region.empty() ? defaultRegion() : region, query, limit)));
}

vector<CatalogTrack> AppleMusicService::lookupIsrcs(const vector<string>& isrcs, const string& region) {
	vector<CatalogTrack> out;
	if (!configured()) return out;
	string sf = region.empty() ? defaultRegion() : region;
	for (size_t start = 0; start < isrcs.size(); start += ISRC_BATCH) {
		vector<string> chunk(isrcs.begin() + start, isrcs.begin() + min(isrcs.size(), start + ISRC_BATCH));
		for (auto& t : parseSongs(get(isrcLookupUrl(sf, chunk)))) out.push_back(std::move(t));
	}
	return out;
}

// --- a user's library: the developer token plus their music user token ---

// apple's "next" links are paths ("/v1/me/library/...?offset=100"): resolve against the api host
static string resolveNext(const string& path) {
	if (path.empty()) return "";
	if (path.rfind("http", 0) == 0) return path;
	string host = APPLE_ROOT; // ".../v1/"
	size_t v1 = host.rfind("v1/");
	if (v1 != string::npos) host = host.substr(0, v1);
	return host + (path[0] == '/' ? path.substr(1) : path);
}

static string artworkUrl(const crow::json::rvalue& attrs, int size) {
	if (!attrs.has("artwork")) return "";
	string tmpl = jsonStr(attrs["artwork"], "url"); // ".../{w}x{h}cc.jpg"
	for (auto [from, to] : {pair<string, string>{"{w}", to_string(size)}, {"{h}", to_string(size)}}) {
		size_t pos = tmpl.find(from);
		if (pos != string::npos) tmpl.replace(pos, from.size(), to);
	}
	return tmpl;
}

CatalogPlaylist AppleMusicService::parseLibraryPlaylist(const crow::json::rvalue& item) {
	CatalogPlaylist p;
	p.service = "apple";
	p.id = jsonStr(item, "id");
	if (!item.has("attributes")) return p;
	const auto& a = item["attributes"];
	p.name = jsonStr(a, "name");
	if (a.has("description")) p.description = jsonStr(a["description"], "standard");
	p.image_url = artworkUrl(a, 640);
	if (!p.image_url.empty()) p.image_width = p.image_height = 640; // we ask apple for that size
	p.snapshot = jsonStr(a, "lastModifiedDate"); // changes whenever the playlist does
	// playlists added from the catalog (apple's editorial ones, other people's) can't be edited
	if (a.has("canEdit")) p.editable = a["canEdit"].t() != crow::json::type::False;
	return p;
}

// a library song, as the catalog song it came from when there is one: that's where the ISRC and
// the real apple music id live. songs only in the library (uploads) keep their library id.
CatalogTrack AppleMusicService::parseLibrarySong(const crow::json::rvalue& item) {
	if (item.has("relationships") && item["relationships"].has("catalog")) {
		const auto& data = item["relationships"]["catalog"];
		if (data.has("data") && data["data"].t() == crow::json::type::List && data["data"].size() > 0) {
			CatalogTrack t = songFromJson(data["data"][0]);
			if (!t.id.empty()) return t;
		}
	}
	CatalogTrack t = songFromJson(item);
	if (item.has("attributes") && item["attributes"].has("playParams")) {
		string catalog_id = jsonStr(item["attributes"]["playParams"], "catalogId");
		if (!catalog_id.empty()) t.id = catalog_id;
	}
	return t;
}

vector<CatalogPlaylist> AppleMusicService::playlists(const UserAuth& auth) {
	if (!configured() || !auth) return {};
	vector<string> user = {"Music-User-Token: " + auth.token};
	return fetchAllPages<CatalogPlaylist>(
		[&](const string& url) { return get(url, user); },
		APPLE_ROOT + "me/library/playlists?limit=100",
		[](const crow::json::rvalue& page) {
			vector<CatalogPlaylist> items;
			if (page.has("data") && page["data"].t() == crow::json::type::List) {
				for (auto& item : page["data"]) if (item.t() == crow::json::type::Object) items.push_back(parseLibraryPlaylist(item));
			}
			return items;
		},
		[](const crow::json::rvalue& page) { return resolveNext(jsonStr(page, "next")); });
}

optional<CatalogPlaylist> AppleMusicService::playlist(const UserAuth& auth, const string& playlist_id) {
	if (!configured() || !auth) return nullopt;
	auto body = crow::json::load(get(APPLE_ROOT + "me/library/playlists/" + urlEscape(playlist_id), {"Music-User-Token: " + auth.token}));
	if (!body || body.t() != crow::json::type::Object || !body.has("data") || body["data"].t() != crow::json::type::List
		|| body["data"].size() == 0) return nullopt;
	auto p = parseLibraryPlaylist(body["data"][0]);
	if (p.name.empty()) return nullopt;
	return p;
}

vector<CatalogTrack> AppleMusicService::playlistTracks(const UserAuth& auth, const string& playlist_id, bool* complete) {
	if (complete) *complete = false;
	if (!configured() || !auth) return {};
	vector<string> user = {"Music-User-Token: " + auth.token};
	return fetchAllPages<CatalogTrack>(
		[&](const string& url) { return get(url, user); },
		APPLE_ROOT + "me/library/playlists/" + urlEscape(playlist_id) + "/tracks?limit=100&include=catalog",
		[](const crow::json::rvalue& page) {
			vector<CatalogTrack> items;
			if (!page.has("data") || page["data"].t() != crow::json::type::List) return items;
			for (auto& item : page["data"]) {
				if (item.t() != crow::json::type::Object) continue;
				CatalogTrack t = parseLibrarySong(item);
				if (!t.id.empty()) items.push_back(std::move(t));
			}
			return items;
		},
		[](const crow::json::rvalue& page) { return resolveNext(jsonStr(page, "next")); }, complete);
}

optional<string> AppleMusicService::verifyUserToken(const string& music_user_token) {
	if (!configured()) return nullopt;
	return parseStorefront(get(storefrontUrl(), {"Music-User-Token: " + music_user_token}));
}
