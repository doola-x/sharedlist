#pragma once
#include <mutex>
#include "music_service.hpp"

// Spotify, behind the MusicService interface. Credentials come from the API's environment
// (SPOTIFY_CLIENT_ID / SPOTIFY_CLIENT_SECRET on the systemd unit); SPOTIFY_API_BASE and
// SPOTIFY_ACCOUNTS_BASE point it at fakes in tests.
class SpotifyService : public MusicService {
public:
	SpotifyService(HttpFn http, string client_id, string client_secret);
	static unique_ptr<SpotifyService> fromEnv(HttpFn http);

	string name() const override { return "spotify"; }
	bool configured() const override { return !client_id.empty() && !client_secret.empty(); }
	vector<CatalogTrack> search(const string& query, int limit, const string& region) override;
	vector<CatalogTrack> lookupIsrcs(const vector<string>& isrcs, const string& region) override;
	vector<CatalogPlaylist> playlists(const UserAuth& auth) override;
	optional<CatalogPlaylist> playlist(const UserAuth& auth, const string& playlist_id) override;
	vector<CatalogTrack> playlistTracks(const UserAuth& auth, const string& playlist_id, bool* complete = nullptr) override;
	optional<TokenGrant> refresh(const string& refresh_token) override;

	// spotify-only: the oauth sign-in
	string authorizeUrl(const string& redirect_uri, const string& state, const string& scope) const;
	optional<TokenGrant> exchangeCode(const string& code, const string& redirect_uri);
	optional<AccountProfile> profile(const string& user_token);

	// parsers, public for tests
	static CatalogTrack parseTrack(const crow::json::rvalue& item);
	static vector<CatalogTrack> parseSearch(const string& body);
	static CatalogPlaylist parsePlaylist(const crow::json::rvalue& item);

private:
	string get(const string& url, const string& token);
	optional<TokenGrant> tokenRequest(const string& form);
	string appToken(); // client-credentials token for catalog calls, cached until near expiry

	HttpFn http;
	string client_id, client_secret;
	mutex app_token_mutex;
	string app_token;
	long long app_token_expires_at = 0;
};
