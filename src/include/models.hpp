#pragma once
#include "sqlite3.h"
#include "crow.h"
#include <string>
#include <vector>
using namespace std;

inline string jsonString(const crow::json::rvalue& obj, const char* key) {
	if (!obj.has(key) || obj[key].t() != crow::json::type::String) return "";
	return obj[key].s();
}

// a recording's identity across services: "isrc:<ISRC>" when the ISRC is known (the same
// recording on spotify and apple music shares it), otherwise "<service>:<that service's id>".
inline string trackKey(const string& isrc, const string& service, const string& service_id) {
	if (!isrc.empty()) {
		string up = isrc;
		for (auto& c : up) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
		return "isrc:" + up;
	}
	return service + ":" + service_id;
}

inline string firstImageUrl(const crow::json::rvalue& obj) {
	if (!obj.has("images") || obj["images"].t() != crow::json::type::List || obj["images"].size() == 0) return "";
	return jsonString(obj["images"][0], "url");
}

struct UserModel {
	int id;
	string username;
	string salt;
	string hashword;
	
	static UserModel fromRow(sqlite3_stmt* stmt) {
		UserModel user;
		user.id = sqlite3_column_int(stmt, 0);
		user.username = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		user.hashword = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		user.salt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		return user;
	}
};

struct SessionModel {
	int id;
	int user_id;
	string session_token;

	static SessionModel fromRow(sqlite3_stmt* stmt) {
		SessionModel session;
		session.id = sqlite3_column_int(stmt, 0);
		session.session_token = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		session.user_id = sqlite3_column_int(stmt, 2);
		return session;
	}

   bool operator==(const SessionModel& other) const {
       if (id != other.id) {
           return false;
       }
       if (user_id != other.user_id) {
           return false;
       }
       if (session_token != other.session_token) {
           return false;
       }
       return true;
   } 
};

struct SpotifyStateModel {
	int id;
	int user_id;
	string state;
	string created_at;
	int valid;

	static SpotifyStateModel fromRow(sqlite3_stmt* stmt){
		SpotifyStateModel state;
		state.id = sqlite3_column_int(stmt, 0);
		state.user_id = sqlite3_column_int(stmt, 1);
		state.state = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		state.valid = sqlite3_column_int(stmt, 3);
		return state;
	}
};

// a user's link to one music service. tokens are stored sealed (Crypto::sealToken).
struct ServiceLinkModel {
	int user_id = 0;
	string service;       // "spotify" | "apple"
	string access_token;  // sealed
	string refresh_token; // sealed, spotify only
	long long expires_at = 0;
	string external_id;
	string display_name;
	string image_url;
	string product;
	string region;
	string linked_at;

	static ServiceLinkModel fromRow(sqlite3_stmt* stmt) {
		auto text = [&](int i) {
			const unsigned char* t = sqlite3_column_text(stmt, i);
			return t ? string(reinterpret_cast<const char*>(t)) : string();
		};
		ServiceLinkModel l;
		l.user_id = sqlite3_column_int(stmt, 0);
		l.service = text(1);
		l.access_token = text(2);
		l.refresh_token = text(3);
		l.expires_at = sqlite3_column_int64(stmt, 4);
		l.external_id = text(5);
		l.display_name = text(6);
		l.image_url = text(7);
		l.product = text(8);
		l.region = text(9);
		l.linked_at = text(10);
		return l;
	}
};

struct SharedlistModel {
	int id;
	int owner_id;
	string origin_type;
	string origin_id;
	string spotify_id;
	string apple_id;
	string created_at;

	static SharedlistModel fromRow(sqlite3_stmt* stmt) {
		SharedlistModel sharedlist;
		sharedlist.id = sqlite3_column_int(stmt, 0);
		sharedlist.owner_id = sqlite3_column_int(stmt, 1);
		sharedlist.origin_type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		sharedlist.origin_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		sharedlist.spotify_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
		sharedlist.apple_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
		return sharedlist;
	}
};

