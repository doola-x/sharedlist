#include <iostream>
#include <thread>
#include <chrono>
#include <algorithm>
#include "include/sharedlist_routes.hpp"
#include "data_types.hpp"

using namespace std;

static constexpr int64_t INVITE_TTL_SECONDS = 7 * 24 * 3600;

static int64_t nowSeconds() {
	return chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
}

static crow::json::wvalue memberJson(const MemberModel& m) {
	crow::json::wvalue j;
	j["user_id"] = m.user_id;
	j["username"] = m.username;
	j["name"] = m.name;
	j["image_url"] = m.image_url;
	j["role"] = m.role;
	j["added_at"] = m.added_at;
	return j;
}

static crow::response applyResponse(const Sharedlist::ApplyResult& r) {
	crow::json::wvalue res;
	if (!r.ok) {
		res["error"] = r.error;
		return crow::response(r.http, res);
	}
	vector<crow::json::wvalue> results;
	for (auto& a : r.results) {
		crow::json::wvalue item;
		item["id"] = a.id;
		item["kind"] = kindName(a.kind);
		item["status"] = a.status;
		item["reason"] = a.reason;
		results.push_back(std::move(item));
	}
	res["status"] = "success";
	res["batch_id"] = r.batch_id;
	res["results"] = crow::json::wvalue(std::move(results));
	return crow::response(200, res);
}

static crow::response errorResponse(int code, const string& msg) {
	crow::json::wvalue err;
	err["error"] = msg;
	return crow::response(code, err);
}

// activity rows -> one item per batch: who, when, which list, approved by whom, and its actions
static vector<crow::json::wvalue> activityBatches(ScopedRequest::context& ctx, const vector<ActivityModel>& rows) {
	vector<crow::json::wvalue> batches;
	vector<crow::json::wvalue> actions;
	long long current = -1;
	crow::json::wvalue batch;
	auto flush = [&]() {
		if (current < 0) return;
		batch["actions"] = crow::json::wvalue(std::move(actions));
		batches.push_back(std::move(batch));
		actions.clear(); // moved-from: clear() makes it a valid empty vector again
		batch = crow::json::wvalue();
	};
	for (auto& row : rows) {
		if (row.batch_id != current) {
			flush();
			current = row.batch_id;
			batch["batch_id"] = row.batch_id;
			batch["actor_id"] = row.actor_id;
			batch["actor"] = row.actor;
			batch["created_at"] = row.created_at;
			batch["approved_by"] = row.approved_by;
			batch["sharedlist_id"] = row.sharedlist_id;
			batch["sharedlist_name"] = row.sharedlist_name;
		}
		auto a = Action::fromRecord(row.kind, row.payload);
		if (!a) continue;
		crow::json::wvalue j = crow::json::load(a->toJson());
		j["kind"] = row.kind;
		if (!a->track_id.empty()) {
			if (auto t = ctx.sharedlist_->getTrack(a->track_id)) {
				j["track"]["name"] = t->name;
				j["track"]["artists"] = t->artists;
				j["track"]["album"] = t->album;
				j["track"]["image_url"] = t->image_url;
			}
		}
		actions.push_back(std::move(j));
	}
	flush();
	return batches;
}

