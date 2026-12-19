#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>
#include <unordered_map>
#include <curl/curl.h>
#include "include/music_service.hpp"
#include "include/models.hpp"

using namespace std;

HttpFn httpVia(const HttpClient& client) {
	return [&client](const HttpRequest& r) {
		return client.request(r.url, r.method, r.body, r.basic_user, r.basic_pass, r.bearer, r.headers);
	};
}

string CatalogTrack::key() const { return trackKey(isrc, service, id); }

string CatalogTrack::artistNames() const {
	string out;
	for (size_t i = 0; i < artists.size(); i++) out += (i ? ", " : "") + artists[i];
	return out;
}

bool pickable(const CatalogPlaylist& p, const string& account_id) {
	if (!p.editable) return false;
	if (!p.owner_id.empty() && p.owner_id != account_id) return false; // unknown account_id: can't confirm, so no
	return !p.image_url.empty() && p.image_width > 0 && p.image_width == p.image_height;
}

MusicService* ServiceRegistry::add(unique_ptr<MusicService> service) {
	services.push_back(std::move(service));
	return services.back().get();
}

MusicService* ServiceRegistry::get(const string& name) const {
	for (auto& s : services) if (s->name() == name) return s.get();
	return nullptr;
}

vector<MusicService*> ServiceRegistry::all() const {
	vector<MusicService*> out;
	for (auto& s : services) out.push_back(s.get());
	return out;
}

string jsonStr(const crow::json::rvalue& obj, const char* key) {
	if (obj.t() != crow::json::type::Object || !obj.has(key) || obj[key].t() != crow::json::type::String) return "";
	return obj[key].s();
}

long long jsonInt(const crow::json::rvalue& obj, const char* key, long long fallback) {
	if (obj.t() != crow::json::type::Object || !obj.has(key) || obj[key].t() != crow::json::type::Number) return fallback;
	return obj[key].i();
}

string urlEscape(const string& s) {
	char* e = curl_easy_escape(nullptr, s.c_str(), static_cast<int>(s.size()));
	string out = e ? e : "";
	curl_free(e);
	return out;
}

// --- similarity: services decorate titles differently, so compare what's left ---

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

// "Song (feat. X) - Remastered 2011" -> "song"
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

double similarity(const CatalogTrack& q, const CatalogTrack& c) {
	double title = editRatio(normalizeTitle(q.name), normalizeTitle(c.name));

	// the query's primary artist should appear among the candidate's artists. a service may
	// list one combined artist ("A & B") or several ("A", "B"); words cover both.
	set<string> want = words(q.artists.empty() ? "" : q.artists[0]);
	set<string> have = words(c.artistNames());
	double artist = 0.5;
	if (!want.empty()) {
		size_t hit = 0;
		for (auto& w : want) hit += have.count(w);
		artist = static_cast<double>(hit) / static_cast<double>(want.size());
	}

	double duration = 0.5;
	if (q.duration_ms > 0 && c.duration_ms > 0) {
		double diff = abs(static_cast<double>(q.duration_ms - c.duration_ms)) / 1000.0;
		duration = diff <= 2.0 ? 1.0 : diff >= 15.0 ? 0.0 : 1.0 - (diff - 2.0) / 13.0;
	}
	return 0.55 * title + 0.30 * artist + 0.15 * duration;
}

static string upper(string s) {
	for (auto& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	return s;
}

static string searchTerm(const CatalogTrack& q) {
	return q.name + (q.artists.empty() ? "" : " " + q.artists[0]);
}

vector<Match> candidates(MusicService& target, const CatalogTrack& q, const string& region, size_t limit) {
	vector<Match> out;
	set<string> seen;
	auto byScore = [&](vector<CatalogTrack> tracks) {
		vector<pair<double, CatalogTrack>> scored;
		for (auto& t : tracks) scored.push_back({similarity(q, t), std::move(t)});
		stable_sort(scored.begin(), scored.end(), [](auto& a, auto& b) { return a.first > b.first; });
		return scored;
	};

	string isrc = upper(q.isrc);
	if (!isrc.empty()) {
		for (auto& [score, t] : byScore(target.lookupIsrcs({isrc}, region))) {
			if (out.size() >= limit) break;
			if (upper(t.isrc) == isrc && seen.insert(t.id).second) out.push_back({t, "isrc", 1.0});
		}
	}
	if (out.size() < limit && !q.name.empty()) {
		for (auto& [score, t] : byScore(target.search(searchTerm(q), 8, region))) {
			if (out.size() >= limit) break;
			if (score < ALTERNATIVE_THRESHOLD || !seen.insert(t.id).second) continue;
			// a search hit carrying our ISRC is the same recording, whatever the score says
			bool same = !isrc.empty() && upper(t.isrc) == isrc;
			out.push_back({t, same ? "isrc" : "fuzzy", same ? 1.0 : score});
		}
	}
	return out;
}

vector<optional<Match>> matchOn(MusicService& target, const vector<CatalogTrack>& tracks,
		const string& region, int fuzzy_budget) {
	vector<optional<Match>> out(tracks.size());

	// 1. same recording: every ISRC in one lookup (the service batches as it needs to)
	vector<string> isrcs;
	set<string> seen;
	for (auto& t : tracks) {
		string i = upper(t.isrc);
		if (!i.empty() && seen.insert(i).second) isrcs.push_back(i);
	}
	unordered_map<string, vector<CatalogTrack>> by_isrc;
	if (!isrcs.empty()) {
		for (auto& t : target.lookupIsrcs(isrcs, region)) by_isrc[upper(t.isrc)].push_back(std::move(t));
	}
	for (size_t i = 0; i < tracks.size(); i++) {
		auto it = by_isrc.find(upper(tracks[i].isrc));
		if (tracks[i].isrc.empty() || it == by_isrc.end() || it->second.empty()) continue;
		// one recording can sit on several releases; prefer the one that looks most like ours
		const CatalogTrack* best = &it->second[0];
		for (auto& t : it->second) if (similarity(tracks[i], t) > similarity(tracks[i], *best)) best = &t;
		out[i] = Match{*best, "isrc", 1.0};
	}

	// 2. closest by title / artist / duration for whatever the lookup missed
	for (size_t i = 0; i < tracks.size() && fuzzy_budget > 0; i++) {
		if (out[i] || tracks[i].name.empty()) continue;
		fuzzy_budget--;
		const CatalogTrack* best = nullptr;
		double best_score = 0.0;
		auto found = target.search(searchTerm(tracks[i]), 5, region);
		for (auto& t : found) {
			double score = similarity(tracks[i], t);
			if (score > best_score) { best_score = score; best = &t; }
		}
		if (best && best_score >= FUZZY_THRESHOLD) out[i] = Match{*best, "fuzzy", best_score};
	}
	return out;
}
