#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <curl/curl.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include "crow.h"
#include "include/apple_music.hpp"

using namespace std;

// APPLE_MUSIC_API_BASE overrides the api root (tests point it at a fake upstream)
static const string APPLE_ROOT = getenv("APPLE_MUSIC_API_BASE") ? getenv("APPLE_MUSIC_API_BASE") : "https://api.music.apple.com/v1/";
static const string APPLE_API = APPLE_ROOT + "catalog/";
static constexpr int64_t BROWSER_TOKEN_LIFETIME = 12 * 3600;
static constexpr int64_t BROWSER_TOKEN_REFRESH_MARGIN = 3600;
static constexpr int64_t TOKEN_LIFETIME = 30 * 24 * 3600; // apple allows up to ~6 months
static constexpr int64_t TOKEN_REFRESH_MARGIN = 24 * 3600;
static constexpr size_t ISRC_BATCH = 25; // apple's filter[isrc] limit

// --- config + token ---

static string envString(const char* name) {
	const char* v = getenv(name);
	return v ? string(v) : string();
}

optional<AppleMusic::Config> AppleMusic::configFromEnv() {
	Config c;
	c.team_id = envString("APPLE_MUSIC_TEAM_ID");
	c.key_id = envString("APPLE_MUSIC_KEY_ID");
	string path = envString("APPLE_MUSIC_PRIVATE_KEY_PATH");
	if (!path.empty()) {
		ifstream f(path);
		if (!f) {
			cerr << "apple music: can't read APPLE_MUSIC_PRIVATE_KEY_PATH " << path << endl;
			return nullopt;
		}
		stringstream ss;
		ss << f.rdbuf();
		c.private_key_pem = ss.str();
	} else {
		// inline PEM, with newlines written as \n so it fits on one Environment= line
		string pem = envString("APPLE_MUSIC_PRIVATE_KEY");
		for (size_t pos; (pos = pem.find("\\n")) != string::npos;) pem.replace(pos, 2, "\n");
		c.private_key_pem = pem;
	}
	string sf = envString("APPLE_MUSIC_STOREFRONT");
	if (!sf.empty()) c.storefront = sf;
	if (c.team_id.empty() || c.key_id.empty() || c.private_key_pem.empty()) return nullopt;
	return c;
}

AppleMusic::AppleMusic(optional<Config> c) : config(std::move(c)) {
	stringstream list(envString("SHAREDLIST_ORIGIN"));
	for (string o; getline(list, o, ',');) {
		o.erase(0, o.find_first_not_of(" "));
		o.erase(o.find_last_not_of(" /") + 1);
		if (!o.empty()) origins.push_back(o);
	}
	if (config) cout << "apple music: catalog matching enabled (key " << config->key_id << ")" << endl;
	else cout << "apple music: not configured, search results won't include apple matches" << endl;
}

string AppleMusic::developerToken() {
	if (!config) return "";
	lock_guard<mutex> lock(token_mutex);
	int64_t now = static_cast<int64_t>(time(nullptr));
	if (token.empty() || now > token_expires_at - TOKEN_REFRESH_MARGIN) {
		int64_t exp = now + TOKEN_LIFETIME;
		string signed_token = signDeveloperToken(config->team_id, config->key_id, config->private_key_pem, now, exp);
		if (signed_token.empty()) {
			cerr << "apple music: could not sign a developer token (check the .p8 key)" << endl;
			return "";
		}
		token = signed_token;
		token_expires_at = exp;
	}
	return token;
}

static string base64url(const unsigned char* data, size_t len) {
	static const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	string out;
	size_t i = 0;
	for (; i + 2 < len; i += 3) {
		uint32_t n = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63]; out += chars[(n >> 6) & 63]; out += chars[n & 63];
	}
	if (len - i == 1) {
		uint32_t n = data[i] << 16;
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63];
	} else if (len - i == 2) {
		uint32_t n = (data[i] << 16) | (data[i + 1] << 8);
		out += chars[(n >> 18) & 63]; out += chars[(n >> 12) & 63]; out += chars[(n >> 6) & 63];
	}
	return out; // no padding in JWTs
}

static string base64url(const string& s) {
	return base64url(reinterpret_cast<const unsigned char*>(s.data()), s.size());
}

