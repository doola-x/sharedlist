#!/usr/bin/env bash
# Rebuild, restart and purge Cloudflare, on the server. Usually run by the post-receive hook
# (scripts/post-receive) when you `git push prod main`; can also be run by hand:
#   ./scripts/deploy.sh                # rebuild what's checked out
#   ./scripts/deploy.sh --pull         # git pull first
#   ./scripts/deploy.sh --dev          # also turn on Cloudflare development mode (3h)
#   ./scripts/deploy.sh --from <sha>   # report the commits and new migrations since <sha>
#
# Settings come from the environment or /etc/sharedlist/deploy.env:
#   SHAREDLIST_UNIT  systemd unit to restart (default: sharedlist)
#   CF_API_TOKEN     token with Zone > Cache Purge and Zone > Zone Settings > Edit
#   CF_ZONE_ID       the zone's id (Cloudflare dashboard, Overview page, right column)
# Without the Cloudflare values the purge is skipped with a warning.
# Needs passwordless sudo for `systemctl restart $SHAREDLIST_UNIT` (and `journalctl`, which is
# only used to show logs when the restart fails).
set -euo pipefail
cd "$(dirname "$0")/.."

[[ -f /etc/sharedlist/deploy.env ]] && source /etc/sharedlist/deploy.env
unit=${SHAREDLIST_UNIT:-sharedlist}
port=18808

pull=0 dev=0 from=
while (( $# )); do
	case $1 in
		--pull) pull=1 ;;
		--dev) dev=1 ;;
		--from) from=${2:?--from needs a commit}; shift ;;
		*) echo "unknown option: $1" >&2; exit 2 ;;
	esac
	shift
done

step() { printf '\n== %s\n' "$*"; }

if (( pull )); then
	step "pull"
	from=$(git rev-parse HEAD)
	git pull --ff-only
fi

# a brand-new branch arrives with an all-zero old sha; there's nothing to compare against
if [[ -n $from && $from != *[!0]* ]]; then from=; fi
if [[ -n $from ]]; then
	step "changes"
	if [[ $from == "$(git rev-parse HEAD)" ]]; then
		echo "no new commits"
	else
		git log --oneline "$from..HEAD"
		new_migrations=$(git diff --name-only --diff-filter=A "$from" HEAD -- database/migrations)
		if [[ -n $new_migrations ]]; then
			echo
			echo "!! new migrations, apply them before testing:"
			echo "$new_migrations" | sed 's/^/   /'
		fi
	fi
fi

step "build"
# build next to the live binary and swap only on success, so a compile error leaves the
# running server untouched
(cd src && g++ -o build.new *.cpp include/sqlite3.o -I include -lcrypto -lcurl -std=c++20)
mv src/build.new src/build
echo "built src/build"

step "restart $unit"
sudo -n systemctl restart "$unit"
code=000
for _ in {1..20}; do
	code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$port/me" || true)
	[[ $code != 000 ]] && break
	sleep 0.5
done
if [[ $code == 000 ]]; then
	echo "!! server isn't answering on :$port; last log lines:" >&2
	sudo -n journalctl -u "$unit" -n 30 --no-pager >&2 || echo "(couldn't read the journal)" >&2
	exit 1
fi
echo "up (GET /me -> $code)"

step "cloudflare"
if [[ -z ${CF_API_TOKEN:-} || -z ${CF_ZONE_ID:-} ]]; then
	echo "!! CF_API_TOKEN / CF_ZONE_ID not set, skipping purge"
else
	cf() {
		local method=$1 path=$2 body=$3 out
		out=$(curl -s -X "$method" "https://api.cloudflare.com/client/v4/zones/$CF_ZONE_ID/$path" \
			-H "Authorization: Bearer $CF_API_TOKEN" -H "Content-Type: application/json" --data "$body")
		if [[ $out == *'"success":true'* ]]; then return 0; fi
		echo "!! cloudflare $path failed: $out" >&2
		return 1
	}
	cf POST purge_cache '{"purge_everything":true}' && echo "cache purged"
	if (( dev )); then
		cf PATCH settings/development_mode '{"value":"on"}' && echo "development mode on (3h)"
	fi
fi

step "deployed $(git log -1 --format='%h %s')"
