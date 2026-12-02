#!/usr/bin/env bash
# Builds and runs the backend tests. From the repo root: ./tests/run.sh
# With APPLE_MUSIC_TEAM_ID / _KEY_ID / _PRIVATE_KEY_PATH exported (the same values as the
# API's systemd unit), test_apple also does a live round trip against the Apple Music catalog.
set -euo pipefail
cd "$(dirname "$0")/.."

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

flags=(-std=c++20 -Wno-deprecated-declarations -I src/include)
libs=(-lcrypto -lcurl)
if [[ "$(uname)" == "Darwin" ]] && command -v brew >/dev/null; then
	prefix=$(brew --prefix)
	flags+=(-I "$prefix/include" -I "$(brew --prefix openssl)/include" -L "$(brew --prefix openssl)/lib")
fi
# the server links a bundled sqlite object on linux; use it when present, else the system lib
if [[ -f src/include/sqlite3.o ]]; then sqlite=(src/include/sqlite3.o); else sqlite=(-lsqlite3); fi

echo "== test_actions"
services=(src/music_service.cpp src/spotify_service.cpp src/apple_music.cpp)
g++ "${flags[@]}" -o "$out/test_actions" tests/test_actions.cpp src/sharedlist.cpp src/actions.cpp \
	src/dal.cpp src/http_client.cpp "${services[@]}" "${sqlite[@]}" "${libs[@]}"
"$out/test_actions" database/schema.sql | grep -v '^created sharedlist'

echo "== test_accounts"
g++ "${flags[@]}" -o "$out/test_accounts" tests/test_accounts.cpp src/user.cpp src/crypto.cpp \
	src/dal.cpp src/http_client.cpp "${services[@]}" "${sqlite[@]}" "${libs[@]}"
"$out/test_accounts" database/schema.sql

echo "== test_services"
g++ "${flags[@]}" -o "$out/test_services" tests/test_services.cpp src/http_client.cpp "${services[@]}" "${libs[@]}"
"$out/test_services"

echo "== test_apple"
g++ "${flags[@]}" -o "$out/test_apple" tests/test_apple.cpp src/http_client.cpp "${services[@]}" "${libs[@]}"
set +e
output=$("$out/test_apple" 2>&1)
status=$?
set -e
# drop the config banner and the api-error line the error-response fixture triggers
grep -v -e '^apple music: ' -e '^apple music api error' <<<"$output" || true
exit $status
