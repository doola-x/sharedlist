#include <iostream>
#include <cstdlib>
#include <stdexcept>
#include "include/user_routes.hpp"
#include "data_types.hpp"

using namespace std;

// SPOTIFY_API_BASE overrides the endpoint (tests point it at a fake upstream)
static const string SPOTIFY_API = getenv("SPOTIFY_API_BASE") ? getenv("SPOTIFY_API_BASE") : "https://api.spotify.com/v1/";
static const string SPOTIFY_ACCOUNTS = getenv("SPOTIFY_ACCOUNTS_BASE") ? getenv("SPOTIFY_ACCOUNTS_BASE") : "https://accounts.spotify.com/";

void registerUserRoutes(crow::App<ScopedRequest>& app) {
	auto& middleware = app.get_middleware<ScopedRequest>();
	CROW_ROUTE(app, "/signup").methods("POST"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		auto body = crow::json::load(req.body);
        auto& ctx = app.get_context<ScopedRequest>(req);

		string username = body["username"].s();
		string password = body["password"].s();

		if (username.empty() || password.empty()) {
			res["status"] = "error";
			res["msg"] = "the username or password was empty.";
			return crow::response(400, res);
		}
        
        try {
            PassComponents pc = middleware.crypto->hashPassword(password);
            int result = ctx.user_->signupUser(username, pc.hashword, pc.salt);
            if (result != 0) {
                res["msg"] = "could not create that user (the username may be taken).";
                return crow::response(400, res);
            }
        }
        catch (std::runtime_error ex) {
            res["msg"] = ex.what();
            return crow::response(400, res);
        }
		res["status"] = "success";
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/signin").methods("POST"_method)
	([&app](const crow::request& req) {
		crow::json::wvalue res;
		const auto& body = crow::json::load(req.body);
        auto& ctx = app.get_context<ScopedRequest>(req); 

		string username = body["username"].s();
		string password = body["password"].s();
		if (username.empty() || password.empty()) {
			res["status"] = "error";
			res["msg"] = "the username or password was empty.";
			return crow::response(400, res);
		}

		UserModel user;
		try {
			if (ctx.user_->loginUser(username, password) == -1) {
				res["status"] = "failed to login user";
				return crow::response(400, res);
			}
			user = ctx.user_->getUser(username);
		} catch (const std::exception&) {
			res["status"] = "failed to login user";
			return crow::response(400, res);
		}

		string token = ctx.session_->createSession(user.id);
		if (token == "") {
			res["status"] = "failure";
			return crow::response(500, res);
		}

		string cookieHeader = "session_token=" + token +
			"; Path=/" +
			"; Max-Age=" + to_string(SessionManager::SESSION_TTL_SECONDS) +
			"; HttpOnly" +
			"; Secure" +
			"; SameSite=Lax";
		res["status"] = "success";
		crow::response response(200, res);
		response.add_header("Set-Cookie", cookieHeader);
		return response;
	});

	CROW_ROUTE(app, "/me").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["status"] = "not signed in";
			return crow::response(401, res);
		}
		UserModel user = ctx.user_->getUserById(ctx.user_id);
		res["status"] = "success";
		res["id"] = user.id;
		res["username"] = user.username;
		// which music services are linked, and which one search / playback default to
		bool spotify_linked = false;
		for (const char* s : {"spotify", "apple"}) res["services"][s]["linked"] = false;
		for (auto& l : ctx.user_->links(ctx.user_id)) {
			auto& svc = res["services"][l.service];
			svc["linked"] = true;
			svc["display_name"] = l.display_name;
			svc["region"] = l.region;
			svc["linked_at"] = l.linked_at;
			if (l.service == "spotify") spotify_linked = !l.refresh_token.empty();
		}
		res["services"]["apple"]["available"] = middleware.apple->configured(); // can this server link it?
		res["default_service"] = ctx.user_->defaultService(ctx.user_id);
		res["spotify_linked"] = spotify_linked;
		crow::response response(200, res);
		response.add_header("Cache-Control", "no-store");
		return response;
	});

	// PUT {"default_service": "spotify" | "apple"}: must be a linked service
	CROW_ROUTE(app, "/settings").methods("PUT"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) { res["error"] = "not signed in"; return crow::response(401, res); }
		auto body = crow::json::load(req.body);
		string service = body ? jsonString(body, "default_service") : "";
		if (service != "spotify" && service != "apple") { res["error"] = "default_service must be spotify or apple"; return crow::response(400, res); }
		if (ctx.user_->setDefaultService(ctx.user_id, service) != 0) { res["error"] = "link " + service + " first"; return crow::response(409, res); }
		res["default_service"] = service;
		return crow::response(200, res);
	});

	// unlink spotify or apple music: forgets the stored tokens
	CROW_ROUTE(app, "/services/<string>").methods("DELETE"_method)
	([&](const crow::request& req, const string& service) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) { res["error"] = "not signed in"; return crow::response(401, res); }
		if (service != "spotify" && service != "apple") { res["error"] = "unknown service"; return crow::response(404, res); }
		if (ctx.user_->unlink(ctx.user_id, service) != 0) { res["error"] = "could not unlink"; return crow::response(500, res); }
		res["status"] = "success";
		res["default_service"] = ctx.user_->defaultService(ctx.user_id);
		return crow::response(200, res);
	});

	// a short-lived developer token for MusicKit JS (limited to SHAREDLIST_ORIGIN when set)
	CROW_ROUTE(app, "/apple/developer_token").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) { res["error"] = "not signed in"; return crow::response(401, res); }
		auto t = middleware.apple->browserToken();
		if (t.token.empty()) { res["error"] = "apple music isn't set up on this server"; return crow::response(503, res); }
		res["token"] = t.token;
		res["expires_at"] = t.expires_at;
		crow::response response(200, res);
		response.add_header("Cache-Control", "no-store");
		return response;
	});

	// POST {"music_user_token"} from MusicKit's authorize(). apple confirms it (and tells us the
	// user's storefront) before it's stored, sealed like every other token.
	CROW_ROUTE(app, "/apple/link").methods("POST"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) { res["error"] = "not signed in"; return crow::response(401, res); }
		auto body = crow::json::load(req.body);
		string mut = body ? jsonString(body, "music_user_token") : "";
		// it goes into a request header: refuse anything that could break out of one
		if (mut.empty() || mut.size() > 4096 || mut.find_first_of("\r\n") != string::npos) {
			res["error"] = "missing or malformed music_user_token";
			return crow::response(400, res);
		}
		string dev_token = middleware.apple->developerToken();
		if (dev_token.empty()) { res["error"] = "apple music isn't set up on this server"; return crow::response(503, res); }
		string reply = middleware.http->request(AppleMusic::storefrontUrl(), "GET", "", "", "", dev_token,
			{"Music-User-Token: " + mut});
		auto storefront = AppleMusic::parseStorefront(reply);
		if (!storefront) { res["error"] = "apple music didn't accept that sign-in, try again"; return crow::response(400, res); }
		if (ctx.user_->linkApple(ctx.user_id, mut, *storefront) != 0) {
			res["error"] = "the server can't store the link right now";
			return crow::response(500, res);
		}
		res["status"] = "success";
		res["storefront"] = *storefront;
		res["default_service"] = ctx.user_->defaultService(ctx.user_id);
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/signout").methods("POST"_method)
	([&app](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		ctx.session_->deleteSession(ctx.session_token);
		res["status"] = "success";
		crow::response response(200, res);
		response.add_header("Set-Cookie", "session_token=; Path=/; Max-Age=0; HttpOnly; Secure; SameSite=Lax");
		return response;
	});

	CROW_ROUTE(app, "/spotify_signin").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
        auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["status"] = "not signed in";
			return crow::response(401, res);
		}

		const char* client_id = getenv("SPOTIFY_CLIENT_ID");
		const char* client_secret = getenv("SPOTIFY_CLIENT_SECRET");
		if (client_id && client_secret) {
			string url = "https://sharedlist.us/api/sso_callback";
			string state = middleware.crypto->generateSalt(16);
			if (ctx.user_->recordState(ctx.user_id, state) != 0) {
				res["status"] = "failure";
				return crow::response(400, res);
			}
			string scope = "playlist-modify-private playlist-read-private user-read-currently-playing streaming user-read-playback-state user-modify-playback-state";
			string req_url = "https://accounts.spotify.com/authorize?";
			req_url += "response_type=code&client_id=" + string(client_id) + "&scope=" + scope + "&redirect_uri=" + url + "&state=" + state;
			crow::response redirect;
			redirect.code = 302;
			redirect.add_header("Location", req_url);
			return redirect;
		} else {
			cerr << "Environment variables not set" << endl;
		}
		return crow::response(400, res);
	});

	CROW_ROUTE(app, "/sso_callback").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const string& state = req.url_params.get("state") ? req.url_params.get("state") : "!error!";
		const string& code = req.url_params.get("code") ? req.url_params.get("code") : "!error!";
        const auto& ctx = app.get_context<ScopedRequest>(req); 

		SpotifyStateModel state_obj = ctx.user_->fetchState(state);
		if (state_obj.state.empty() || state != state_obj.state) {
			res["status"] = "failure";
			return crow::response(400, res);
		}

		string url = "https://sharedlist.us/api/sso_callback";
		const char* client_id = getenv("SPOTIFY_CLIENT_ID");
		const char* client_secret = getenv("SPOTIFY_CLIENT_SECRET");
		string post_data = "code=" + code + "&redirect_uri=" + url + "&grant_type=authorization_code";
		string response = middleware.http->request(SPOTIFY_ACCOUNTS + "api/token", "POST", post_data, client_id, client_secret);
		crow::json::rvalue token = crow::json::load(response);

		if (!token || !token.has("access_token") || !token.has("refresh_token") || !token.has("expires_in")) {
			res["status"] = "failure";
			return crow::response(502, res);
		}

		int updated = ctx.user_->saveSpotifyTokens(state_obj.user_id, token["access_token"].s(), token["refresh_token"].s(), static_cast<int>(token["expires_in"].i()));
		if (updated == 1) {
			res["status"] = "failure";
			return crow::response(400, res);
		}

		// best effort: cache who this spotify account is (display name, avatar, premium?)
		string me = middleware.http->request(SPOTIFY_API + "me", "GET", "", "", "", token["access_token"].s());
		crow::json::rvalue profile = crow::json::load(me);
		if (profile && profile.has("id")) {
			ctx.user_->saveSpotifyProfile(state_obj.user_id, profile);
		}

		crow::response redirect;
		redirect.code = 302;
		redirect.add_header("Location", "/app.html#/playlists");
		return redirect;
	});

	CROW_ROUTE(app, "/spotify_playlists").methods("POST"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
        const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["status"] = "not signed in";
			return crow::response(401, res);
		}

		string access_token = ctx.user_->getValidAccessToken(ctx.user_id, *middleware.http);
		if (access_token.empty()) {
			res["status"] = "failure";
			return crow::response(401, res);
		}
		string response = middleware.http->request(SPOTIFY_API + "me/playlists?limit=12", "GET", "", "", "", access_token);

		bool done = false;
		auto playlists = crow::json::load(response);
		crow::json::rvalue next = playlists["next"];
		crow::json::rvalue items = playlists["items"];
		auto items_vec = items.lo();
		done = next.t() == crow::json::type::Null;

		while (!done) {
			response = middleware.http->request(next.s(), "GET", "", "", "", access_token);
			playlists = crow::json::load(response);
			if (auto val = playlists["next"]; val.t() == crow::json::type::Null) {
				done = true;
			} else {
				next = playlists["next"];
			}
			crow::json::rvalue items_new = playlists["items"];
			for (auto item : items_new.lo()) {
				items_vec.push_back(item);
			}
		}

		res["status"] = "success";
		res["items"] = items_vec;
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/spotify_token").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["status"] = "not signed in";
			return crow::response(401, res);
		}

		string access_token = ctx.user_->getValidAccessToken(ctx.user_id, *middleware.http);
		if (access_token.empty()) {
			res["status"] = "spotify_reauth_required";
			return crow::response(401, res);
		}
		res["status"] = "success";
		res["access_token"] = access_token;
		crow::response response(200, res);
		response.add_header("Cache-Control", "no-store");
		return response;
	});
}
