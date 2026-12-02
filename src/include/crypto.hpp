#pragma once
#include <openssl/sha.h>
#include <openssl/rand.h>
#include <string>
#include <sstream>
#include <iomanip>
#include <random>
#include <optional>

using namespace std;

struct PassComponents {
	string salt;
	string hashword;
};

class Crypto {
public:
	// token key: SHAREDLIST_TOKEN_KEY, 64 hex chars (32 bytes). generate with `openssl rand -hex 32`.
	Crypto();
	explicit Crypto(const string& token_key_hex); // tests

	string generateSalt(size_t length) const;
	PassComponents hashPassword(const string& password) const;
	string hashword(const string& password, const string& salt) const;
	string generateSessionId() const;

	// service tokens (spotify, apple music) are stored encrypted with AES-256-GCM so a copy of
	// the database alone doesn't expose them. sealed form: "v1:" + base64(nonce | ciphertext | tag).
	bool tokenKeyConfigured() const { return token_key.size() == 32; }
	string sealToken(const string& plain) const;             // "" if no key or on failure
	// plaintext of a sealed token. values without the "v1:" prefix are legacy plaintext and come
	// back unchanged with legacy = true, so callers can re-seal them. nullopt: tampered/wrong key.
	optional<string> openToken(const string& stored, bool* legacy = nullptr) const;
private:
	string sha256(const string& str) const;
	string token_key; // raw 32 bytes, or empty when not configured
};
