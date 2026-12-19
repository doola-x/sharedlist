# Deploying

```
git push prod main           # rebuild, restart, purge Cloudflare; output streams back
git push -o dev prod main    # same, and turn on Cloudflare development mode for 3h
```

`prod` is the server's checkout. Pushing updates its working tree
(`receive.denyCurrentBranch=updateInstead`), then `scripts/post-receive` runs
`scripts/deploy.sh`, which:

1. lists the new commits and warns about new files in `database/migrations` (apply those yourself)
2. builds `src/build.new` and swaps it in only if the build succeeds
3. restarts the systemd unit and waits for the API to answer on :18808 (shows the journal if not)
4. purges the Cloudflare cache, and with `-o dev` turns on development mode

A push is refused if the server checkout has local edits, so production never silently drifts
from git. `./scripts/deploy.sh --pull` on the server does the same by hand, pulling from GitHub.

## One-time setup

On the server, in the checkout:

```
git config receive.denyCurrentBranch updateInstead
git config receive.advertisePushOptions true
ln -s ../../scripts/post-receive .git/hooks/post-receive
```

`/etc/sharedlist/deploy.env` (mode 600, readable by the deploying user):

```
SHAREDLIST_UNIT=sharedlist
CF_API_TOKEN=...   # Zone > Cache Purge + Zone > Zone Settings > Edit
CF_ZONE_ID=...
```

Passwordless sudo for the restart, via `sudo visudo -f /etc/sudoers.d/sharedlist-deploy`
(arguments must match exactly):

```
<user> ALL=(root) NOPASSWD: /usr/bin/systemctl restart sharedlist, /usr/bin/journalctl -u sharedlist -n 30 --no-pager
```

On your machine:

```
git remote add prod sharedlist:/path/to/sharedlist
```
