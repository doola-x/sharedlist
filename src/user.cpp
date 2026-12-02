#include <ctime>
#include <cstdlib>
#include "include/crow.h"
#include <iostream>
#include <stdexcept>
#include "dal.hpp"
#include "include/user.hpp"

using namespace std;

// SPOTIFY_ACCOUNTS_BASE overrides the endpoint (tests point it at a fake upstream)
static const string SPOTIFY_ACCOUNTS = getenv("SPOTIFY_ACCOUNTS_BASE") ? getenv("SPOTIFY_ACCOUNTS_BASE") : "https://accounts.spotify.com/";

UserModel User::getUser(const string& username) const {
	DbParams params = {username};
	const string sql = "select id, username, salt, hashword from users where username = ?";

	vector<UserModel> users = db->query<UserModel>(sql, params);
    if (users.size() > 1 || users.size() == 0) {
        throw std::logic_error("conflict! more than one or no users.");
    }

    return users[0];
}

UserModel User::getUserById(int user_id) const {
	DbParams params = {user_id};
	const string sql = "select id, username, salt, hashword from users where id = ?";
	vector<UserModel> users = db->query<UserModel>(sql, params);
	return users.size() == 1 ? users[0] : UserModel{};
}

int User::signupUser(const string& username, const string& hashword, const string& salt) const {
	if (username.empty() || hashword.empty()) {
		return -1;
	}
	DbParams params = {username, hashword, salt};
	const string sql = "insert into users (username, hashword, salt) values(?, ?, ?)";
	return db->prepareStatement(sql, params);
}

int User::loginUser(const string& username, const string& password) const {
	UserModel user = getUser(username);
	if (!user.id) {
		cerr << "results were empty during signin for user " << username << endl;
		return -1;
	}
	string testHash = crypto->hashword(password, user.salt);
	return testHash == user.hashword ? 0 : -1;
}

int User::recordState(int user_id, const string& state) const {
	DbParams params = {user_id, state};
	const string sql = "insert into spotify_state (user_id, state, valid) values (?, ?, 1)";
	return db->prepareStatement(sql, params);
}

SpotifyStateModel User::fetchState(const string& state) const {
	DbParams params = {state};
	const string sql = "select id, user_id, state, created_at, valid from spotify_state where state = ? and valid = 1";
	vector<SpotifyStateModel> states = db->query<SpotifyStateModel>(sql, params);
	return states.empty() ? SpotifyStateModel{} : states[0];
}

// the first service someone links becomes their default until they choose otherwise
static void claimDefault(const Database* db, int user_id, const string& service) {
	db->prepareStatement("update users set default_service = ? where id = ? and default_service is null", {service, user_id});
}

static const string LINK_COLUMNS =
	"user_id, service, coalesce(access_token, ''), coalesce(refresh_token, ''), coalesce(expires_at, 0),"
	" coalesce(external_id, ''), coalesce(display_name, ''), coalesce(image_url, ''), coalesce(product, ''),"
	" coalesce(region, ''), coalesce(linked_at, '')";

int User::saveSpotifyTokens(int user_id, const string& access_token, const string& refresh_token, int expires_in) const {
	string access = crypto->sealToken(access_token), refresh = crypto->sealToken(refresh_token);
	if (access.empty() || refresh.empty()) {
		cerr << "not saving spotify tokens for user " << user_id << ": SHAREDLIST_TOKEN_KEY isn't configured" << endl;
		return 1;
	}
	DbParams params = {user_id, access, refresh, static_cast<int64_t>(std::time(nullptr)) + expires_in};
	const string sql =
		"insert into service_links (user_id, service, access_token, refresh_token, expires_at) values (?, 'spotify', ?, ?, ?)"
		" on conflict(user_id, service) do update set access_token = excluded.access_token,"
		" refresh_token = excluded.refresh_token, expires_at = excluded.expires_at, updated_at = current_timestamp";
	if (db->prepareStatement(sql, params) == 1) return 1;
	claimDefault(db, user_id, "spotify");
	return db->prepareStatement("update spotify_state set valid = 0 where user_id = ?", {user_id});
}

int User::saveSpotifyProfile(int user_id, const crow::json::rvalue& profile) const {
	DbParams params = {jsonString(profile, "id"), jsonString(profile, "display_name"), firstImageUrl(profile),
		jsonString(profile, "product"), jsonString(profile, "country"), user_id};
	const string sql = "update service_links set external_id = ?, display_name = ?, image_url = ?, product = ?,"
		" region = ?, updated_at = current_timestamp where user_id = ? and service = 'spotify'";
	return db->prepareStatement(sql, params);
}

