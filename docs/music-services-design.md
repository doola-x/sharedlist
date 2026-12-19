# Music services in the C++ API: design proposal (for review)

Status: implemented (the refactor below; Apple library import and Apple-default search are the
next steps). Decisions taken: runtime interface for dispatch with templates only for shared
mechanics, per-service id columns kept, refactor done before new Apple features. Covers how Spotify and Apple Music (and any later service)
share one implementation instead of parallel ones. Phase 2 product decisions it assumes:

- users can link both services; a per-user setting picks the default for search and playback
- tracks with no version on your service are shown greyed out (not hidden)
- playlist import covers your own library playlists only

## Where things are today

Spotify logic is spread across three places:

- `Sharedlist`: `fetchSpotifyTracks`, `searchSpotify`, `parseSpotifySearch`, `fetchSpotifyPlaylistMeta`
- `User`: `getValidAccessToken` (Spotify's refresh flow)
- routes: `/spotify_signin`, `/sso_callback`, `/spotify_playlists`, `/spotify_token`

Phase 1 added Apple as its own island (`apple_music.cpp`) with an `AppleSong` struct that mirrors
`SharedlistTrackModel`, and matching code that only works in one direction (Spotify → Apple).

## Templates or a shared interface

**The main dispatch has to be a runtime interface.** Which service to use is decided per request
(the user's setting, what's configured), and templates pick types at compile time. Templating the
core would push `if (service == "apple")` branches into every caller, which is the duplication we
want to remove. So: an abstract `MusicService`, implemented by `SpotifyService` and
`AppleMusicService`.

**Templates for the shared machinery**, where the code is identical except for types:

- `fetchAllPages<Item>(get, first_url, next_url_of, items_of)`: Spotify and Apple both paginate
  through a "next" link; the loop is currently hand-written twice.
- typed JSON field readers, replacing the `jsonString` / `str` / `num` helpers duplicated across
  three files.

## Structure

```cpp
// music_service.hpp: the one shape every service fills in
struct CatalogTrack {            // replaces SharedlistTrackModel + AppleSong
	string service, id, isrc, name, album, album_id, image_url, url, release_date;
	vector<string> artists;
	long long duration_ms = 0;
	bool explicit_ = false;
	string key() const;          // isrc:… or <service>:<id>
};
struct CatalogPlaylist { string service, id, name, description, image_url, owner, snapshot; };
struct UserAuth { string token; string region; };   // a user's credentials for one service

class MusicService {
public:
	virtual string name() const = 0;                 // "spotify" | "apple"
	virtual bool configured() const = 0;
	// catalog: app-level credentials, no user needed (Spotify app token / Apple developer token)
	virtual vector<CatalogTrack> search(const string& q, int limit, const string& region) = 0;
	virtual vector<CatalogTrack> lookupIsrcs(const vector<string>& isrcs, const string& region) = 0;
	// a user's library: needs their token
	virtual vector<CatalogPlaylist> playlists(const UserAuth&) = 0;
	virtual vector<CatalogTrack> playlistTracks(const UserAuth&, const string& playlist_id) = 0;
	// keep a stored user link valid (Spotify refreshes; Apple can't, the user re-links)
	virtual optional<ServiceLink> refresh(const ServiceLink&) = 0;
};

// written once, works in both directions
vector<optional<Match>> matchOn(MusicService& target, const vector<CatalogTrack>& tracks,
	const string& region, int fuzzy_budget);
double similarity(const CatalogTrack& a, const CatalogTrack& b);
```

- Phase 1's ISRC-then-fuzzy matching becomes `matchOn`, which only uses `target.lookupIsrcs` and
  `target.search`, so Spotify users get Apple matches and Apple users get Spotify matches from
  the same code.
- **HTTP is injected** (`HttpGet`, as in phase 1), so both services test against fakes the same way.
- **Accounts:** a `service_links(user_id, service, access_token, refresh_token, expires_at, region,
  display_name, image_url, …)` table replaces `tokens` + `spotify_profiles`; `users.default_service`
  holds the setting. One `Accounts::auth(user, service)` handles refresh for any service through
  `service.refresh()`.
- **A registry** (`services.get("apple")`, `services.linkedFor(user)`) lives in the request
  middleware where the `apple` instance is now.
- **Routes become generic:**
  - `/search` searches your default service only (no cross-service calls: matching every result
    made search slow)
  - `POST /tracks/match` runs `matchOn` for one track against every other configured service,
    lazily, when the track is added; same-recording ids are stored so repeats are free
  - `/playlists` lists playlists from all your linked services
  - creating a sharedlist takes `{service, playlist_id}`; sync is `playlistTracks()`
  - `/spotify_playlists` and `/spotify_token` go away (or stay as thin aliases while the
    frontend moves over)

## Open choice: per-service id columns or a table

Tracks keep `spotify_id` / `apple_id` columns behind one whitelisted
`setServiceId(key, service, id)`. A `track_service_ids` table would let new services drop in
without schema changes, but with two services the columns keep queries simpler.
**Recommendation: keep the columns.**

## What it means for existing code

- `Sharedlist` stops knowing about Spotify: it keeps lists, members, actions and suggestions,
  and receives `CatalogTrack`s from whichever service.
- `User` stops knowing about Spotify tokens.
- `apple_music.cpp` becomes `AppleMusicService`; its token signing, parsing and fuzzy scoring
  move over mostly as-is, and its matching moves into the shared `matchOn`.
- Spotify sign-in, existing tests and every route's behaviour stay the same; tests are rewritten
  around the interface with each service run against its own fake.
- Migration `010` moves `tokens` + `spotify_profiles` into `service_links` and adds
  `users.default_service`.

## Needs the Apple key vs not

Not needed: the refactor above, Spotify's app-level token and ISRC lookup, per-service token
storage, the frontend player split. Needs the key to confirm (can be built against fakes like
phase 1): Apple Music sign-in, user-token calls, MusicKit playback.

## Questions for review

1. Runtime interface for dispatch, templates only for pagination / JSON helpers: agreed?
2. Keep per-service id columns rather than a `track_service_ids` table?
3. Order: refactor first (no behaviour change, tests green), then phase 2 features?