struct SharedlistInfoModel {
	string owner;
	string created_at;
	string origin_type;
	string origin_id;
	int track_count = 0;
	long long total_ms = 0;
	string name;
	string description;
	string image_url;
	string origin_owner;

	static SharedlistInfoModel fromRow(sqlite3_stmt* stmt) {
		SharedlistInfoModel info;
		info.owner = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
		info.created_at = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		info.origin_type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		info.origin_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		info.track_count = sqlite3_column_int(stmt, 4);
		info.total_ms = sqlite3_column_int64(stmt, 5);
		info.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
		info.description = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
		info.image_url = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 8));
		info.origin_owner = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 9));
		return info;
	}
};

struct SharedlistMetaModel {
	string name;
	string description;
	string image_url;
	string owner;
	string snapshot_id;

	static SharedlistMetaModel fromJson(const crow::json::rvalue& body) {
		SharedlistMetaModel meta;
		meta.name = jsonString(body, "name");
		meta.description = jsonString(body, "description");
		meta.image_url = firstImageUrl(body);
		meta.snapshot_id = jsonString(body, "snapshot_id");
		if (body.has("owner")) meta.owner = jsonString(body["owner"], "display_name");
		return meta;
	}
};

// what cross-service matching needs about a stored track
struct TrackFactsModel {
	string isrc;
	string name;
	string artists;
	long long duration_ms = 0;
	string apple_id;

	static TrackFactsModel fromRow(sqlite3_stmt* stmt) {
		auto text = [&](int i) {
			const unsigned char* t = sqlite3_column_text(stmt, i);
			return t ? string(reinterpret_cast<const char*>(t)) : string();
		};
		TrackFactsModel f;
		f.isrc = text(0);
		f.name = text(1);
		f.artists = text(2);
		f.duration_ms = sqlite3_column_int64(stmt, 3);
		f.apple_id = text(4);
		return f;
	}
};

struct TrackModel {
	int id;
	string spotify_id;
	string apple_id;
	string name;
	string artists;
	string album;
	long long duration_ms = 0;
	string image_url;
	bool explicit_ = false;

	static TrackModel fromRow(sqlite3_stmt* stmt) {
		TrackModel track;
		track.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
		track.artists = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		track.album = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		track.spotify_id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		track.duration_ms = sqlite3_column_int64(stmt, 4);
		track.image_url = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
		track.explicit_ = sqlite3_column_int(stmt, 6) != 0;
		return track;
	}
};

struct SharedlistSummaryModel {
	int id = 0;
	string name;
	string image_url;
	string role;
	string owner;
	int track_count = 0;

	static SharedlistSummaryModel fromRow(sqlite3_stmt* stmt) {
		SharedlistSummaryModel s;
		s.id = sqlite3_column_int(stmt, 0);
		s.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		s.image_url = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		s.role = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		s.owner = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
		s.track_count = sqlite3_column_int(stmt, 5);
		return s;
	}
};

struct SharedlistTrackModel {
    string id;
    string name;
    vector<string> artists;
    string album;
    string albumId;
    long long duration_ms = 0;
    string image_url;
    bool explicit_ = false;
    string release_date;
    string isrc; // international recording code: the cross-service match key

    // this spotify track's key in our tracks table
    string key() const { return trackKey(isrc, "spotify", id); }

    static SharedlistTrackModel fromJson(const crow::json::rvalue& item) {
            SharedlistTrackModel track;
            track.id = item["id"].s();
            track.name = item["name"].s();
            track.album = item["album"]["name"].s();
            track.albumId = item["album"]["id"].s();
            track.image_url = firstImageUrl(item["album"]);
            track.release_date = jsonString(item["album"], "release_date");
            if (item.has("duration_ms")) track.duration_ms = item["duration_ms"].i();
            if (item.has("explicit")) track.explicit_ = item["explicit"].b();
            if (item.has("external_ids")) track.isrc = jsonString(item["external_ids"], "isrc");

            for (auto& artist : item["artists"]) {
                    track.artists.push_back(artist["name"].s());
            }

            return track;
    }
};

