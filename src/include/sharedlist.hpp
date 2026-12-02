#pragma once
#include "dal.hpp"
#include "http_client.hpp"
#include "models.hpp"
#include "actions.hpp"
#include <optional>
#include <unordered_set>

using namespace std;

class Sharedlist {
public:
	const Database* db;
	const HttpClient* http;
    
    Sharedlist();
	Sharedlist(const Database* _db, const HttpClient* _http);
	~Sharedlist();

	vector<SharedlistTrackModel> fetchSpotifyTracks(const string& user_token, const string& origin_id) const;
	int addSharedlistTracks(const vector<SharedlistTrackModel>& tracks) const;
	// diffs the origin's tracks against the list and applies the result as one batch
	int syncSharedlistTracks(const vector<SharedlistTrackModel>& tracks, int sharedlist_id, int actor_id) const;
	int createSharedlist(int user_id, const string& origin_type, const string& origin_id) const;

	// membership: "owner" | "editor" | "viewer", or "" if user isn't a member
	string roleOf(int sharedlist_id, int user_id) const;
	vector<MemberModel> getMembers(int sharedlist_id) const;
	int findUserId(const string& username) const; // -1 if no such user
	// every list the user belongs to, most recently joined first
	vector<SharedlistSummaryModel> getMemberSharedlists(int user_id) const;

	// invites: a token lets any signed-in user join with the invite's role
	int createInvite(int sharedlist_id, int created_by, const string& token, const string& role, int64_t expires_at) const;
	int revokeInvites(int sharedlist_id) const;
	struct JoinResult { int sharedlist_id = -1; string role; bool already_member = false; };
	// sharedlist_id -1: token unknown, expired or revoked, or the db write failed
	JoinResult joinByInvite(const string& token, int user_id, int64_t now) const;

	// the only write path for list contents + membership. one transaction per batch.
	// permission failure rejects the whole batch (nothing written); per-action state
	// conflicts (already in list, not a member, ...) are logged as 'rejected' and skipped.
	struct ActionResult { long long id = 0; ActionKind kind; string status; string reason; };
	struct ApplyResult {
		bool ok = false;
		int http = 200;      // suggested status when !ok
		string error;
		long long batch_id = 0;
		vector<ActionResult> results;
	};
	// source: "user" (a person did it) or "sync" (reconciling with the origin playlist)
	ApplyResult apply(int sharedlist_id, int actor_id, vector<Action> actions, const string& source = "user") const;

	// suggestions: editors propose content actions; an owner approves (applies them as one
	// batch credited to the author) or rejects. the author may withdraw while pending.
	long long suggest(int sharedlist_id, int author_id, const vector<Action>& actions) const; // id, or -1
	vector<SuggestionModel> listSuggestions(int sharedlist_id, const string& status, int limit) const; // status "" = any
	struct DecideResult {
		bool ok = false;
		int http = 200;
		string error;
		ApplyResult applied; // filled for approve
	};
	// decision: "approve" | "reject" (owner) | "withdraw" (author)
	DecideResult decideSuggestion(int sharedlist_id, long long suggestion_id, int actor_id,
		const string& decision, const string& note) const;
	static vector<Action> suggestionActions(const string& actions_json);

	// catalog
	vector<SharedlistTrackModel> searchSpotify(const string& user_token, const string& query, int limit) const;
	static vector<SharedlistTrackModel> parseSpotifySearch(const string& body);
	optional<TrackModel> getTrack(const string& track_key) const;
	unordered_set<string> trackIdsInList(int sharedlist_id) const;
	// the user's country from their spotify profile, "" if unknown (picks the apple storefront)
	string userCountry(int user_id) const;
	int setAppleId(const string& track_key, const string& apple_id) const;
	optional<TrackFactsModel> getTrackFacts(const string& track_key) const;
	vector<ActionRecordModel> history(int sharedlist_id, long long since_id, int limit) const;
	// applied content changes made by people (not sync), newest first, with who approved them
	vector<ActivityModel> activity(int sharedlist_id, int limit) const;
	// the same, across every sharedlist the user belongs to (the home page feed)
	vector<ActivityModel> activityForUser(int user_id, int limit) const;
private:
	// apply() minus the up-front membership lookup: role is whatever authorizes this batch
	ApplyResult applyAs(int sharedlist_id, int actor_id, string role, vector<Action> actions,
		const string& source = "user") const;
public:
	bool fetchSpotifyPlaylistMeta(const string& user_token, const string& origin_id, SharedlistMetaModel& meta) const;
	int saveSharedlistMeta(int sharedlist_id, const SharedlistMetaModel& meta) const;
	bool getSharedlistInfo(int sharedlist_id, SharedlistInfoModel& info) const;
	vector<TrackModel> getSharedlistTracks(int sharedlist_id, int offset, int limit) const;
};
