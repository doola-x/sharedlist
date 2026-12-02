#pragma once
#include "dal.hpp"
#include "crypto.hpp"
#include "models.hpp"
#include "http_client.hpp"
#include <optional>
#include <vector>

using namespace std;

class User {
public:
	const Database* db;
	const Crypto* crypto;

    User() : db(nullptr), crypto(nullptr) {}
	User(const Database* _db, const Crypto* _crypto) : db(_db), crypto(_crypto) {}
	~User() {}
    User operator=(const User& other) = delete;
    
	int signupUser(const string& username, const string& hashword, const string& salt) const;
	int loginUser(const string& username, const string& password) const;
	int recordState(int user_id, const string& state) const;
	// --- linked music services (service_links). every token write goes through Crypto::sealToken.
	// spotify: oauth tokens from /sso_callback; also marks the oauth state used
	int saveSpotifyTokens(int user_id, const string& access_token, const string& refresh_token, int expires_in) const;
	int saveSpotifyProfile(int user_id, const crow::json::rvalue& profile) const;
	// a usable spotify access token, refreshed when it's about to expire. "" if not linked.
	string getValidAccessToken(int user_id, const HttpClient& http) const;
	// apple music: the music user token MusicKit returned, and the storefront apple reported
	int linkApple(int user_id, const string& music_user_token, const string& storefront) const;
	string appleUserToken(int user_id) const; // "" if not linked
	optional<ServiceLinkModel> link(int user_id, const string& service) const;
	vector<ServiceLinkModel> links(int user_id) const;
	int unlink(int user_id, const string& service) const;
	// the service search/playback use: the saved choice if it's still linked, else whichever
	// service was linked first, else ""
	string defaultService(int user_id) const;
	int setDefaultService(int user_id, const string& service) const; // must be linked; 1 on failure
    UserModel getUser(const string& username) const;
    UserModel getUserById(int user_id) const;
	SpotifyStateModel fetchState(const string& state) const;
};
