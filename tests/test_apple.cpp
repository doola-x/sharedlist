// Apple Music catalog matching: token signing, response parsing, fuzzy scoring, and the
// ISRC-then-fuzzy match flow against a fake Apple API. With APPLE_MUSIC_* set (same variables
// as the server), it also runs a live round trip against the real catalog.
//
// build + run (from repo root; on macOS add -I/-L for homebrew openssl/asio):
//   g++ -std=c++20 -I src/include -o /tmp/test_apple tests/test_apple.cpp src/apple_music.cpp \
//       src/http_client.cpp -lcrypto -lcurl && /tmp/test_apple
#include <iostream>
#include <map>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>
#include "crow.h"
#include "../src/include/apple_music.hpp"
#include "../src/include/http_client.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { cerr << "FAIL line " << __LINE__ << ": " #cond << endl; failures++; } } while (0)

static string b64urlDecode(string s) {
	for (auto& c : s) c = c == '-' ? '+' : c == '_' ? '/' : c;
	while (s.size() % 4) s += '=';
	string out(s.size(), '\0');
	int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(&out[0]), reinterpret_cast<const unsigned char*>(s.data()), static_cast<int>(s.size()));
	if (n < 0) return "";
	size_t pad = s.size() - s.find_last_not_of('=') - 1;
	out.resize(static_cast<size_t>(n) - pad);
	return out;
}

// a fresh P-256 key as a PKCS#8 PEM, the same format as a MusicKit .p8
static EVP_PKEY* makeKey(string& pem_out) {
	EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
	EVP_PKEY* key = nullptr;
	if (pctx && EVP_PKEY_keygen_init(pctx) == 1 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx, NID_X9_62_prime256v1) == 1) {
		EVP_PKEY_keygen(pctx, &key);
	}
	EVP_PKEY_CTX_free(pctx);
	BIO* bio = BIO_new(BIO_s_mem());
	PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
	char* data = nullptr;
	long len = BIO_get_mem_data(bio, &data);
	pem_out.assign(data, static_cast<size_t>(len));
	BIO_free(bio);
	return key;
}

// verifies a JWS ES256 signature (raw r||s) with the key's public half
static bool verifyEs256(EVP_PKEY* key, const string& input, const string& raw_sig) {
	if (raw_sig.size() != 64) return false;
	ECDSA_SIG* sig = ECDSA_SIG_new();
	BIGNUM* r = BN_bin2bn(reinterpret_cast<const unsigned char*>(raw_sig.data()), 32, nullptr);
	BIGNUM* s = BN_bin2bn(reinterpret_cast<const unsigned char*>(raw_sig.data()) + 32, 32, nullptr);
	ECDSA_SIG_set0(sig, r, s);
	unsigned char* der = nullptr;
	int der_len = i2d_ECDSA_SIG(sig, &der);
	EVP_MD_CTX* ctx = EVP_MD_CTX_new();
	bool ok = EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1
		&& EVP_DigestVerifyUpdate(ctx, input.data(), input.size()) == 1
		&& EVP_DigestVerifyFinal(ctx, der, static_cast<size_t>(der_len)) == 1;
	EVP_MD_CTX_free(ctx);
	OPENSSL_free(der);
	ECDSA_SIG_free(sig);
	return ok;
}

// shaped like real catalog responses (trimmed); ids are made up
static const string SONGS_BY_ISRC = R"json({"data":[
	{"id":"900000001","type":"songs","attributes":{"name":"Bohemian Rhapsody","artistName":"Queen",
		"albumName":"A Night at the Opera (2011 Remaster)","durationInMillis":354947,"isrc":"gbum71029604",
		"url":"https://music.apple.com/us/album/x/1?i=900000001","contentRating":"clean",
		"artwork":{"width":3000,"height":3000,"url":"https://is1-ssl.mzstatic.com/image/thumb/a/{w}x{h}bb.jpg"}}},
	{"id":"900000002","type":"songs","attributes":{"name":"Bohemian Rhapsody (Live Aid)","artistName":"Queen",
		"albumName":"Bohemian Rhapsody (The Original Soundtrack)","durationInMillis":360000,"isrc":"GBUM71029604",
		"url":"https://music.apple.com/us/album/y/2?i=900000002"}},
	{"id":"900000003","type":"songs","attributes":{"name":"Song B","artistName":"Artist B","durationInMillis":200000,
		"isrc":"USAAA0000002","url":"https://music.apple.com/us/album/z/3?i=900000003","contentRating":"explicit"}}
]})json";

