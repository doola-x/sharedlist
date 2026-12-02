// Linked music services: token encryption at rest (Crypto::sealToken / openToken) and the
// service_links bookkeeping in User (spotify + apple music links, default service).
//
// build + run (from repo root; on macOS add -I/-L for homebrew openssl/asio):
//   g++ -std=c++20 -I src/include -o /tmp/test_accounts tests/test_accounts.cpp src/user.cpp \
//       src/crypto.cpp src/dal.cpp src/http_client.cpp -lsqlite3 -lcrypto -lcurl \
//       && /tmp/test_accounts database/schema.sql
#include <fstream>
#include <sstream>
#include "../src/include/user.hpp"
#include "../src/include/spotify_service.hpp"
#include "../src/include/apple_music.hpp"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { cerr << "FAIL line " << __LINE__ << ": " #cond << endl; failures++; } } while (0)

static const string KEY = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
static const string OTHER_KEY = "ff0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

int main(int argc, char** argv) {
	if (argc < 2) { cerr << "usage: test_accounts schema.sql" << endl; return 2; }

	// --- token encryption ---
	Crypto crypto(KEY);
	CHECK(crypto.tokenKeyConfigured());
	string sealed = crypto.sealToken("secret-token");
	CHECK(sealed.rfind("v1:", 0) == 0 && sealed.find("secret-token") == string::npos);
	CHECK(crypto.sealToken("secret-token") != sealed); // fresh nonce every time
	bool legacy = true;
	auto opened = crypto.openToken(sealed, &legacy);
	CHECK(opened && *opened == "secret-token" && !legacy);
	CHECK(crypto.openToken(crypto.sealToken("")) == string("")); // empty round-trips too

	string tampered = sealed;
	tampered[tampered.size() / 2] = tampered[tampered.size() / 2] == 'A' ? 'B' : 'A';
	CHECK(!crypto.openToken(tampered));                    // GCM tag catches any change
	CHECK(!Crypto(OTHER_KEY).openToken(sealed));            // wrong key
	CHECK(!crypto.openToken("v1:not-base64!"));

	auto old = crypto.openToken("plain-from-before", &legacy); // pre-encryption rows
	CHECK(old && *old == "plain-from-before" && legacy);

	Crypto keyless("");
	CHECK(!keyless.tokenKeyConfigured() && keyless.sealToken("x").empty());
	CHECK(!Crypto("abc").tokenKeyConfigured() && !Crypto(string(64, 'z')).tokenKeyConfigured()); // bad hex

	// --- service links ---
	ifstream f(argv[1]);
	stringstream schema;
	schema << f.rdbuf();
	Database db(":memory:");
	db.open();
	db.execute(schema.str());
	db.execute("insert into users (id, username, hashword, salt) values (1,'alice','',''),(2,'bob','','')");
	User user(&db, &crypto);
	const int ALICE = 1, BOB = 2;

	// services with a fake transport: the spotify one answers refreshes, apple is unconfigured
	// (its name is all accounts need from it)
	vector<HttpRequest> sent;
	string refresh_reply = R"({"access_token":"acc-2","expires_in":3600})"; // no refresh token: keep the old one
	HttpFn fake = [&](const HttpRequest& r) { sent.push_back(r); return refresh_reply; };
	SpotifyService spotify(fake, "cid", "csecret");
	AppleMusicService apple_svc(nullopt, fake);

	CHECK(user.links(ALICE).empty() && user.defaultService(ALICE).empty());
	CHECK(!user.auth(ALICE, spotify) && !user.auth(ALICE, apple_svc));
	CHECK(user.setDefaultService(ALICE, "apple") == 1); // can't default to something unlinked

	// spotify: stored sealed, read back usable, profile lands in the old spotify_profiles view
	CHECK(user.saveLink(ALICE, "spotify", "acc-1", "ref-1", 3600) == 0);
	auto raw = db.query<StringModel>("select access_token || '|' || refresh_token from service_links where user_id = 1", {});
	CHECK(!raw.empty() && raw[0].value.find("acc-1") == string::npos && raw[0].value.find("ref-1") == string::npos);
	CHECK(user.auth(ALICE, spotify).token == "acc-1" && sent.empty()); // fresh: no refresh call
	CHECK(user.saveProfile(ALICE, "spotify", AccountProfile{"sp_alice", "Alice A", "", "premium", "GB"}) == 0);
	auto view = db.query<StringModel>("select spotify_id || '|' || display_name || '|' || country from spotify_profiles where user_id = 1", {});
	CHECK(!view.empty() && view[0].value == "sp_alice|Alice A|GB");
	CHECK(user.auth(ALICE, spotify).region == "GB");
	CHECK(user.defaultService(ALICE) == "spotify"); // only link -> default

	// expiring soon: refreshed through the service, the new token sealed, the old refresh token kept
	db.execute("update service_links set expires_at = strftime('%s','now') + 10 where user_id = 1 and service = 'spotify'");
	CHECK(user.auth(ALICE, spotify).token == "acc-2");
	CHECK(sent.size() == 1 && sent[0].method == "POST" && sent[0].url.find("api/token") != string::npos
		&& sent[0].body.find("grant_type=refresh_token&refresh_token=ref-1") == 0 && sent[0].basic_user == "cid");
	raw = db.query<StringModel>("select access_token || '|' || refresh_token from service_links where user_id = 1", {});
	CHECK(!raw.empty() && raw[0].value.find("acc-2") == string::npos);
	CHECK(user.auth(ALICE, spotify).token == "acc-2" && sent.size() == 1); // fresh again: no second call
	db.execute("update service_links set expires_at = strftime('%s','now') + 10 where user_id = 1 and service = 'spotify'");
	refresh_reply = R"({"access_token":"acc-3","refresh_token":"ref-2","expires_in":3600})"; // rotated
	CHECK(user.auth(ALICE, spotify).token == "acc-3" && sent.size() == 2 && sent[1].body.find("refresh_token=ref-1") != string::npos);
	db.execute("update service_links set expires_at = strftime('%s','now') + 10 where user_id = 1 and service = 'spotify'");
	refresh_reply = "{}"; // the service refuses: no usable token, and nothing overwritten
	CHECK(!user.auth(ALICE, spotify) && sent.size() == 3 && sent[2].body.find("refresh_token=ref-2") != string::npos);
	user.saveLink(ALICE, "spotify", "acc-1", "ref-1", 3600); // back to a fresh link

	// apple: sealed too, never expires or refreshes; linking a second service doesn't move the default
	CHECK(user.saveLink(ALICE, "apple", "music-user-token", "", 0, "gb") == 0);
	raw = db.query<StringModel>("select access_token from service_links where user_id = 1 and service = 'apple'", {});
	CHECK(!raw.empty() && raw[0].value.rfind("v1:", 0) == 0);
	auto apple_auth = user.auth(ALICE, apple_svc);
	CHECK(apple_auth.token == "music-user-token" && apple_auth.region == "gb");
	CHECK(user.links(ALICE).size() == 2 && user.defaultService(ALICE) == "spotify");
	CHECK(user.setDefaultService(ALICE, "apple") == 0 && user.defaultService(ALICE) == "apple");
	CHECK(user.saveLink(ALICE, "apple", "rotated-token", "", 0) == 0); // relink without a region keeps "gb"
	apple_auth = user.auth(ALICE, apple_svc);
	CHECK(apple_auth.token == "rotated-token" && apple_auth.region == "gb");

	// unlinking the default falls back to what's left
	CHECK(user.unlink(ALICE, "apple") == 0);
	CHECK(!user.link(ALICE, "apple") && user.defaultService(ALICE) == "spotify");
	CHECK(user.unlink(ALICE, "spotify") == 0 && user.defaultService(ALICE).empty());

	// a key that can't seal refuses to store anything rather than store plain text
	User no_key_user(&db, &keyless);
	CHECK(no_key_user.saveLink(BOB, "spotify", "a", "r", 3600) == 1 && no_key_user.saveLink(BOB, "apple", "m", "", 0, "us") == 1);
	CHECK(user.links(BOB).empty());

	// tokens written before encryption (migration 010 copies them as they were) are sealed on first read
	db.execute("insert into service_links (user_id, service, access_token, refresh_token, expires_at)"
		" values (2, 'spotify', 'old-plain-access', 'old-plain-refresh', strftime('%s','now') + 3600)");
	CHECK(user.auth(BOB, spotify).token == "old-plain-access");
	raw = db.query<StringModel>("select access_token || '|' || refresh_token from service_links where user_id = 2", {});
	CHECK(!raw.empty() && raw[0].value.find("old-plain") == string::npos && raw[0].value.rfind("v1:", 0) == 0);
	CHECK(user.auth(BOB, spotify).token == "old-plain-access"); // still readable after sealing

	// a row sealed under a different key isn't usable (and isn't silently replaced)
	Crypto other_key(OTHER_KEY);
	User other(&db, &other_key);
	CHECK(!other.auth(BOB, spotify));

	cout << (failures ? "FAILED" : "all passed") << endl;
	return failures ? 1 : 0;
}