optional<ServiceLinkModel> User::link(int user_id, const string& service) const {
	auto rows = db->query<ServiceLinkModel>("select " + LINK_COLUMNS + " from service_links where user_id = ? and service = ?",
		{user_id, service});
	if (rows.empty()) return nullopt;
	return rows[0];
}

vector<ServiceLinkModel> User::links(int user_id) const {
	return db->query<ServiceLinkModel>("select " + LINK_COLUMNS + " from service_links where user_id = ? order by linked_at, rowid",
		{user_id});
}

int User::unlink(int user_id, const string& service) const {
	if (db->prepareStatement("delete from service_links where user_id = ? and service = ?", {user_id, service}) == 1) return 1;
	// the saved default may now point at nothing; defaultService() falls back, so just clear it
	return db->prepareStatement("update users set default_service = null where id = ? and default_service = ?", {user_id, service});
}

string User::defaultService(int user_id) const {
	auto linked = links(user_id);
	if (linked.empty()) return "";
	auto rows = db->query<StringModel>("select coalesce(default_service, '') from users where id = ?", {user_id});
	string saved = rows.empty() ? "" : rows[0].value;
	for (auto& l : linked) if (l.service == saved) return saved;
	return linked[0].service; // earliest link
}

int User::setDefaultService(int user_id, const string& service) const {
	if (!link(user_id, service)) return 1;
	return db->prepareStatement("update users set default_service = ? where id = ?", {service, user_id});
}

int User::linkApple(int user_id, const string& music_user_token, const string& storefront) const {
	string sealed = crypto->sealToken(music_user_token);
	if (sealed.empty()) {
		cerr << "not saving apple music token for user " << user_id << ": SHAREDLIST_TOKEN_KEY isn't configured" << endl;
		return 1;
	}
	const string sql =
		"insert into service_links (user_id, service, access_token, region) values (?, 'apple', ?, ?)"
		" on conflict(user_id, service) do update set access_token = excluded.access_token,"
		" region = excluded.region, updated_at = current_timestamp";
	if (db->prepareStatement(sql, {user_id, sealed, storefront}) == 1) return 1;
	claimDefault(db, user_id, "apple");
	return 0;
}

string User::appleUserToken(int user_id) const {
	auto l = link(user_id, "apple");
	if (!l || l->access_token.empty()) return "";
	auto token = crypto->openToken(l->access_token);
	return token ? *token : "";
}

string User::getValidAccessToken(int user_id, const HttpClient& http) const {
	auto l = link(user_id, "spotify");
	if (!l || l->refresh_token.empty()) return "";
	bool legacy_access = false, legacy_refresh = false;
	auto access = crypto->openToken(l->access_token, &legacy_access);
	auto refresh = crypto->openToken(l->refresh_token, &legacy_refresh);
	if (!access || !refresh) {
		cerr << "can't decrypt spotify tokens for user " << user_id << " (SHAREDLIST_TOKEN_KEY changed?)" << endl;
		return "";
	}
	bool fresh = l->expires_at - static_cast<long long>(std::time(nullptr)) > 60;
	if (fresh) {
		// tokens saved before encryption existed: seal them now that we've read them
		if ((legacy_access || legacy_refresh) && crypto->tokenKeyConfigured()) {
			int remaining = static_cast<int>(l->expires_at - static_cast<long long>(std::time(nullptr)));
			saveSpotifyTokens(user_id, *access, *refresh, remaining);
		}
		return *access;
	}

	const char* client_id = getenv("SPOTIFY_CLIENT_ID");
	const char* client_secret = getenv("SPOTIFY_CLIENT_SECRET");
	if (!client_id || !client_secret) {
		cerr << "SPOTIFY_CLIENT_ID/SECRET not set" << endl;
		return "";
	}

	// refresh tokens are opaque and may contain characters that need escaping
	char* escaped = curl_easy_escape(nullptr, refresh->c_str(), 0);
	string post_data = string("grant_type=refresh_token&refresh_token=") + (escaped ? escaped : "");
	curl_free(escaped);

	string response = http.request(SPOTIFY_ACCOUNTS + "api/token", "POST", post_data, client_id, client_secret);
	crow::json::rvalue body = crow::json::load(response);
	if (!body || !body.has("access_token") || !body.has("expires_in")) {
		cerr << "token refresh failed: " << response << endl;
		return "";
	}

	// Spotify only sometimes rotates the refresh token; keep the old one otherwise
	string new_refresh = body.has("refresh_token") ? string(body["refresh_token"].s()) : *refresh;
	if (saveSpotifyTokens(user_id, body["access_token"].s(), new_refresh, static_cast<int>(body["expires_in"].i())) == 1) return "";
	return body["access_token"].s();
}
