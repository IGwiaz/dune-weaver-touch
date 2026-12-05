# Dune Weaver Touch: Dune Weaver Manager fork

This is [tuanchris/dune-weaver-touch](https://github.com/tuanchris/dune-weaver-touch)
with one addition: a small HTTP API that lets
Dune Weaver Manager (a self-hosted Docker app) keep the
panel's pattern card in step with the table over WiFi. With it, the TF card
never has to come out of the panel: when patterns are added to or removed from
the table, the manager rewrites `patterns.json` and `previews/` on the card and
tells Browse to reload.

Everything else is upstream, unchanged. Versions follow upstream with a fourth
number: `v0.1.7.1` is upstream `v0.1.7` plus this API, and `v0.1.7.2` would be
a fork-only fix on top of the same upstream release.

## The API

On the panel's existing web server (port 80, next to `/updatefw`):

| Route | What it does |
| --- | --- |
| `GET /dwm/info` | `{"api":1,"fw":"0.1.7.1","board":"crowpanel-adv-5","card":true,"manifest":true,...}` |
| `GET /dwm/list` | Every tile name in `/previews` on the card |
| `POST /dwm/file?path=patterns.json` | Replace the manifest (raw body; must be a JSON array of paths) |
| `POST /dwm/file?path=previews/<name>.thr.bin` | Write one tile (raw body; exactly 45,000 bytes) |
| `DELETE /dwm/file?path=...` | Delete the manifest or one tile |
| `POST /dwm/reload` | Clear the tile cache and reload Browse |

Writes go to a `.tmp` file and are renamed into place, so Browse never reads a
half-written file. Nothing but the manifest and the tiles can be written.

## What the fork changes

Kept deliberately small, so upstream releases merge cleanly:

- `src/net/dwm_api.c`, `src/net/dwm_api.h`: the API (new files).
- `src/net/ota.c`: registers the API; room for its routes
  (`max_uri_handlers`); **updates come from this fork's releases**, not
  upstream's, so a panel never updates itself back to a build without the API.
- `tools/fork_repo.py` (new, run by `platformio.ini`): names the repo the build
  came from (`$GITHUB_REPOSITORY` on GitHub Actions, else the `origin` remote).
- `tools/release_spec.py`: manifest links point at this repo.
- `src/ui/pages/page_browse.c`, `pages.h`: `page_browse_reload()`.
- `src/CMakeLists.txt`: builds `dwm_api.c`.
- `.github/workflows/sync-upstream.yml` (new): keeps the fork current.
- `tests/host/` (new): a host test for the API.
- `version.txt`: upstream's version plus `.N`.

## Testing

`tests/host/run.sh` builds `dwm_api.c` with the computer's own C compiler
against stand-ins for ESP-IDF and runs every route against a temp folder
playing the card: what is accepted, what is refused (wrong sizes, paths
outside the card, broken manifests) and what lands on disk.

## Staying current with upstream

`.github/workflows/sync-upstream.yml` runs every day (and on demand from the
Actions tab). When upstream publishes a new release it merges it, sets
`version.txt` to `<upstream>.1`, test-builds the CrowPanel firmware, tags the
release and starts the Release workflow, which publishes the images exactly as
upstream does. If the merge needs a human (upstream changed one of the lines
above) or the build fails, nothing is published and an issue is opened.

GitHub pauses scheduled workflows in a repo with no activity for 60 days and
emails you when it does: open the Actions tab and re-enable "Sync with
upstream" (or run it by hand) to carry on.

Dune Weaver Manager's **Update** button installs the newest release from this
fork onto the panel (`POST /updatefw`); the panel's own "check for updates"
reads the same releases.

## Releasing by hand

```sh
echo 0.1.7.2 > version.txt
git commit -am "Fork fix: ..."
git tag -a v0.1.7.2 -m "Dune Weaver Touch v0.1.7.2 (Dune Weaver Manager fork)"
git push origin main v0.1.7.2
```

The tag starts the Release workflow (`RELEASING.md` has the details).