struct StringModel {
	string value;
	static StringModel fromRow(sqlite3_stmt* stmt) {
		const unsigned char* t = sqlite3_column_text(stmt, 0);
		return StringModel{t ? reinterpret_cast<const char*>(t) : ""};
	}
};

struct IntModel {
	long long value = 0;
	static IntModel fromRow(sqlite3_stmt* stmt) { return IntModel{sqlite3_column_int64(stmt, 0)}; }
};

struct MemberModel {
	int user_id = 0;
	string username;
	string name;       // spotify display name, falling back to username
	string image_url;  // spotify avatar, may be empty
	string role;
	string added_at;

	static MemberModel fromRow(sqlite3_stmt* stmt) {
		MemberModel m;
		m.user_id = sqlite3_column_int(stmt, 0);
		m.username = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
		m.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		m.image_url = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		m.role = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
		m.added_at = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
		return m;
	}
};

// one row of sharedlist_actions, as read back for history
struct ActionRecordModel {
	long long id = 0;
	int actor_id = 0;
	string actor;
	string kind;
	string payload;
	long long batch_id = 0;
	string status;
	string reason;
	string created_at;

	static ActionRecordModel fromRow(sqlite3_stmt* stmt) {
		ActionRecordModel r;
		r.id = sqlite3_column_int64(stmt, 0);
		r.actor_id = sqlite3_column_int(stmt, 1);
		r.actor = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
		r.kind = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
		r.payload = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
		r.batch_id = sqlite3_column_int64(stmt, 5);
		r.status = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));
		r.reason = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 7));
		r.created_at = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 8));
		return r;
	}
};

// one editor suggestion, with display names resolved
struct SuggestionModel {
	long long id = 0;
	int author_id = 0;
	string author;
	string actions; // JSON array of {"kind", "payload"}
	string status;
	string note;
	string created_at;
	string decided_by;
	string decided_at;
	long long batch_id = 0;

	static SuggestionModel fromRow(sqlite3_stmt* stmt) {
		auto text = [&](int i) {
			const unsigned char* t = sqlite3_column_text(stmt, i);
			return t ? string(reinterpret_cast<const char*>(t)) : string();
		};
		SuggestionModel s;
		s.id = sqlite3_column_int64(stmt, 0);
		s.author_id = sqlite3_column_int(stmt, 1);
		s.author = text(2);
		s.actions = text(3);
		s.status = text(4);
		s.note = text(5);
		s.created_at = text(6);
		s.decided_by = text(7);
		s.decided_at = text(8);
		s.batch_id = sqlite3_column_int64(stmt, 9);
		return s;
	}
};

// one applied content change by a person, for the changes feed
struct ActivityModel {
	long long id = 0;
	long long batch_id = 0;
	int actor_id = 0;
	string actor;
	string kind;
	string payload;
	string created_at;
	string approved_by; // set when the batch came from an approved suggestion
	int sharedlist_id = 0;
	string sharedlist_name;

	static ActivityModel fromRow(sqlite3_stmt* stmt) {
		auto text = [&](int i) {
			const unsigned char* t = sqlite3_column_text(stmt, i);
			return t ? string(reinterpret_cast<const char*>(t)) : string();
		};
		ActivityModel a;
		a.id = sqlite3_column_int64(stmt, 0);
		a.batch_id = sqlite3_column_int64(stmt, 1);
		a.actor_id = sqlite3_column_int(stmt, 2);
		a.actor = text(3);
		a.kind = text(4);
		a.payload = text(5);
		a.created_at = text(6);
		a.approved_by = text(7);
		a.sharedlist_id = sqlite3_column_int(stmt, 8);
		a.sharedlist_name = text(9);
		return a;
	}
};
