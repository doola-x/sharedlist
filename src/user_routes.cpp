#include <iostream>
#include <cstdlib>
#include <stdexcept>
#include "include/user_routes.hpp"
#include "data_types.hpp"

using namespace std;

static const string SPOTIFY_REDIRECT = "https://sharedlist.us/api/sso_callback";
static const string SPOTIFY_SCOPE = "playlist-modify-private playlist-read-private user-read-currently-playing streaming"
	" user-read-playback-state user-modify-playback-state";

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
		if (!middleware.apple->configured()) { res["error"] = "apple music isn't set up on this server"; return crow::response(503, res); }
		auto storefront = middleware.apple->verifyUserToken(mut);
		if (!storefront) { res["error"] = "apple music didn't accept that sign-in, try again"; return crow::response(400, res); }
		// music user tokens don't expire on a schedule we know or refresh: no expiry, no refresh token
		if (ctx.user_->saveLink(ctx.user_id, "apple", mut, "", 0, *storefront) != 0) {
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

		if (!middleware.spotify->configured()) {
			res["status"] = "spotify isn't set up on this server";
			return crow::response(503, res);
		}
		string state = middleware.crypto->generateSalt(16);
		if (ctx.user_->recordState(ctx.user_id, state) != 0) {
			res["status"] = "failure";
			return crow::response(400, res);
		}
		crow::response redirect;
		redirect.code = 302;
		redirect.add_header("Location", middleware.spotify->authorizeUrl(SPOTIFY_REDIRECT, state, SPOTIFY_SCOPE));
		return redirect;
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

		auto grant = middleware.spotify->exchangeCode(code, SPOTIFY_REDIRECT);
		if (!grant) {
			res["status"] = "failure";
			return crow::response(502, res);
		}
		if (ctx.user_->saveLink(state_obj.user_id, "spotify", grant->access_token, grant->refresh_token, grant->expires_in) != 0) {
			res["status"] = "failure";
			return crow::response(400, res);
		}
		ctx.user_->consumeOauthStates(state_obj.user_id);

		// best effort: cache who this spotify account is (display name, avatar, premium?)
		if (auto profile = middleware.spotify->profile(grant->access_token)) {
			ctx.user_->saveProfile(state_obj.user_id, "spotify", *profile);
		}

		crow::response redirect;
		redirect.code = 302;
		redirect.add_header("Location", "/app.html#/playlists");
		return redirect;
	});

	// your playlists from every linked service, in one shape
	// GET -> {"items": [{service, id, name, description, image_url, image_width, image_height, owner, track_count}]}
	CROW_ROUTE(app, "/playlists").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		const auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["status"] = "not signed in";
			return crow::response(401, res);
		}
		vector<crow::json::wvalue> items;
		bool any_linked = false;
		for (MusicService* service : middleware.services->all()) {
			UserAuth auth = ctx.user_->auth(ctx.user_id, *service);
			if (!auth) continue;
			any_linked = true;
			auto found = service->playlists(auth);
			auto link = ctx.user_->link(ctx.user_id, service->name());
			string account_id = link ? link->external_id : "";
			size_t shown = 0;
			for (auto& p : found) {
				if (!pickable(p, account_id)) continue;
				shown++;
				crow::json::wvalue j;
				j["service"] = p.service;
				j["id"] = p.id;
				j["name"] = p.name;
				j["description"] = p.description;
				j["image_url"] = p.image_url;
				j["image_width"] = p.image_width;
				j["image_height"] = p.image_height;
				j["owner"] = p.owner;
				j["track_count"] = p.track_count;
				items.push_back(std::move(j));
			}
			cerr << "playlists: user " << ctx.user_id << " " << service->name() << " -> " << shown << " of " << found.size()
				<< (account_id.empty() ? " (no account id stored: re-link to see owned playlists)" : "") << endl;
		}
		if (!any_linked) {
			res["status"] = "no linked music service";
			return crow::response(401, res);
		}
		res["status"] = "success";
		res["items"] = crow::json::wvalue(std::move(items));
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

		string access_token = ctx.user_->auth(ctx.user_id, *middleware.spotify).token;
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
