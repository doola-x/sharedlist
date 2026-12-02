#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace std;

// Apple Music catalog access for cross-service matching (phase 1: no user sign-in).
//
// Configured from the API's environment, like the spotify credentials:
//   APPLE_MUSIC_TEAM_ID           developer account team id
//   APPLE_MUSIC_KEY_ID            MusicKit key id
//   APPLE_MUSIC_PRIVATE_KEY_PATH  path to the key's .p8 file (or APPLE_MUSIC_PRIVATE_KEY:
//                                 the PEM itself, newlines written as \n)
//   APPLE_MUSIC_STOREFRONT        optional fallback storefront (default "us")
// Unconfigured, everything here is a no-op and search simply has no apple matches.

struct AppleSong {
	string id;
	string name;
	string artists;   // apple's single artist string, e.g. "A & B"
	string album;
	string isrc;      // upper case
	string url;       // music.apple.com link
	string image_url; // artwork at 300x300
	long long duration_ms = 0;
	bool explicit_ = false;
};

// what we know about the track being matched (from the user's own service)
struct MatchQuery {
	string isrc;
	string name;
	string artists; // comma separated, first is the primary artist
	long long duration_ms = 0;
};

struct TrackMatch {
	AppleSong song;
	string method;      // "isrc": same recording | "fuzzy": closest by title/artist/duration
	double score = 0.0; // 1.0 for isrc
};

// GET url -> response body. production signs with the developer token; tests return fixtures.
using HttpGet = function<string(const string& url)>;

class AppleMusic {
public:
	struct Config {
		string team_id;
		string key_id;
		string private_key_pem;
		string storefront = "us";
	};
	static optional<Config> configFromEnv(); // nullopt when not (fully) configured

	explicit AppleMusic(optional<Config> config);
	bool configured() const { return config.has_value(); }
	string fallbackStorefront() const { return config ? config->storefront : "us"; }
	// cached; re-signed a day before it expires. "" if signing fails.
	string developerToken();

	// ES256 JWT as Apple expects: header {alg, kid}, claims {iss, iat, exp[, origin]}. "" on failure.
	// origins (e.g. "https://sharedlist.us") restrict where a browser may use the token.
	static string signDeveloperToken(const string& team_id, const string& key_id, const string& pem,
		int64_t issued_at, int64_t expires_at, const vector<string>& origins = {});

	// a short-lived token for MusicKit JS in the browser (which can't be kept secret), limited to
	// SHAREDLIST_ORIGIN when set. separate from the server's own token. "" if unconfigured.
	struct BrowserToken { string token; int64_t expires_at = 0; };
	BrowserToken browserToken();

	// checks a music user token by asking apple for that user's storefront; nullopt if apple
	// rejects it. get_with_user_token must send the developer token and Music-User-Token header.
	static string storefrontUrl();
	static optional<string> parseStorefront(const string& body);

	static string isrcLookupUrl(const string& storefront, const vector<string>& isrcs);
	static string searchUrl(const string& storefront, const string& term, int limit);
	static vector<AppleSong> parseSongs(const string& body);  // /catalog/{sf}/songs response
	static vector<AppleSong> parseSearch(const string& body); // /catalog/{sf}/search response
	// 0..1, how likely the song is the queried track (title, primary artist, duration)
	static double similarity(const MatchQuery& query, const AppleSong& song);
	static constexpr double FUZZY_THRESHOLD = 0.8;

	// options for one track, best first, for a person to choose from: releases of the same
	// recording (ISRC) first, then the closest catalog search results. at most `limit`; search
	// results below ALTERNATIVE_THRESHOLD are left out. two requests at most.
	static vector<TrackMatch> candidates(const MatchQuery& query, const string& storefront,
		const HttpGet& get, size_t limit = 3);
	static constexpr double ALTERNATIVE_THRESHOLD = 0.5;

	// best apple match per query, in order. ISRCs are looked up in batches of 25; queries the
	// lookup can't answer fall back to a catalog search, at most fuzzy_budget of them.
	static vector<optional<TrackMatch>> match(const vector<MatchQuery>& queries, const string& storefront,
		const HttpGet& get, int fuzzy_budget = 5);

private:
	optional<Config> config;
	vector<string> origins; // SHAREDLIST_ORIGIN, comma separated
	mutex token_mutex;
	string token;
	int64_t token_expires_at = 0;
	BrowserToken browser_token;
};