static const string SEARCH_RESULTS = R"json({"results":{"songs":{"href":"/v1/catalog/us/search?term=x","data":[
	{"id":"900000010","type":"songs","attributes":{"name":"Midnight City","artistName":"M83",
		"albumName":"Hurry Up, We're Dreaming","durationInMillis":243960,"url":"https://music.apple.com/us/album/m/4?i=900000010"}},
	{"id":"900000011","type":"songs","attributes":{"name":"Midnight City (Eric Prydz Remix)","artistName":"M83",
		"durationInMillis":480000,"url":"https://music.apple.com/us/album/m/5?i=900000011"}}
]}}})json";

int main() {
	// --- developer token: header/claims as apple specifies, signature verifies ---
	string pem;
	EVP_PKEY* key = makeKey(pem);
	CHECK(key != nullptr && pem.find("BEGIN PRIVATE KEY") != string::npos);
	string jwt = AppleMusicService::signDeveloperToken("TEAM123456", "KEY1234567", pem, 1700000000, 1702592000);
	size_t d1 = jwt.find('.'), d2 = jwt.rfind('.');
	CHECK(!jwt.empty() && d1 != string::npos && d2 != d1);
	if (!jwt.empty() && d1 != d2) {
		auto header = crow::json::load(b64urlDecode(jwt.substr(0, d1)));
		auto claims = crow::json::load(b64urlDecode(jwt.substr(d1 + 1, d2 - d1 - 1)));
		CHECK(header && string(header["alg"].s()) == "ES256" && string(header["kid"].s()) == "KEY1234567");
		CHECK(claims && string(claims["iss"].s()) == "TEAM123456" && claims["iat"].i() == 1700000000 && claims["exp"].i() == 1702592000);
		CHECK(jwt.find('=') == string::npos && jwt.find('+') == string::npos && jwt.find('/') == string::npos); // base64url, unpadded
		CHECK(verifyEs256(key, jwt.substr(0, d2), b64urlDecode(jwt.substr(d2 + 1))));
		CHECK(!verifyEs256(key, jwt.substr(0, d2) + "x", b64urlDecode(jwt.substr(d2 + 1)))); // tamper -> fails
	}
	CHECK(AppleMusicService::signDeveloperToken("T", "K", "not a key", 0, 1).empty());
	{
		// browser tokens carry the allowed origins; server tokens carry none
		string scoped = AppleMusicService::signDeveloperToken("T", "K", pem, 1, 2, {"https://sharedlist.us"});
		size_t a = scoped.find('.'), b = scoped.rfind('.');
		auto claims = crow::json::load(b64urlDecode(scoped.substr(a + 1, b - a - 1)));
		CHECK(claims && claims.has("origin") && claims["origin"].size() == 1 && string(claims["origin"][0].s()) == "https://sharedlist.us");
		CHECK(verifyEs256(key, scoped.substr(0, b), b64urlDecode(scoped.substr(b + 1))));
		auto plain = crow::json::load(b64urlDecode(jwt.substr(d1 + 1, d2 - d1 - 1)));
		CHECK(plain && !plain.has("origin"));
	}
	EVP_PKEY_free(key);

	// the cached token is reused, and unconfigured instances give none
	{
		HttpFn no_http = [](const HttpRequest&) { return string(); };
		AppleMusicService unconfigured(nullopt, no_http);
		CHECK(!unconfigured.configured() && unconfigured.developerToken().empty() && unconfigured.defaultRegion() == "us");
		CHECK(unconfigured.search("anything", 5, "us").empty() && unconfigured.lookupIsrcs({"X"}, "us").empty());
		string pem2;
		EVP_PKEY* k2 = makeKey(pem2);
		AppleMusicService configured(AppleMusicService::Config{"TEAM", "KID", pem2, "gb"}, no_http);
		string t1 = configured.developerToken();
		CHECK(!t1.empty() && t1 == configured.developerToken() && configured.defaultRegion() == "gb");
		auto browser = configured.browserToken();
		CHECK(!browser.token.empty() && browser.token != t1 && browser.token == configured.browserToken().token);
		CHECK(browser.expires_at - time(nullptr) <= 12 * 3600 && browser.expires_at > time(nullptr));
		CHECK(unconfigured.browserToken().token.empty());
		EVP_PKEY_free(k2);
	}

	// --- urls ---
	CHECK(AppleMusicService::isrcLookupUrl("US", {"A1", "B2"}) == "https://api.music.apple.com/v1/catalog/us/songs?filter%5Bisrc%5D=A1,B2");
	CHECK(AppleMusicService::isrcLookupUrl("bogus!", {"A1"}).find("/catalog/us/") != string::npos); // bad storefront -> us
	CHECK(AppleMusicService::searchUrl("gb", "a b&c", 5) == "https://api.music.apple.com/v1/catalog/gb/search?types=songs&limit=5&term=a%20b%26c");

	// --- parsing ---
	auto songs = AppleMusicService::parseSongs(SONGS_BY_ISRC);
	CHECK(songs.size() == 3);
	if (songs.size() == 3) {
		CHECK(songs[0].id == "900000001" && songs[0].isrc == "GBUM71029604" && songs[0].duration_ms == 354947);
		CHECK(songs[0].image_url == "https://is1-ssl.mzstatic.com/image/thumb/a/300x300bb.jpg" && !songs[0].explicit_);
		CHECK(songs[2].explicit_ && songs[1].image_url.empty());
	}
	CHECK(AppleMusicService::parseSearch(SEARCH_RESULTS).size() == 2);
	CHECK(AppleMusicService::parseSongs(R"json({"errors":[{"status":"401","title":"Unauthorized"}]})json").empty());
	CHECK(AppleMusicService::parseSearch(R"json({"results":{}})json").empty());
	CHECK(AppleMusicService::parseSongs("<html>").empty());
	CHECK(AppleMusicService::parseStorefront(R"json({"data":[{"id":"gb","type":"storefronts","attributes":{"name":"United Kingdom"}}]})json") == string("gb"));
	CHECK(!AppleMusicService::parseStorefront(R"json({"errors":[{"status":"403","title":"Forbidden"}]})json"));
	CHECK(!AppleMusicService::parseStorefront(R"json({"data":[]})json") && !AppleMusicService::parseStorefront(""));
	CHECK(AppleMusicService::storefrontUrl() == "https://api.music.apple.com/v1/me/storefront");

	// --- fuzzy scoring (shared across services) ---
	auto song = [](string id, string name, string artist, long long ms) {
		CatalogTrack t; t.service = "apple"; t.id = id; t.name = name; t.artists = {artist}; t.duration_ms = ms; return t;
	};
	auto query = [](string isrc, string name, vector<string> artists, long long ms) {
		CatalogTrack t; t.service = "spotify"; t.isrc = isrc; t.name = name; t.artists = artists; t.duration_ms = ms; return t;
	};
	CatalogTrack original = song("1", "Midnight City", "M83", 243960);
	CatalogTrack remix = song("2", "Midnight City (Eric Prydz Remix)", "M83", 480000);
	CatalogTrack other = song("3", "Wait", "M83", 343000);
	CatalogTrack cover = song("4", "Midnight City", "Some Cover Band", 250000);
	CatalogTrack spotify_q = query("", "Midnight City - Remastered 2011", {"M83", "Someone Else"}, 244000);
	CHECK(similarity(spotify_q, original) >= FUZZY_THRESHOLD);
	CHECK(similarity(spotify_q, original) > similarity(spotify_q, remix)); // same title, wrong length
	CHECK(similarity(spotify_q, other) < FUZZY_THRESHOLD);
	CHECK(similarity(spotify_q, cover) < FUZZY_THRESHOLD);
	CatalogTrack feat_q = query("", "Sunflower (feat. Swae Lee)", {"Post Malone", "Swae Lee"}, 158000);
	CHECK(similarity(feat_q, song("5", "Sunflower (Spider-Man: Into the Spider-Verse)", "Post Malone & Swae Lee", 158040)) >= FUZZY_THRESHOLD);
	// the other direction: an apple query ("A & B") against spotify's separate artists
	CatalogTrack apple_q = song("6", "Sunflower", "Post Malone & Swae Lee", 158040);
	CHECK(similarity(apple_q, query("", "Sunflower - Spider-Man: Into the Spider-Verse", {"Post Malone", "Swae Lee"}, 158000)) >= FUZZY_THRESHOLD);

	// a configured apple service whose http goes to `fake`, for the matching flows below
	string svc_pem;
	EVP_PKEY* svc_key = makeKey(svc_pem);
	auto appleOn = [&](function<string(const string&)> fake) {
		return make_unique<AppleMusicService>(AppleMusicService::Config{"T", "K", svc_pem, "us"},
			[fake](const HttpRequest& r) { return fake(r.url); });
	};

	// --- match flow against a fake apple API ---
	{
		vector<string> requested;
		auto fake = [&](const string& url) -> string {
			requested.push_back(url);
			if (url.find("/songs?filter%5Bisrc%5D=") != string::npos) return SONGS_BY_ISRC;
			if (url.find("/search?") != string::npos && url.find("Midnight") != string::npos) return SEARCH_RESULTS;
			return R"json({"results":{}})json";
		};
		auto svc = appleOn(fake);
		vector<CatalogTrack> qs = {
			query("GBUM71029604", "Bohemian Rhapsody - Remastered 2011", {"Queen"}, 354320), // isrc, two apple releases
			query("usaaa0000002", "Song B", {"Artist B"}, 200000),                          // isrc, lower case
			query("", "Midnight City", {"M83"}, 243960),                                     // no isrc -> fuzzy
			query("ZZZZZ9999999", "Nothing Like It", {"Nobody"}, 100000),                    // isrc miss -> fuzzy miss
		};
		auto m = matchOn(*svc, qs, "us");
		CHECK(m.size() == 4);
		if (m.size() == 4) {
			CHECK(m[0] && m[0]->method == "isrc" && m[0]->track.id == "900000001"); // studio cut, not live
			CHECK(m[1] && m[1]->method == "isrc" && m[1]->track.id == "900000003");
			CHECK(m[2] && m[2]->method == "fuzzy" && m[2]->track.id == "900000010" && m[2]->score >= FUZZY_THRESHOLD);
			CHECK(!m[3]);
		}
		CHECK(requested.size() == 3); // one batched ISRC lookup + two fuzzy searches
		CHECK(!requested.empty() && requested[0].find("GBUM71029604,USAAA0000002,ZZZZZ9999999") != string::npos);

		// 30 ISRCs -> two lookups of <= 25; fuzzy budget caps searches
		requested.clear();
		vector<CatalogTrack> many;
		for (int i = 0; i < 30; i++) many.push_back(query("QQQQQ00000" + to_string(10 + i), "x" + to_string(i), {"y"}, 1000));
		matchOn(*svc, many, "us", 2);
		size_t lookups = 0, searches = 0;
		for (auto& u : requested) (u.find("filter%5Bisrc%5D") != string::npos ? lookups : searches)++;
		CHECK(lookups == 2 && searches == 2);
	}

	// --- candidates for the add panel: same recording first, then the closest search results ---
	{
		vector<string> requested;
		auto fake = [&](const string& url) -> string {
			requested.push_back(url);
			if (url.find("/songs?filter%5Bisrc%5D=") != string::npos) return SONGS_BY_ISRC;
			if (url.find("/search?") != string::npos && url.find("Midnight") != string::npos) return SEARCH_RESULTS;
			return R"json({"results":{}})json";
		};
		auto svc = appleOn(fake);
		// ISRC with two releases: both offered, the studio cut first; song B (another ISRC) isn't
		auto c = candidates(*svc, query("gbum71029604", "Bohemian Rhapsody - Remastered 2011", {"Queen"}, 354320), "us");
		CHECK(c.size() == 2);
		if (c.size() == 2) {
			CHECK(c[0].track.id == "900000001" && c[0].method == "isrc" && c[1].track.id == "900000002" && c[1].method == "isrc");
		}
		CHECK(requested.size() == 2); // the lookup, then a search for alternatives

		// limit met by the ISRC lookup alone: no search
		requested.clear();
		c = candidates(*svc, query("GBUM71029604", "Bohemian Rhapsody", {"Queen"}, 354320), "us", 1);
		CHECK(c.size() == 1 && requested.size() == 1);

		// no ISRC: closest search results, best first, remix offered as an alternative
		requested.clear();
		c = candidates(*svc, query("", "Midnight City", {"M83"}, 243960), "us");
		CHECK(c.size() == 2 && requested.size() == 1);
		if (c.size() == 2) {
			CHECK(c[0].track.id == "900000010" && c[0].method == "fuzzy" && c[0].score > c[1].score);
			CHECK(c[1].track.id == "900000011");
		}
		// weak matches are left out entirely
		c = candidates(*svc, query("", "Midnight City", {"Somebody Else Entirely"}, 30000), "us");
		for (auto& m : c) CHECK(m.score >= ALTERNATIVE_THRESHOLD);
		// nothing to go on: nothing offered
		CHECK(candidates(*svc, query("", "", {}, 0), "us").empty());
	}

	// --- the user's library: playlists and their tracks, with the music user token ---
	{
		static const string LIB_PLAYLISTS_1 = R"json({"data":[
			{"id":"p.ABC","type":"library-playlists","attributes":{"name":"Road Trip","description":{"standard":"windows down"},
			 "lastModifiedDate":"2026-11-01T10:00:00Z","artwork":{"width":null,"height":null,"url":"https://is1-ssl.mzstatic.com/a/{w}x{h}cc.jpg"}}},
			{"id":"p.NOART","type":"library-playlists","attributes":{"name":"No Art"}}],
			"next":"/v1/me/library/playlists?offset=2"})json";
		static const string LIB_PLAYLISTS_2 = R"json({"data":[{"id":"p.LAST","type":"library-playlists","attributes":{"name":"Last","canEdit":false}}]})json";
		static const string LIB_TRACKS_1 = R"json({"data":[
			{"id":"i.1","type":"library-songs","attributes":{"name":"Bohemian Rhapsody","artistName":"Queen","durationInMillis":354947,
			 "playParams":{"id":"i.1","kind":"song","isLibrary":true,"catalogId":"900000001"}},
			 "relationships":{"catalog":{"data":[{"id":"900000001","type":"songs","attributes":{"name":"Bohemian Rhapsody","artistName":"Queen",
			  "albumName":"A Night at the Opera","durationInMillis":354947,"isrc":"gbum71029604","url":"https://music.apple.com/us/song/900000001"}}]}}},
			{"id":"i.2","type":"library-songs","attributes":{"name":"My Demo","artistName":"Me","durationInMillis":1000,
			 "playParams":{"id":"i.2","kind":"song","isLibrary":true}},"relationships":{"catalog":{"data":[]}}}],
			"next":"/v1/me/library/playlists/p.ABC/tracks?offset=2&include=catalog"})json";
		static const string LIB_TRACKS_2 = R"json({"data":[
			{"id":"i.3","type":"library-songs","attributes":{"name":"Song B","artistName":"Artist B",
			 "playParams":{"id":"i.3","kind":"song","isLibrary":true,"catalogId":"900000003"}}}]})json";
		vector<HttpRequest> seen;
		AppleMusicService lib(AppleMusicService::Config{"T", "K", svc_pem, "us"}, [&](const HttpRequest& r) -> string {
			seen.push_back(r);
			bool user = find(r.headers.begin(), r.headers.end(), string("Music-User-Token: mut-1")) != r.headers.end();
			if (!user || r.bearer.empty()) return R"json({"errors":[{"status":"401"}]})json";
			const string& u = r.url;
			if (u == "https://api.music.apple.com/v1/me/library/playlists?limit=100") return LIB_PLAYLISTS_1;
			if (u == "https://api.music.apple.com/v1/me/library/playlists?offset=2") return LIB_PLAYLISTS_2;
			if (u == "https://api.music.apple.com/v1/me/library/playlists/p.ABC")
				return R"json({"data":[{"id":"p.ABC","type":"library-playlists","attributes":{"name":"Road Trip"}}]})json";
			if (u == "https://api.music.apple.com/v1/me/library/playlists/p.ABC/tracks?limit=100&include=catalog") return LIB_TRACKS_1;
			if (u == "https://api.music.apple.com/v1/me/library/playlists/p.ABC/tracks?offset=2&include=catalog") return LIB_TRACKS_2;
			return R"json({"errors":[{"status":"404"}]})json";
		});
		UserAuth mut{"mut-1", "gb"};

		auto pls = lib.playlists(mut);
		CHECK(pls.size() == 3); // two pages, the "next" path resolved against the api host
		if (pls.size() == 3) {
			CHECK(pls[0].service == "apple" && pls[0].id == "p.ABC" && pls[0].name == "Road Trip" && pls[0].description == "windows down");
			CHECK(pls[0].image_url == "https://is1-ssl.mzstatic.com/a/640x640cc.jpg" && pls[0].image_width == 640);
			CHECK(pls[0].snapshot == "2026-11-01T10:00:00Z");
			CHECK(pls[1].image_url.empty() && pls[1].image_width == 0 && pls[2].id == "p.LAST");
			CHECK(pls[0].editable && !pls[2].editable); // canEdit missing: assume it's theirs
		}
		CHECK(!seen.empty() && !seen[0].bearer.empty()); // developer token + the user's token
		CHECK(lib.playlists(UserAuth{}).empty() && lib.playlists(UserAuth{"wrong", "us"}).empty());
		auto one = lib.playlist(mut, "p.ABC");
		CHECK(one && one->name == "Road Trip");
		CHECK(!lib.playlist(mut, "p.MISSING"));

		bool complete = false;
		auto tracks = lib.playlistTracks(mut, "p.ABC", &complete);
		CHECK(complete);
		CHECK(lib.playlistTracks(mut, "p.GONE", &complete).empty() && !complete);
		CHECK(tracks.size() == 3);
		if (tracks.size() == 3) {
			// the catalog song: real apple id, ISRC (so it keys by recording and matches across services)
			CHECK(tracks[0].service == "apple" && tracks[0].id == "900000001" && tracks[0].isrc == "GBUM71029604"
				&& tracks[0].key() == "isrc:GBUM71029604" && tracks[0].album == "A Night at the Opera");
			// a library-only upload: its library id, no ISRC
			CHECK(tracks[1].id == "i.2" && tracks[1].isrc.empty() && tracks[1].key() == "apple:i.2");
			// no catalog relationship sent, but playParams knows the catalog id
			CHECK(tracks[2].id == "900000003" && tracks[2].name == "Song B");
		}
		CHECK(AppleMusicService(nullopt, [](const HttpRequest&) { return string(); }).playlistTracks(mut, "p.ABC").empty());
	}

	// --- live: only when the server's APPLE_MUSIC_* variables are set ---
	if (auto config = AppleMusicService::configFromEnv()) {
		HttpClient http;
		AppleMusicService apple(config, httpVia(http));
		CHECK(!apple.developerToken().empty());
		auto found = apple.search("Bohemian Rhapsody Queen", 5, config->storefront);
		CHECK(!found.empty());
		if (!found.empty()) {
			cout << "live search: " << found[0].name << " / " << found[0].artistNames() << " isrc " << found[0].isrc << endl;
			auto m = matchOn(apple, {found[0]}, config->storefront);
			CHECK(m.size() == 1 && m[0] && m[0]->method == "isrc" && m[0]->track.isrc == found[0].isrc);
			if (m.size() == 1 && m[0]) cout << "live isrc lookup: " << m[0]->track.id << " " << m[0]->track.url << endl;
		}
	} else {
		cout << "live apple check skipped (APPLE_MUSIC_TEAM_ID / _KEY_ID / _PRIVATE_KEY_PATH not set)" << endl;
	}

	EVP_PKEY_free(svc_key);
	cout << (failures ? "FAILED" : "all passed") << endl;
	return failures ? 1 : 0;
}
