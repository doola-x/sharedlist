#include <iostream>
#include <thread>
#include <chrono>
#include <cstring>
#include "include/sharedlist_routes.hpp"
#include "data_types.hpp"

using namespace std;

static constexpr int64_t INVITE_TTL_SECONDS = 7 * 24 * 3600;

static int64_t nowSeconds() {
	return chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
}

static crow::response errorResponse(int code, const string& msg) {
	crow::json::wvalue err;
	err["error"] = msg;
	return crow::response(code, err);
}

// parses a positive int query param, -1 if missing or malformed
static int intParam(const crow::request& req, const char* name) {
	const char* raw = req.url_params.get(name);
	if (!raw) return -1;
	try {
		size_t used = 0;
		int v = stoi(raw, &used);
		return used == strlen(raw) && v >= 0 ? v : -1;
	} catch (...) {
		return -1;
	}
}

void registerSharedlistRoutes(crow::App<ScopedRequest>& app) {

	CROW_ROUTE(app, "/sharedlist").methods("GET"_method)
	([&](const crow::request& req) {
		if (!req.url_params.get("sharedlist_id") || !req.url_params.get("offset") || !req.url_params.get("limit")) {
			crow::json::wvalue err;
			err["error"] = "missing params";
			return crow::response(400, err);
		}
        
        auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			crow::json::wvalue err;
			err["error"] = "not signed in";
			return crow::response(401, err);
		}

		int sharedlist_id = stoi(req.url_params.get("sharedlist_id"));
		if (!ctx.sharedlist_->isMember(sharedlist_id, ctx.user_id)) {
			crow::json::wvalue err;
			err["error"] = "forbidden";
			return crow::response(403, err);
		}
		int offset = stoi(req.url_params.get("offset"));
		int limit = stoi(req.url_params.get("limit"));

		auto tracks = ctx.sharedlist_->getSharedlistTracks(sharedlist_id, offset, limit);

		crow::json::wvalue res;
		vector<crow::json::wvalue> items;
		for (auto& t : tracks) {
			crow::json::wvalue item;
			item["name"] = t.name;
			item["artists"] = t.artists;
			item["album"] = t.album;
			item["spotify_id"] = t.spotify_id;
			item["duration_ms"] = t.duration_ms;
			item["image_url"] = t.image_url;
			item["explicit"] = t.explicit_;
			items.push_back(std::move(item));
		}
		res["has_next"] = items.size() == limit + 1 ? true : false;
		res["items"]  = crow::json::wvalue(std::move(items));
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/sharedlist_info").methods("GET"_method)
	([&](const crow::request& req) {
		crow::json::wvalue res;
		if (!req.url_params.get("sharedlist_id")) {
			res["error"] = "missing params";
			return crow::response(400, res);
		}

		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			res["error"] = "not signed in";
			return crow::response(401, res);
		}

		int sharedlist_id = stoi(req.url_params.get("sharedlist_id"));
		if (!ctx.sharedlist_->isMember(sharedlist_id, ctx.user_id)) {
			res["error"] = "forbidden";
			return crow::response(403, res);
		}

		SharedlistInfoModel info;
		if (!ctx.sharedlist_->getSharedlistInfo(sharedlist_id, info)) {
			res["error"] = "not found";
			return crow::response(404, res);
		}

		// sharedlists created before metadata caching: backfill from the origin once
		if (info.name.empty() && info.origin_type == "spotify") {
			string access_token = ctx.user_->getValidAccessToken(ctx.user_id, *app.get_middleware<ScopedRequest>().http);
			SharedlistMetaModel meta;
			if (!access_token.empty()
				&& ctx.sharedlist_->fetchSpotifyPlaylistMeta(access_token, info.origin_id, meta)
				&& ctx.sharedlist_->saveSharedlistMeta(sharedlist_id, meta) == 0) {
				ctx.sharedlist_->getSharedlistInfo(sharedlist_id, info);
			}
		}

		res["owner"] = info.owner;
		res["track_count"] = info.track_count;
		res["total_ms"] = info.total_ms;
		res["created_at"] = info.created_at;
		res["origin_type"] = info.origin_type;
		res["name"] = info.name;
		res["description"] = info.description;
		res["image_url"] = info.image_url;
		res["origin_owner"] = info.origin_owner;
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/sharedlist").methods("POST"_method)
	([&](const crow::request& req) {
		auto body = crow::json::load(req.body);
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) {
			crow::json::wvalue err;
			err["status"] = "not signed in";
			return crow::response(401, err);
		}
		string origin_type = body["origin_type"].s();
		string origin_id = body["origin_id"].s();
		crow::json::wvalue res;

		UserModel fetched_user = ctx.user_->getUserById(ctx.user_id);

		int sharedlist_id = ctx.sharedlist_->createSharedlist(fetched_user.id, origin_type, origin_id);
		if (sharedlist_id == -1) {
			res["status"] = "failure";
			return crow::response(400, res);
		}

		string access_token = ctx.user_->getValidAccessToken(fetched_user.id, *app.get_middleware<ScopedRequest>().http);
		if (access_token.empty()) {
			res["status"] = "failure";
			return crow::response(401, res);
		}
		auto tracks = ctx.sharedlist_->fetchSpotifyTracks(access_token, origin_id);
		if (ctx.sharedlist_->addSharedlistTracks(tracks) == -1) {
            res["status"] = "failure";
			return crow::response(400, res);

		}
		ctx.sharedlist_->syncSharedlistTracks(tracks, sharedlist_id);

		// best effort: cache name / cover / owner now so page loads never need the origin
		SharedlistMetaModel meta;
		if (ctx.sharedlist_->fetchSpotifyPlaylistMeta(access_token, origin_id, meta)) {
			ctx.sharedlist_->saveSharedlistMeta(sharedlist_id, meta);
		}

		res["status"] = "success";
		res["sharedlist_id"] = sharedlist_id;
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/sharedlists").methods("GET"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		vector<crow::json::wvalue> items;
		for (auto& s : ctx.sharedlist_->getMemberSharedlists(ctx.user_id)) {
			crow::json::wvalue item;
			item["id"] = s.id;
			item["name"] = s.name;
			item["image_url"] = s.image_url;
			item["role"] = s.role;
			item["owner"] = s.owner;
			item["track_count"] = s.track_count;
			items.push_back(std::move(item));
		}
		crow::json::wvalue res;
		res["items"] = crow::json::wvalue(std::move(items));
		return crow::response(200, res);
	});

	// owner creates a multi-use invite link that expires after INVITE_TTL_SECONDS
	CROW_ROUTE(app, "/sharedlist_invite").methods("POST"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		auto body = crow::json::load(req.body);
		if (!body || !body.has("sharedlist_id") || body["sharedlist_id"].t() != crow::json::type::Number) {
			return errorResponse(400, "missing params");
		}
		int sharedlist_id = static_cast<int>(body["sharedlist_id"].i());
		if (!ctx.sharedlist_->isOwner(sharedlist_id, ctx.user_id)) return errorResponse(403, "forbidden");

		string token = app.get_middleware<ScopedRequest>().crypto->generateSalt(16);
		if (token == "!err!") return errorResponse(500, "could not create invite");
		int64_t expires_at = nowSeconds() + INVITE_TTL_SECONDS;
		if (ctx.sharedlist_->createInvite(sharedlist_id, ctx.user_id, token, expires_at) != 0) {
			return errorResponse(500, "could not create invite");
		}

		crow::json::wvalue res;
		res["token"] = token;
		res["expires_at"] = expires_at;
		return crow::response(200, res);
	});

	// owner revokes every outstanding invite for a sharedlist
	CROW_ROUTE(app, "/sharedlist_invite").methods("DELETE"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		int sharedlist_id = intParam(req, "sharedlist_id");
		if (sharedlist_id < 0) return errorResponse(400, "missing params");
		if (!ctx.sharedlist_->isOwner(sharedlist_id, ctx.user_id)) return errorResponse(403, "forbidden");
		if (ctx.sharedlist_->revokeInvites(sharedlist_id) != 0) return errorResponse(500, "could not revoke invites");

		crow::json::wvalue res;
		res["status"] = "success";
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/sharedlist_join").methods("POST"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		auto body = crow::json::load(req.body);
		string token = body ? jsonString(body, "token") : "";
		if (token.empty()) return errorResponse(400, "missing params");

		int sharedlist_id = ctx.sharedlist_->joinByInvite(token, ctx.user_id, nowSeconds());
		if (sharedlist_id < 0) return errorResponse(404, "invite is invalid or expired");

		crow::json::wvalue res;
		res["sharedlist_id"] = sharedlist_id;
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/sharedlist_members").methods("GET"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		int sharedlist_id = intParam(req, "sharedlist_id");
		if (sharedlist_id < 0) return errorResponse(400, "missing params");
		if (!ctx.sharedlist_->isMember(sharedlist_id, ctx.user_id)) return errorResponse(403, "forbidden");

		vector<crow::json::wvalue> items;
		for (auto& m : ctx.sharedlist_->getMembers(sharedlist_id)) {
			crow::json::wvalue item;
			item["user_id"] = m.user_id;
			item["name"] = m.name;
			item["image_url"] = m.image_url;
			item["role"] = m.role;
			item["joined_at"] = m.joined_at;
			items.push_back(std::move(item));
		}
		crow::json::wvalue res;
		res["items"] = crow::json::wvalue(std::move(items));
		return crow::response(200, res);
	});

	// owner removes a member, or a member leaves (user_id = themselves). the owner can't be removed.
	CROW_ROUTE(app, "/sharedlist_members").methods("DELETE"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		int sharedlist_id = intParam(req, "sharedlist_id");
		int user_id = intParam(req, "user_id");
		if (sharedlist_id < 0 || user_id < 0) return errorResponse(400, "missing params");

		bool is_owner = ctx.sharedlist_->isOwner(sharedlist_id, ctx.user_id);
		if (!is_owner && user_id != ctx.user_id) return errorResponse(403, "forbidden");
		if (!ctx.sharedlist_->isMember(sharedlist_id, user_id)) return errorResponse(404, "not a member");
		if (ctx.sharedlist_->isOwner(sharedlist_id, user_id)) return errorResponse(400, "the owner can't be removed");
		if (ctx.sharedlist_->removeMember(sharedlist_id, user_id) != 0) return errorResponse(500, "could not remove member");

		crow::json::wvalue res;
		res["status"] = "success";
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/test").methods("GET"_method)
	([](const crow::request& req) {
		crow::json::wvalue ret;
		return crow::response(200, ret);
	});
}
