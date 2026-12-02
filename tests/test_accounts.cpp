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
	HttpClient http;
	const int ALICE = 1, BOB = 2;

	CHECK(user.links(ALICE).empty() && user.defaultService(ALICE).empty());
	CHECK(user.getValidAccessToken(ALICE, http).empty() && user.appleUserToken(ALICE).empty());
	CHECK(user.setDefaultService(ALICE, "apple") == 1); // can't default to something unlinked

	// spotify: stored sealed, read back usable, profile lands in the old spotify_profiles view
	CHECK(user.saveSpotifyTokens(ALICE, "acc-1", "ref-1", 3600) == 0);
	auto raw = db.query<StringModel>("select access_token || '|' || refresh_token from service_links where user_id = 1", {});
	CHECK(!raw.empty() && raw[0].value.find("acc-1") == string::npos && raw[0].value.find("ref-1") == string::npos);
	CHECK(user.getValidAccessToken(ALICE, http) == "acc-1"); // fresh, no refresh needed
	auto profile = crow::json::load(R"({"id":"sp_alice","display_name":"Alice A","country":"GB","product":"premium","images":[]})");
	CHECK(user.saveSpotifyProfile(ALICE, profile) == 0);
	auto view = db.query<StringModel>("select spotify_id || '|' || display_name || '|' || country from spotify_profiles where user_id = 1", {});
	CHECK(!view.empty() && view[0].value == "sp_alice|Alice A|GB");
	CHECK(user.defaultService(ALICE) == "spotify"); // only link -> default

	// apple: sealed too; linking a second service doesn't move the default
	CHECK(user.linkApple(ALICE, "music-user-token", "gb") == 0);
	raw = db.query<StringModel>("select access_token from service_links where user_id = 1 and service = 'apple'", {});
	CHECK(!raw.empty() && raw[0].value.rfind("v1:", 0) == 0);
	CHECK(user.appleUserToken(ALICE) == "music-user-token");
	auto apple = user.link(ALICE, "apple");
	CHECK(apple && apple->region == "gb");
	CHECK(user.links(ALICE).size() == 2 && user.defaultService(ALICE) == "spotify");
	CHECK(user.setDefaultService(ALICE, "apple") == 0 && user.defaultService(ALICE) == "apple");
	CHECK(user.linkApple(ALICE, "rotated-token", "us") == 0 && user.appleUserToken(ALICE) == "rotated-token");

	// unlinking the default falls back to what's left
	CHECK(user.unlink(ALICE, "apple") == 0);
	CHECK(!user.link(ALICE, "apple") && user.defaultService(ALICE) == "spotify");
	CHECK(user.unlink(ALICE, "spotify") == 0 && user.defaultService(ALICE).empty());

	// a key that can't seal refuses to store anything rather than store plain text
	User no_key_user(&db, &keyless);
	CHECK(no_key_user.saveSpotifyTokens(BOB, "a", "r", 3600) == 1 && no_key_user.linkApple(BOB, "m", "us") == 1);
	CHECK(user.links(BOB).empty());

	// tokens written before encryption (migration 010 copies them as they were) are sealed on first read
	db.execute("insert into service_links (user_id, service, access_token, refresh_token, expires_at)"
		" values (2, 'spotify', 'old-plain-access', 'old-plain-refresh', strftime('%s','now') + 3600)");
	CHECK(user.getValidAccessToken(BOB, http) == "old-plain-access");
	raw = db.query<StringModel>("select access_token || '|' || refresh_token from service_links where user_id = 2", {});
	CHECK(!raw.empty() && raw[0].value.find("old-plain") == string::npos && raw[0].value.rfind("v1:", 0) == 0);
	CHECK(user.getValidAccessToken(BOB, http) == "old-plain-access"); // still readable after sealing

	// a row sealed under a different key isn't usable (and isn't silently replaced)
	Crypto other_key(OTHER_KEY);
	User other(&db, &other_key);
	CHECK(other.getValidAccessToken(BOB, http).empty());

	cout << (failures ? "FAILED" : "all passed") << endl;
	return failures ? 1 : 0;
}
