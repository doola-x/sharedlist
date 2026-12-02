#pragma once
#include "dal.hpp"
#include "crypto.hpp"
#include "models.hpp"
#include "http_client.hpp"
#include "music_service.hpp"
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
	// store (or replace) a service's tokens. expires_in 0 = doesn't expire; an empty refresh token
	// or region keeps the stored one. the first link becomes the default service.
	int saveLink(int user_id, const string& service, const string& access_token, const string& refresh_token,
		int expires_in, const string& region = "") const;
	int saveProfile(int user_id, const string& service, const AccountProfile& profile) const;
	// marks a user's pending spotify oauth states used, once a sign-in completes
	int consumeOauthStates(int user_id) const;
	// usable credentials for one service: decrypted, refreshed through the service when they're
	// about to expire. empty token if not linked (or the stored token can't be used).
	UserAuth auth(int user_id, MusicService& service) const;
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