AppleMusic::BrowserToken AppleMusic::browserToken() {
	if (!config) return {};
	lock_guard<mutex> lock(token_mutex);
	int64_t now = static_cast<int64_t>(time(nullptr));
	if (browser_token.token.empty() || now > browser_token.expires_at - BROWSER_TOKEN_REFRESH_MARGIN) {
		int64_t exp = now + BROWSER_TOKEN_LIFETIME;
		string t = signDeveloperToken(config->team_id, config->key_id, config->private_key_pem, now, exp, origins);
		if (t.empty()) return {};
		browser_token = {t, exp};
	}
	return browser_token;
}

string AppleMusic::storefrontUrl() {
	return APPLE_ROOT + "me/storefront";
}

string AppleMusic::signDeveloperToken(const string& team_id, const string& key_id, const string& pem,
		int64_t issued_at, int64_t expires_at, const vector<string>& origins) {
	crow::json::wvalue header;
	header["alg"] = "ES256";
	header["kid"] = key_id;
	crow::json::wvalue claims;
	claims["iss"] = team_id;
	claims["iat"] = issued_at;
	claims["exp"] = expires_at;
	if (!origins.empty()) {
		vector<crow::json::wvalue> list;
		for (auto& o : origins) list.push_back(crow::json::wvalue(o));
		claims["origin"] = crow::json::wvalue(std::move(list));
	}
	string signing_input = base64url(header.dump()) + "." + base64url(claims.dump());

	BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
	EVP_PKEY* key = bio ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
	BIO_free(bio);
	if (!key) return "";

	string result;
	EVP_MD_CTX* ctx = EVP_MD_CTX_new();
	size_t der_len = 0;
	vector<unsigned char> der;
	if (ctx && EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1
		&& EVP_DigestSignUpdate(ctx, signing_input.data(), signing_input.size()) == 1
		&& EVP_DigestSignFinal(ctx, nullptr, &der_len) == 1) {
		der.resize(der_len);
		if (EVP_DigestSignFinal(ctx, der.data(), &der_len) == 1) {
			// openssl gives a DER ECDSA signature; JWS ES256 wants raw r || s, 32 bytes each
			const unsigned char* p = der.data();
			ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_len));
			if (sig) {
				const BIGNUM* r = nullptr;
				const BIGNUM* s = nullptr;
				ECDSA_SIG_get0(sig, &r, &s);
				unsigned char raw[64];
				if (BN_bn2binpad(r, raw, 32) == 32 && BN_bn2binpad(s, raw + 32, 32) == 32) {
					result = signing_input + "." + base64url(raw, 64);
				}
				ECDSA_SIG_free(sig);
			}
		}
	}
	EVP_MD_CTX_free(ctx);
	EVP_PKEY_free(key);
	return result;
}

// --- urls + parsing ---

static string cleanStorefront(const string& sf) {
	string out;
	for (char c : sf) if (isalpha(static_cast<unsigned char>(c))) out += static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return out.size() == 2 ? out : "us";
}

string AppleMusic::isrcLookupUrl(const string& storefront, const vector<string>& isrcs) {
	string list;
	for (auto& i : isrcs) list += (list.empty() ? "" : ",") + i;
	return APPLE_API + cleanStorefront(storefront) + "/songs?filter%5Bisrc%5D=" + list;
}

string AppleMusic::searchUrl(const string& storefront, const string& term, int limit) {
	char* q = curl_easy_escape(nullptr, term.c_str(), static_cast<int>(term.size()));
	string url = APPLE_API + cleanStorefront(storefront) + "/search?types=songs&limit=" + to_string(limit)
		+ "&term=" + (q ? q : "");
	curl_free(q);
	return url;
}

static string str(const crow::json::rvalue& o, const char* k) {
	return (o.t() == crow::json::type::Object && o.has(k) && o[k].t() == crow::json::type::String) ? string(o[k].s()) : "";
}

static AppleSong songFromJson(const crow::json::rvalue& item) {
	AppleSong s;
	s.id = str(item, "id");
	if (!item.has("attributes")) return s;
	const auto& a = item["attributes"];
	s.name = str(a, "name");
	s.artists = str(a, "artistName");
	s.album = str(a, "albumName");
	s.url = str(a, "url");
	s.isrc = str(a, "isrc");
	for (auto& c : s.isrc) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	if (a.has("durationInMillis") && a["durationInMillis"].t() == crow::json::type::Number) {
		s.duration_ms = a["durationInMillis"].i();
	}
	s.explicit_ = str(a, "contentRating") == "explicit";
	if (a.has("artwork")) {
		string tmpl = str(a["artwork"], "url"); // ".../{w}x{h}bb.jpg"
		for (auto [from, to] : {pair<string, string>{"{w}", "300"}, {"{h}", "300"}}) {
			size_t pos = tmpl.find(from);
			if (pos != string::npos) tmpl.replace(pos, from.size(), to);
		}
		s.image_url = tmpl;
	}
	return s;
}

