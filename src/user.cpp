#include <ctime>
#include <cstdlib>
#include "include/crow.h"
#include <iostream>
#include <stdexcept>
#include "dal.hpp"
#include "include/user.hpp"

using namespace std;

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

int User::saveLink(int user_id, const string& service, const string& access_token, const string& refresh_token,
		int expires_in, const string& region) const {
	string access = crypto->sealToken(access_token);
	string refresh = refresh_token.empty() ? "" : crypto->sealToken(refresh_token);
	if (access.empty() || (!refresh_token.empty() && refresh.empty())) {
		cerr << "not saving " << service << " tokens for user " << user_id << ": SHAREDLIST_TOKEN_KEY isn't configured" << endl;
		return 1;
	}
	DbValue refresh_v = refresh.empty() ? DbValue(nullptr) : DbValue(refresh);
	DbValue expires_v = expires_in > 0 ? DbValue(static_cast<int64_t>(std::time(nullptr)) + expires_in) : DbValue(nullptr);
	DbValue region_v = region.empty() ? DbValue(nullptr) : DbValue(region);
	const string sql =
		"insert into service_links (user_id, service, access_token, refresh_token, expires_at, region) values (?, ?, ?, ?, ?, ?)"
		" on conflict(user_id, service) do update set access_token = excluded.access_token,"
		" refresh_token = coalesce(excluded.refresh_token, service_links.refresh_token),"
		" expires_at = excluded.expires_at, region = coalesce(excluded.region, service_links.region),"
		" updated_at = current_timestamp";
	if (db->prepareStatement(sql, {user_id, service, access, refresh_v, expires_v, region_v}) == 1) return 1;
	claimDefault(db, user_id, service);
	return 0;
}

int User::saveProfile(int user_id, const string& service, const AccountProfile& p) const {
	const string sql = "update service_links set external_id = ?, display_name = ?, image_url = ?, product = ?,"
		" region = coalesce(nullif(?, ''), region), updated_at = current_timestamp where user_id = ? and service = ?";
	return db->prepareStatement(sql, {p.id, p.display_name, p.image_url, p.product, p.region, user_id, service});
}

int User::consumeOauthStates(int user_id) const {
	return db->prepareStatement("update spotify_state set valid = 0 where user_id = ?", {user_id});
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

UserAuth User::auth(int user_id, MusicService& service) const {
	UserAuth out;
	auto l = link(user_id, service.name());
	if (!l || l->access_token.empty()) return out;
	out.region = l->region;
	bool legacy_access = false, legacy_refresh = false;
	auto access = crypto->openToken(l->access_token, &legacy_access);
	auto refresh = crypto->openToken(l->refresh_token, &legacy_refresh);
	if (!access || !refresh) {
		cerr << "can't decrypt " << service.name() << " tokens for user " << user_id << " (SHAREDLIST_TOKEN_KEY changed?)" << endl;
		return out;
	}
	long long now = static_cast<long long>(std::time(nullptr));
	bool expires = l->expires_at > 0;
	if (!expires || l->expires_at - now > 60) {
		// tokens saved before encryption existed: seal them now that we've read them
		if ((legacy_access || legacy_refresh) && crypto->tokenKeyConfigured()) {
			saveLink(user_id, service.name(), *access, *refresh, expires ? static_cast<int>(l->expires_at - now) : 0);
		}
		out.token = *access;
		return out;
	}
	if (refresh->empty()) return out; // expired and nothing to refresh with: re-link
	auto grant = service.refresh(*refresh);
	if (!grant) return out;
	// services only sometimes rotate the refresh token; keep the old one otherwise
	string new_refresh = grant->refresh_token.empty() ? *refresh : grant->refresh_token;
	if (saveLink(user_id, service.name(), grant->access_token, new_refresh, grant->expires_in) == 1) return out;
	out.token = grant->access_token;
	return out;
}
