#pragma once
#include <cstdint>
#include <mutex>
#include "music_service.hpp"

// Apple Music, behind the MusicService interface.
//
// Configured from the API's environment, like the spotify credentials:
//   APPLE_MUSIC_TEAM_ID           developer account team id
//   APPLE_MUSIC_KEY_ID            MusicKit key id
//   APPLE_MUSIC_PRIVATE_KEY_PATH  path to the key's .p8 file (or APPLE_MUSIC_PRIVATE_KEY:
//                                 the PEM itself, newlines written as \n)
//   APPLE_MUSIC_STOREFRONT        optional fallback storefront (default "us")
//   SHAREDLIST_ORIGIN             origins the browser token is limited to (comma separated)
// Unconfigured, it reports configured() == false and every call returns nothing.
class AppleMusicService : public MusicService {
public:
	struct Config {
		string team_id;
		string key_id;
		string private_key_pem;
		string storefront = "us";
	};
	static optional<Config> configFromEnv(); // nullopt when not (fully) configured

	AppleMusicService(optional<Config> config, HttpFn http);

	string name() const override { return "apple"; }
	bool configured() const override { return config.has_value(); }
	string defaultRegion() const override { return config ? config->storefront : "us"; }
	vector<CatalogTrack> search(const string& query, int limit, const string& region) override;
	vector<CatalogTrack> lookupIsrcs(const vector<string>& isrcs, const string& region) override;
	// the user's library playlists (their music user token is auth.token)
	vector<CatalogPlaylist> playlists(const UserAuth& auth) override;
	optional<CatalogPlaylist> playlist(const UserAuth& auth, const string& playlist_id) override;
	vector<CatalogTrack> playlistTracks(const UserAuth& auth, const string& playlist_id, bool* complete = nullptr) override;
	// music user tokens can't be refreshed; the user re-links when one expires
	optional<TokenGrant> refresh(const string&) override { return nullopt; }

	// the server's own developer token: cached, re-signed a day before it expires. "" on failure.
	string developerToken();
	// a short-lived token for MusicKit JS in the browser (which can't keep it secret), limited to
	// SHAREDLIST_ORIGIN when set, and separate from the server's own token.
	struct BrowserToken { string token; int64_t expires_at = 0; };
	BrowserToken browserToken();
	// asks apple whose a music user token is: their storefront, or nullopt if apple rejects it
	optional<string> verifyUserToken(const string& music_user_token);

	// ES256 JWT as Apple expects: header {alg, kid}, claims {iss, iat, exp[, origin]}. "" on failure.
	static string signDeveloperToken(const string& team_id, const string& key_id, const string& pem,
		int64_t issued_at, int64_t expires_at, const vector<string>& origins = {});
	static string isrcLookupUrl(const string& storefront, const vector<string>& isrcs);
	static string searchUrl(const string& storefront, const string& term, int limit);
	static string storefrontUrl();
	static vector<CatalogTrack> parseSongs(const string& body);  // /catalog/{sf}/songs response
	static vector<CatalogTrack> parseSearch(const string& body); // /catalog/{sf}/search response
	static optional<string> parseStorefront(const string& body);
	static CatalogPlaylist parseLibraryPlaylist(const crow::json::rvalue& item);
	static CatalogTrack parseLibrarySong(const crow::json::rvalue& item); // prefers its catalog song

private:
	string get(const string& url, const vector<string>& headers = {});

	optional<Config> config;
	HttpFn http;
	vector<string> origins;
	mutex token_mutex;
	string token;
	int64_t token_expires_at = 0;
	BrowserToken browser_token;
};
