#include <cstdlib>
#include <iostream>
#include <vector>
#include <openssl/evp.h>
#include "include/crypto.hpp"

using namespace std;

static string hexToBytes(const string& hex) {
	if (hex.size() % 2) return "";
	string out;
	for (size_t i = 0; i < hex.size(); i += 2) {
		int hi = isxdigit(static_cast<unsigned char>(hex[i])) ? stoi(hex.substr(i, 1), nullptr, 16) : -1;
		int lo = isxdigit(static_cast<unsigned char>(hex[i + 1])) ? stoi(hex.substr(i + 1, 1), nullptr, 16) : -1;
		if (hi < 0 || lo < 0) return "";
		out += static_cast<char>((hi << 4) | lo);
	}
	return out;
}

Crypto::Crypto() {
	const char* hex = getenv("SHAREDLIST_TOKEN_KEY");
	if (hex) token_key = hexToBytes(hex);
	if (!tokenKeyConfigured()) {
		token_key.clear();
		cerr << "SHAREDLIST_TOKEN_KEY is not set (or not 64 hex chars): spotify / apple music links can't be saved" << endl;
	}
}

Crypto::Crypto(const string& token_key_hex) : token_key(hexToBytes(token_key_hex)) {
	if (!tokenKeyConfigured()) token_key.clear();
}

static string b64(const unsigned char* data, size_t len) {
	string out(4 * ((len + 2) / 3), '\0');
	int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]), data, static_cast<int>(len));
	out.resize(n < 0 ? 0 : static_cast<size_t>(n));
	return out;
}

static string unb64(const string& s) {
	if (s.empty() || s.size() % 4) return "";
	string out(s.size() / 4 * 3, '\0');
	int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(&out[0]), reinterpret_cast<const unsigned char*>(s.data()), static_cast<int>(s.size()));
	if (n < 0) return "";
	size_t pad = s.size() - s.find_last_not_of('=') - 1;
	out.resize(static_cast<size_t>(n) - pad);
	return out;
}

static constexpr int NONCE = 12, TAG = 16;

string Crypto::sealToken(const string& plain) const {
	if (!tokenKeyConfigured()) return "";
	unsigned char nonce[NONCE];
	if (RAND_bytes(nonce, NONCE) != 1) return "";
	vector<unsigned char> buf(NONCE + plain.size() + TAG);
	copy(nonce, nonce + NONCE, buf.begin());
	EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
	int len = 0, total = 0;
	bool ok = ctx
		&& EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, reinterpret_cast<const unsigned char*>(token_key.data()), nonce) == 1
		&& EVP_EncryptUpdate(ctx, buf.data() + NONCE, &len, reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size())) == 1;
	total = len;
	ok = ok && EVP_EncryptFinal_ex(ctx, buf.data() + NONCE + total, &len) == 1;
	total += len;
	ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG, buf.data() + NONCE + total) == 1;
	EVP_CIPHER_CTX_free(ctx);
	if (!ok) return "";
	return "v1:" + b64(buf.data(), NONCE + static_cast<size_t>(total) + TAG);
}

optional<string> Crypto::openToken(const string& stored, bool* legacy) const {
	if (legacy) *legacy = false;
	if (stored.rfind("v1:", 0) != 0) {
		if (legacy) *legacy = !stored.empty();
		return stored; // written before encryption existed
	}
	if (!tokenKeyConfigured()) return nullopt;
	string raw = unb64(stored.substr(3));
	if (raw.size() < static_cast<size_t>(NONCE + TAG)) return nullopt;
	const unsigned char* p = reinterpret_cast<const unsigned char*>(raw.data());
	size_t ct_len = raw.size() - NONCE - TAG;
	vector<unsigned char> out(ct_len + 1);
	EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
	int len = 0, total = 0;
	bool ok = ctx
		&& EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, reinterpret_cast<const unsigned char*>(token_key.data()), p) == 1
		&& EVP_DecryptUpdate(ctx, out.data(), &len, p + NONCE, static_cast<int>(ct_len)) == 1;
	total = len;
	ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, TAG, const_cast<unsigned char*>(p + NONCE + ct_len)) == 1
		&& EVP_DecryptFinal_ex(ctx, out.data() + total, &len) == 1; // fails if tampered or wrong key
	total += len;
	EVP_CIPHER_CTX_free(ctx);
	if (!ok) return nullopt;
	return string(reinterpret_cast<const char*>(out.data()), static_cast<size_t>(total));
}

string Crypto::sha256(const string& str) const {
	unsigned char hash[SHA256_DIGEST_LENGTH];
	SHA256_CTX sha256;
	SHA256_Init(&sha256);
	SHA256_Update(&sha256, str.c_str(), str.size());
	SHA256_Final(hash, &sha256);

	stringstream ss;
	for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
		ss << hex << setw(2) << setfill('0') << (int)hash[i];
	}
	return ss.str();
}

string Crypto::generateSalt(size_t length) const {
	unsigned char *buffer = new unsigned char[length];
	if (RAND_bytes(buffer, length) != 1) {
		delete[] buffer;
		return "!err!";
	}
	stringstream hexstream;
	hexstream << hex << setfill('0');
	for (size_t i = 0; i < length; i++) {
		hexstream << setw(2) << (int)buffer[i];
	}
	delete[] buffer;
	return hexstream.str();
}

PassComponents Crypto::hashPassword(const string& password) const {
	string salt = generateSalt(16);
	string hashed = hashword(password, salt);
	return {salt, hashed};
}

string Crypto::hashword(const string& password, const string& salt) const {
	string hash = sha256(password + salt);
	for (int i = 0; i < 15; i++) {
		hash = sha256(hash);
	}
	return hash;
}

string Crypto::generateSessionId() const {
	unsigned char buf[32];
	random_device rd;
	for (auto& b : buf) {
		b = static_cast<unsigned char>(rd() & 0xFF);
	}
	stringstream ss;
	for (auto b : buf) {
		ss << hex << setw(2) << setfill('0') << (int)b;
	}
	return ss.str();
}