void registerSharedlistRoutes(crow::App<ScopedRequest>& app) {

	// GET  ?since=<action id>&limit=  -> the log, oldest first
	// POST {"actions":[{"kind":"add_track","track_id":"..","position":0}, ...]}
	//   owner  -> applied now as one batch (200)
	//   editor -> content-only batches become a pending suggestion for an owner (202)
	CROW_ROUTE(app, "/sharedlist/<int>/actions").methods("GET"_method, "POST"_method)
	([&](const crow::request& req, int sharedlist_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		if (req.method == "GET"_method) {
			if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");
			long long since = req.url_params.get("since") ? stoll(req.url_params.get("since")) : 0;
			int limit = req.url_params.get("limit") ? stoi(req.url_params.get("limit")) : 100;
			limit = max(1, min(limit, 500));

			vector<crow::json::wvalue> items;
			for (auto& r : ctx.sharedlist_->history(sharedlist_id, since, limit)) {
				crow::json::wvalue item;
				item["id"] = r.id;
				item["batch_id"] = r.batch_id;
				item["actor"] = r.actor;
				item["kind"] = r.kind;
				item["payload"] = crow::json::wvalue(crow::json::load(r.payload));
				item["status"] = r.status;
				item["reason"] = r.reason;
				item["created_at"] = r.created_at;
				items.push_back(std::move(item));
			}
			crow::json::wvalue res;
			res["items"] = crow::json::wvalue(std::move(items));
			return crow::response(200, res);
		}

		auto body = crow::json::load(req.body);
		if (!body || !body.has("actions") || body["actions"].t() != crow::json::type::List) {
			return errorResponse(400, "expected {\"actions\": [...]}");
		}
		vector<Action> actions;
		for (auto& entry : body["actions"]) {
			auto a = Action::fromKindAndJson(jsonString(entry, "kind"), entry);
			if (!a) return errorResponse(400, "bad action: " + jsonString(entry, "kind"));
			actions.push_back(std::move(*a));
		}

		string role = ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id);
		bool suggestible = !actions.empty() && role != "owner"
			&& all_of(actions.begin(), actions.end(), [&](const Action& a) { return canSuggest(role, a); });
		if (suggestible) {
			long long id = ctx.sharedlist_->suggest(sharedlist_id, ctx.user_id, actions);
			if (id < 0) return errorResponse(500, "could not save suggestion");
			crow::json::wvalue res;
			res["status"] = "pending";
			res["suggestion_id"] = id;
			return crow::response(202, res);
		}
		return applyResponse(ctx.sharedlist_->apply(sharedlist_id, ctx.user_id, std::move(actions)));
	});

	// recent content changes made by people (sync excluded), newest first, grouped by batch.
	// GET ?limit=<actions> (default 60, max 200)
	CROW_ROUTE(app, "/sharedlist/<int>/activity").methods("GET"_method)
	([&](const crow::request& req, int sharedlist_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");

		int limit = 60;
		if (auto raw = req.url_params.get("limit")) {
			try { limit = max(1, min(stoi(raw), 200)); } catch (...) {}
		}

		vector<crow::json::wvalue> batches = activityBatches(ctx, ctx.sharedlist_->activity(sharedlist_id, limit));
		crow::json::wvalue res;
		res["items"] = crow::json::wvalue(std::move(batches));
		return crow::response(200, res);
	});

	// the home page feed: recent changes people made across all of the user's sharedlists
	CROW_ROUTE(app, "/activity").methods("GET"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		int limit = 40;
		if (auto raw = req.url_params.get("limit")) {
			try { limit = max(1, min(stoi(raw), 200)); } catch (...) {}
		}
		crow::json::wvalue res;
		res["items"] = crow::json::wvalue(activityBatches(ctx, ctx.sharedlist_->activityForUser(ctx.user_id, limit)));
		return crow::response(200, res);
	});

	// GET ?status=pending (default) | approved | rejected | withdrawn | all
	CROW_ROUTE(app, "/sharedlist/<int>/suggestions").methods("GET"_method)
	([&](const crow::request& req, int sharedlist_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");

		string status = req.url_params.get("status") ? req.url_params.get("status") : "pending";
		if (status == "all") status = "";
		vector<crow::json::wvalue> items;
		for (auto& s : ctx.sharedlist_->listSuggestions(sharedlist_id, status, 100)) {
			crow::json::wvalue item;
			item["id"] = s.id;
			item["author_id"] = s.author_id;
			item["author"] = s.author;
			item["status"] = s.status;
			item["note"] = s.note;
			item["created_at"] = s.created_at;
			item["decided_by"] = s.decided_by;
			item["decided_at"] = s.decided_at;
			item["batch_id"] = s.batch_id;
			vector<crow::json::wvalue> actions;
			for (auto& a : Sharedlist::suggestionActions(s.actions)) {
				crow::json::wvalue j = crow::json::load(a.toJson());
				j["kind"] = kindName(a.kind);
				if (!a.track_id.empty()) {
					if (auto t = ctx.sharedlist_->getTrack(a.track_id)) {
						j["track"]["name"] = t->name;
						j["track"]["artists"] = t->artists;
						j["track"]["album"] = t->album;
						j["track"]["image_url"] = t->image_url;
					}
				}
				actions.push_back(std::move(j));
			}
			item["actions"] = crow::json::wvalue(std::move(actions));
			items.push_back(std::move(item));
		}
		crow::json::wvalue res;
		res["items"] = crow::json::wvalue(std::move(items));
		return crow::response(200, res);
	});

	// POST {"decision": "approve" | "reject" | "withdraw", "note": optional}
	// approve/reject: owner. withdraw: the author. approve applies the batch credited to the author.
	CROW_ROUTE(app, "/sharedlist/<int>/suggestions/<int>").methods("POST"_method)
	([&](const crow::request& req, int sharedlist_id, int suggestion_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");

		auto body = crow::json::load(req.body);
		string decision = body ? jsonString(body, "decision") : "";
		string note = body ? jsonString(body, "note") : "";
		auto r = ctx.sharedlist_->decideSuggestion(sharedlist_id, suggestion_id, ctx.user_id, decision, note);
		if (!r.ok) return errorResponse(r.http, r.error);
		if (decision == "approve") return applyResponse(r.applied);
		crow::json::wvalue res;
		res["status"] = "success";
		return crow::response(200, res);
	});

	static auto matchJson = [](const CatalogTrack& song, const string& method, double score) {
		crow::json::wvalue j;
		j["service"] = song.service;
		j["id"] = song.id;
		j["name"] = song.name;
		j["artists"] = song.artistNames();
		j["album"] = song.album;
		j["url"] = song.url;
		j["image_url"] = song.image_url;
		j["method"] = method;
		j["score"] = score;
		return j;
	};

	// apple music options for one stored track, best first, for the add panel to choose from.
	// looked up when a track is being added rather than for every search result (matching costs
	// round trips). POST {"track_key"} -> {"matches": [{service, id, name, artists, album, url,
	// image_url, method, score}]} with method "saved" (a version someone already confirmed),
	// "isrc" (same recording) or "fuzzy" (closest by title/artist/duration). a same-recording
	// best match is stored right away; anything else waits for a person to confirm it.
	CROW_ROUTE(app, "/tracks/match").methods("POST"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		auto body = crow::json::load(req.body);
		string key = body ? jsonString(body, "track_key") : "";
		if (key.empty()) return errorResponse(400, "missing track_key");
		auto facts = ctx.sharedlist_->getTrackFacts(key);
		if (!facts) return errorResponse(404, "unknown track");

		MusicService& apple = *app.get_middleware<ScopedRequest>().apple;
		string storefront = ctx.sharedlist_->userCountry(ctx.user_id);
		if (storefront.empty()) storefront = apple.defaultRegion();
		for (auto& c : storefront) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

		// what we know about the stored track, as the query for the other service
		CatalogTrack query;
		query.isrc = facts->isrc;
		query.name = facts->name;
		query.duration_ms = facts->duration_ms;
		for (size_t start = 0; start <= facts->artists.size();) {
			size_t end = facts->artists.find(", ", start);
			string a = facts->artists.substr(start, end == string::npos ? string::npos : end - start);
			if (!a.empty()) query.artists.push_back(a);
			if (end == string::npos) break;
			start = end + 2;
		}

		vector<crow::json::wvalue> matches;
		if (!facts->apple_id.empty()) {
			// already settled: our own title/artist describe it
			CatalogTrack saved = query;
			saved.service = "apple";
			saved.id = facts->apple_id;
			saved.url = "https://music.apple.com/" + storefront + "/song/" + facts->apple_id;
			matches.push_back(matchJson(saved, "saved", 1.0));
		} else if (apple.configured()) {
			auto found = candidates(apple, query, storefront);
			if (!found.empty() && found[0].method == "isrc") ctx.sharedlist_->setServiceId(key, "apple", found[0].track.id);
			for (auto& m : found) matches.push_back(matchJson(m.track, m.method, m.score));
		}
		crow::json::wvalue res;
		res["matches"] = crow::json::wvalue(std::move(matches));
		return crow::response(200, res);
	});

	// the apple music version a person picked in the add panel. PUT {"track_key", "apple_id"};
	// an empty apple_id means "none of these" and clears it.
	CROW_ROUTE(app, "/tracks/apple_id").methods("PUT"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		auto body = crow::json::load(req.body);
		string key = body ? jsonString(body, "track_key") : "";
		string apple_id = body ? jsonString(body, "apple_id") : "";
		if (key.empty()) return errorResponse(400, "missing track_key");
		// apple catalog ids are numeric
		if (apple_id.size() > 20 || apple_id.find_first_not_of("0123456789") != string::npos) {
			return errorResponse(400, "malformed apple_id");
		}
		if (!ctx.sharedlist_->getTrackFacts(key)) return errorResponse(404, "unknown track");
		if (ctx.sharedlist_->setServiceId(key, "apple", apple_id) != 0) return errorResponse(500, "could not save");
		crow::json::wvalue res;
		res["status"] = "success";
		return crow::response(200, res);
	});

	// search the signed-in user's own service (spotify for now). results are cached in tracks
	// so they can be added; "id" is the track key to add. no cross-service matching here (it
	// made search slow): POST /tracks/match does that for a track once it's added.
	// ?sharedlist_id= flags in_list.
	CROW_ROUTE(app, "/search").methods("GET"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		string query = req.url_params.get("q") ? req.url_params.get("q") : "";
		if (query.find_first_not_of(" \t") == string::npos) return errorResponse(400, "missing q");
		int limit = 10;
		if (auto raw = req.url_params.get("limit")) {
			try { limit = max(1, min(stoi(raw), 50)); } catch (...) {}
		}

		unordered_set<string> in_list;
		if (auto raw = req.url_params.get("sharedlist_id")) {
			int list_id = -1;
			try { list_id = stoi(raw); } catch (...) {}
			if (list_id < 0 || ctx.sharedlist_->roleOf(list_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");
			in_list = ctx.sharedlist_->trackIdsInList(list_id);
		}

		// spotify for now; searching the user's default service is the next step
		MusicService& spotify = *app.get_middleware<ScopedRequest>().spotify;
		UserAuth auth = ctx.user_->auth(ctx.user_id, spotify);
		if (!auth) return errorResponse(409, "no linked music service");

		auto tracks = spotify.search(query, limit, auth.region);
		if (!tracks.empty() && ctx.sharedlist_->addSharedlistTracks(tracks) == -1) {
			return errorResponse(500, "could not cache search results");
		}

		vector<crow::json::wvalue> items;
		for (size_t i = 0; i < tracks.size(); i++) {
			auto& t = tracks[i];
			crow::json::wvalue item;
			item["id"] = t.key();
			item["spotify_id"] = t.id;
			item["service"] = "spotify";
			item["name"] = t.name;
			item["artists"] = t.artistNames();
			item["album"] = t.album;
			item["image_url"] = t.image_url;
			item["duration_ms"] = t.duration_ms;
			item["explicit"] = t.explicit_;
			item["isrc"] = t.isrc;
			item["in_list"] = in_list.count(t.key()) > 0;
			items.push_back(std::move(item));
		}
		crow::json::wvalue res;
		res["service"] = "spotify";
		res["items"] = crow::json::wvalue(std::move(items));
		return crow::response(200, res);
	});

	// membership. owner adds anyone by username; thin wrappers over add_member /
	// change_role / remove_member so they land in the same log.
	//   GET                              -> members
	//   POST   {"username","role"}       -> add_member    (owner)
	//   PATCH  {"username","role"}       -> change_role   (owner)
	//   DELETE {"username"}              -> remove_member (owner, or yourself to leave)
	// POST/PATCH/DELETE also accept {"user_id"} in place of "username".
	CROW_ROUTE(app, "/sharedlist/<int>/members").methods("GET"_method, "POST"_method, "PATCH"_method, "DELETE"_method)
	([&](const crow::request& req, int sharedlist_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		if (req.method == "GET"_method) {
			if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) return errorResponse(403, "forbidden");
			vector<crow::json::wvalue> members;
			for (auto& m : ctx.sharedlist_->getMembers(sharedlist_id)) members.push_back(memberJson(m));
			crow::json::wvalue res;
			res["members"] = crow::json::wvalue(std::move(members));
			return crow::response(200, res);
		}

		auto body = crow::json::load(req.body);
		if (!body) return errorResponse(400, "missing username or user_id");
		int target_id = -1;
		if (body.has("user_id") && body["user_id"].t() == crow::json::type::Number) {
			target_id = static_cast<int>(body["user_id"].i());
		} else {
			string username = jsonString(body, "username");
			if (username.empty()) return errorResponse(400, "missing username or user_id");
			target_id = ctx.sharedlist_->findUserId(username);
			if (target_id < 0) return errorResponse(404, "no such user");
		}

		Action a;
		a.user_id = target_id;
		if (req.method == "DELETE"_method) {
			a.kind = ActionKind::RemoveMember;
		} else {
			a.kind = req.method == "POST"_method ? ActionKind::AddMember : ActionKind::ChangeRole;
			a.new_value = jsonString(body, "role");
		}

		auto result = ctx.sharedlist_->apply(sharedlist_id, ctx.user_id, {a});
		// a single-action batch that was rejected is a client error, not a 200
		if (result.ok && result.results.size() == 1 && result.results[0].status == "rejected") {
			return errorResponse(409, result.results[0].reason);
		}
		return applyResponse(result);
	});

	// owner creates a multi-use invite link: POST {"role": "editor" | "viewer"} (default editor).
	// expires after INVITE_TTL_SECONDS. DELETE revokes every outstanding invite for the list.
	CROW_ROUTE(app, "/sharedlist/<int>/invites").methods("POST"_method, "DELETE"_method)
	([&](const crow::request& req, int sharedlist_id) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");
		if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id) != "owner") return errorResponse(403, "forbidden");

		if (req.method == "DELETE"_method) {
			if (ctx.sharedlist_->revokeInvites(sharedlist_id) != 0) return errorResponse(500, "could not revoke invites");
			crow::json::wvalue res;
			res["status"] = "success";
			return crow::response(200, res);
		}

		auto body = crow::json::load(req.body);
		string role = body ? jsonString(body, "role") : "";
		if (role.empty()) role = "editor";
		if (!isAssignableRole(role)) return errorResponse(400, "invalid role");

		string token = app.get_middleware<ScopedRequest>().crypto->generateSalt(16);
		if (token == "!err!") return errorResponse(500, "could not create invite");
		int64_t expires_at = nowSeconds() + INVITE_TTL_SECONDS;
		if (ctx.sharedlist_->createInvite(sharedlist_id, ctx.user_id, token, role, expires_at) != 0) {
			return errorResponse(500, "could not create invite");
		}

		crow::json::wvalue res;
		res["token"] = token;
		res["role"] = role;
		res["expires_at"] = expires_at;
		return crow::response(200, res);
	});

	// any signed-in user with a valid token joins with the invite's role
	CROW_ROUTE(app, "/sharedlist_join").methods("POST"_method)
	([&](const crow::request& req) {
		auto& ctx = app.get_context<ScopedRequest>(req);
		if (ctx.user_id < 0) return errorResponse(401, "not signed in");

		auto body = crow::json::load(req.body);
		string token = body ? jsonString(body, "token") : "";
		if (token.empty()) return errorResponse(400, "missing params");

		auto joined = ctx.sharedlist_->joinByInvite(token, ctx.user_id, nowSeconds());
		if (joined.sharedlist_id < 0) return errorResponse(404, "invite is invalid or expired");

		crow::json::wvalue res;
		res["sharedlist_id"] = joined.sharedlist_id;
		res["role"] = joined.role;
		res["already_member"] = joined.already_member;
		return crow::response(200, res);
	});

	// every sharedlist the signed-in user belongs to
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
		if (ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id).empty()) {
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
			item["apple_id"] = t.apple_id;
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
		string role = ctx.sharedlist_->roleOf(sharedlist_id, ctx.user_id);
		if (role.empty()) {
			res["error"] = "forbidden";
			return crow::response(403, res);
		}

		SharedlistInfoModel info;
		if (!ctx.sharedlist_->getSharedlistInfo(sharedlist_id, info)) {
			res["error"] = "not found";
			return crow::response(404, res);
		}

		// sharedlists created before metadata caching: backfill from the origin once
		if (info.name.empty()) {
			if (MusicService* origin = app.get_middleware<ScopedRequest>().services->get(info.origin_type)) {
				UserAuth auth = ctx.user_->auth(ctx.user_id, *origin);
				auto meta = auth ? origin->playlist(auth, info.origin_id) : nullopt;
				if (meta && ctx.sharedlist_->saveSharedlistMeta(sharedlist_id, *meta) == 0) {
					ctx.sharedlist_->getSharedlistInfo(sharedlist_id, info);
				}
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
		res["role"] = role;
		vector<crow::json::wvalue> members;
		for (auto& m : ctx.sharedlist_->getMembers(sharedlist_id)) members.push_back(memberJson(m));
		res["members"] = crow::json::wvalue(std::move(members));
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
		string origin_type = body ? jsonString(body, "origin_type") : "";
		string origin_id = body ? jsonString(body, "origin_id") : "";
		crow::json::wvalue res;
		MusicService* origin = app.get_middleware<ScopedRequest>().services->get(origin_type);
		if (!origin || origin_id.empty()) {
			res["status"] = "failure";
			return crow::response(400, res);
		}
		// check the link before creating anything, so a failure doesn't leave an empty list behind
		UserAuth auth = ctx.user_->auth(ctx.user_id, *origin);
		if (!auth) {
			res["status"] = "failure";
			return crow::response(401, res);
		}

		int sharedlist_id = ctx.sharedlist_->createSharedlist(ctx.user_id, origin_type, origin_id);
		if (sharedlist_id == -1) {
			res["status"] = "failure";
			return crow::response(400, res);
		}

		bool complete = false;
		auto tracks = origin->playlistTracks(auth, origin_id, &complete);
		if (!complete) cerr << "could not read all of " << origin_type << " playlist " << origin_id << ": adding what came back, removing nothing" << endl;
		if (ctx.sharedlist_->addSharedlistTracks(tracks) == -1) {
			res["status"] = "failure";
			return crow::response(400, res);
		}
		ctx.sharedlist_->syncSharedlistTracks(tracks, sharedlist_id, ctx.user_id, complete);

		// the same recordings on every other service, so members on any service can play them.
		// ISRC only: exact matches are facts worth storing; closest-guesses wait for a person.
		for (MusicService* other : app.get_middleware<ScopedRequest>().services->all()) {
			if (other == origin || !other->configured()) continue;
			UserAuth other_auth = ctx.user_->auth(ctx.user_id, *other);
			string region = other_auth.region.empty() ? other->defaultRegion() : other_auth.region;
			auto found = matchOn(*other, tracks, region, 0);
			for (size_t i = 0; i < tracks.size() && i < found.size(); i++) {
				if (found[i]) ctx.sharedlist_->setServiceId(tracks[i].key(), other->name(), found[i]->track.id, true);
			}
		}

		// best effort: cache name / cover / owner now so page loads never need the origin
		if (auto meta = origin->playlist(auth, origin_id)) ctx.sharedlist_->saveSharedlistMeta(sharedlist_id, *meta);

		res["status"] = "success";
		res["sharedlist_id"] = sharedlist_id;
		return crow::response(200, res);
	});

	CROW_ROUTE(app, "/test").methods("GET"_method)
	([](const crow::request& req) {
		crow::json::wvalue ret;
		return crow::response(200, ret);
	});
}