static vector<AppleSong> songsFromData(const crow::json::rvalue& data) {
	vector<AppleSong> out;
	if (data.t() != crow::json::type::List) return out;
	for (auto& item : data) {
		if (item.t() != crow::json::type::Object) continue;
		AppleSong s = songFromJson(item);
		if (!s.id.empty()) out.push_back(std::move(s));
	}
	return out;
}

static void logApiError(const crow::json::rvalue& body) {
	if (body && body.t() == crow::json::type::Object && body.has("errors")) {
		cerr << "apple music api error: " << crow::json::wvalue(body["errors"]).dump() << endl;
	}
}

vector<AppleSong> AppleMusic::parseSongs(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return {};
	logApiError(body);
	return body.has("data") ? songsFromData(body["data"]) : vector<AppleSong>{};
}

vector<AppleSong> AppleMusic::parseSearch(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return {};
	logApiError(body);
	if (!body.has("results") || !body["results"].has("songs") || !body["results"]["songs"].has("data")) return {};
	return songsFromData(body["results"]["songs"]["data"]);
}

optional<string> AppleMusic::parseStorefront(const string& raw) {
	auto body = crow::json::load(raw);
	if (!body || body.t() != crow::json::type::Object) return nullopt;
	logApiError(body);
	if (!body.has("data") || body["data"].t() != crow::json::type::List || body["data"].size() == 0) return nullopt;
	string id = str(body["data"][0], "id");
	if (id.empty()) return nullopt;
	return id;
}

// --- fuzzy matching ---

static string lower(const string& s) {
	string out;
	for (char c : s) out += static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return out;
}

static string keepWords(const string& s) {
	string out;
	bool space = true;
	for (char c : s) {
		if (isalnum(static_cast<unsigned char>(c)) || (static_cast<unsigned char>(c) & 0x80)) { out += c; space = false; }
		else if (!space) { out += ' '; space = true; }
	}
	while (!out.empty() && out.back() == ' ') out.pop_back();
	return out;
}

// "Song (feat. X) - Remastered 2011" -> "song": services decorate titles differently
static string normalizeTitle(const string& title) {
	string t = lower(title);
	string out;
	int depth = 0;
	for (char c : t) {
		if (c == '(' || c == '[') depth++;
		else if ((c == ')' || c == ']') && depth > 0) depth--;
		else if (depth == 0) out += c;
	}
	size_t dash = out.find(" - ");
	if (dash != string::npos) out = out.substr(0, dash);
	for (const char* feat : {" feat. ", " feat ", " ft. "}) {
		size_t pos = out.find(feat);
		if (pos != string::npos) out = out.substr(0, pos);
	}
	return keepWords(out);
}

static set<string> words(const string& s) {
	set<string> out;
	stringstream ss(keepWords(lower(s)));
	for (string w; ss >> w;) if (w != "and") out.insert(w);
	return out;
}

static double editRatio(const string& a, const string& b) {
	if (a.empty() && b.empty()) return 1.0;
	vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
	for (size_t j = 0; j <= b.size(); j++) prev[j] = j;
	for (size_t i = 1; i <= a.size(); i++) {
		cur[0] = i;
		for (size_t j = 1; j <= b.size(); j++) {
			cur[j] = min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)});
		}
		swap(prev, cur);
	}
	return 1.0 - static_cast<double>(prev[b.size()]) / static_cast<double>(max(a.size(), b.size()));
}

