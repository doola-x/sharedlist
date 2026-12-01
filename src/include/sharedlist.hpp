#pragma once
#include "dal.hpp"
#include "http_client.hpp"
#include "models.hpp"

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
	int syncSharedlistTracks(const vector<SharedlistTrackModel>& tracks, int sharedlist_id) const;
	int createSharedlist(int user_id, const string& origin_type, const string& origin_id) const;
	bool isOwner(int sharedlist_id, int user_id) const;
	bool isMember(int sharedlist_id, int user_id) const;
	int createInvite(int sharedlist_id, int created_by, const string& token, int64_t expires_at) const;
	int revokeInvites(int sharedlist_id) const;
	int joinByInvite(const string& token, int user_id, int64_t now) const;
	vector<MemberModel> getMembers(int sharedlist_id) const;
	vector<SharedlistSummaryModel> getMemberSharedlists(int user_id) const;
	int removeMember(int sharedlist_id, int user_id) const;
	bool fetchSpotifyPlaylistMeta(const string& user_token, const string& origin_id, SharedlistMetaModel& meta) const;
	int saveSharedlistMeta(int sharedlist_id, const SharedlistMetaModel& meta) const;
	bool getSharedlistInfo(int sharedlist_id, SharedlistInfoModel& info) const;
	vector<TrackModel> getSharedlistTracks(int sharedlist_id, int offset, int limit) const;
};