double AppleMusic::similarity(const MatchQuery& q, const AppleSong& s) {
	double title = editRatio(normalizeTitle(q.name), normalizeTitle(s.name));

	// the primary artist's words should all appear in apple's artist string ("A & B")
	string primary = q.artists.substr(0, q.artists.find(','));
	set<string> want = words(primary), have = words(s.artists);
	double artist = 0.5;
	if (!want.empty()) {
		size_t hit = 0;
		for (auto& w : want) hit += have.count(w);
		artist = static_cast<double>(hit) / static_cast<double>(want.size());
	}

	double duration = 0.5;
	if (q.duration_ms > 0 && s.duration_ms > 0) {
		double diff = abs(static_cast<double>(q.duration_ms - s.duration_ms)) / 1000.0;
		duration = diff <= 2.0 ? 1.0 : diff >= 15.0 ? 0.0 : 1.0 - (diff - 2.0) / 13.0;
	}
	return 0.55 * title + 0.30 * artist + 0.15 * duration;
}

vector<optional<TrackMatch>> AppleMusic::match(const vector<MatchQuery>& queries, const string& storefront,
		const HttpGet& get, int fuzzy_budget) {
	vector<optional<TrackMatch>> out(queries.size());

	// 1. same recording: look every ISRC up, batched
	vector<string> isrcs;
	set<string> seen;
	for (auto& q : queries) {
		string i = q.isrc;
		for (auto& c : i) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
		if (!i.empty() && seen.insert(i).second) isrcs.push_back(i);
	}
	unordered_map<string, vector<AppleSong>> by_isrc;
	for (size_t start = 0; start < isrcs.size(); start += ISRC_BATCH) {
		vector<string> chunk(isrcs.begin() + start, isrcs.begin() + min(isrcs.size(), start + ISRC_BATCH));
		for (auto& s : parseSongs(get(isrcLookupUrl(storefront, chunk)))) by_isrc[s.isrc].push_back(std::move(s));
	}
	for (size_t i = 0; i < queries.size(); i++) {
		string key = queries[i].isrc;
		for (auto& c : key) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
		auto it = by_isrc.find(key);
		if (key.empty() || it == by_isrc.end() || it->second.empty()) continue;
		// one recording can sit on several releases; prefer the one that looks most like ours
		const AppleSong* best = &it->second[0];
		for (auto& s : it->second) if (similarity(queries[i], s) > similarity(queries[i], *best)) best = &s;
		out[i] = TrackMatch{*best, "isrc", 1.0};
	}

	// 2. closest by title / artist / duration for whatever the ISRC lookup missed
	for (size_t i = 0; i < queries.size() && fuzzy_budget > 0; i++) {
		if (out[i] || queries[i].name.empty()) continue;
		fuzzy_budget--;
		string primary = queries[i].artists.substr(0, queries[i].artists.find(','));
		auto candidates = parseSearch(get(searchUrl(storefront, queries[i].name + " " + primary, 5)));
		const AppleSong* best = nullptr;
		double best_score = 0.0;
		for (auto& s : candidates) {
			double score = similarity(queries[i], s);
			if (score > best_score) { best_score = score; best = &s; }
		}
		if (best && best_score >= FUZZY_THRESHOLD) out[i] = TrackMatch{*best, "fuzzy", best_score};
	}
	return out;
}

vector<TrackMatch> AppleMusic::candidates(const MatchQuery& q, const string& storefront, const HttpGet& get, size_t limit) {
	vector<TrackMatch> out;
	set<string> seen;
	auto byScore = [&](vector<AppleSong> songs) {
		vector<pair<double, AppleSong>> scored;
		for (auto& s : songs) scored.push_back({similarity(q, s), std::move(s)});
		stable_sort(scored.begin(), scored.end(), [](auto& a, auto& b) { return a.first > b.first; });
		return scored;
	};

	string isrc = q.isrc;
	for (auto& c : isrc) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	if (!isrc.empty()) {
		for (auto& [score, s] : byScore(parseSongs(get(isrcLookupUrl(storefront, {isrc}))))) {
			if (out.size() >= limit) break;
			if (s.isrc == isrc && seen.insert(s.id).second) out.push_back({s, "isrc", 1.0});
		}
	}
	if (out.size() < limit && !q.name.empty()) {
		string primary = q.artists.substr(0, q.artists.find(','));
		for (auto& [score, s] : byScore(parseSearch(get(searchUrl(storefront, q.name + " " + primary, 8))))) {
			if (out.size() >= limit) break;
			if (score < ALTERNATIVE_THRESHOLD || !seen.insert(s.id).second) continue;
			// a search hit carrying our ISRC is the same recording, whatever the score says
			bool same = !isrc.empty() && s.isrc == isrc;
			out.push_back({s, same ? "isrc" : "fuzzy", same ? 1.0 : score});
		}
	}
	return out;
}
