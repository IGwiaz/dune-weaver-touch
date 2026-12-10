# Dune Weaver Touch: Dune Weaver Manager fork

This is [tuanchris/dune-weaver-touch](https://github.com/tuanchris/dune-weaver-touch)
with two additions for Dune Weaver Manager (a self-hosted Docker app):

- **Card sync.** A small HTTP API lets the Manager keep the panel's pattern
  card in step with the table over WiFi, so the TF card never has to come
  out: when patterns are added to or removed from the table, the Manager
  rewrites `patterns.json` and `previews/` on the card and tells Browse to
  reload.
- **Home** (since v0.1.7.2). A dashboard tab, built in the Manager's
  Dashboard page: lights, switches, scenes, sensors, weather, calendars (bin
  day), a clock and the table itself. The Manager talks to Home Assistant and
  works out every value; the panel draws what it is sent and posts taps back.
  The tab stays hidden until the Manager sends a dashboard, then opens the
  panel. Hold a dimmable light (or a blind or fan) for its slider; colour
  lights also get a colour wheel, eight colour presets and warm, neutral and
  cool whites (since v0.1.7.3), and a light that is on shows its colour.

- **Upside down** (since v0.1.7.3). Control > This screen > Upside down (or
  the Manager's Devices page) turns the picture and touch 180 degrees, for a
  panel mounted with its cable at the top. It applies at once and is kept.

- **Back to Home** (since v0.1.7.4). After a set time untouched (Control >
  This screen, or the Manager's Devices page; 2 minutes unless changed) the
  panel goes back to Home, when there is a dashboard and no dialog is open.
- **Alerts** (since v0.1.7.4). The Manager can put an alert over everything
  (from Home Assistant automations, a text helper, or its own API): a title,
  a message, up to three buttons and Dismiss. It wakes the screen; taps go
  back to the Manager, which tells Home Assistant.

Everything else is upstream, unchanged. Versions follow upstream with a fourth
number: `v0.1.7.1` is upstream `v0.1.7` plus the card API, `v0.1.7.2` adds
Home, `v0.1.7.3` its colour picker and upside-down mode, and `v0.1.7.4`
alerts and Back to Home, all on the same upstream release.

## The API

On the panel's existing web server (port 80, next to `/updatefw`):

| Route | What it does |
| --- | --- |
| `GET /dwm/info` | `{"api":2,"fw":"0.1.7.2","board":"crowpanel-adv-5","card":true,"manifest":true,"dash_rev":4,...}` |
| `GET /dwm/list` | Every tile name in `/previews` on the card |
| `POST /dwm/file?path=patterns.json` | Replace the manifest (raw body; must be a JSON array of paths) |
| `POST /dwm/file?path=previews/<name>.thr.bin` | Write one tile (raw body; exactly 45,000 bytes) |
| `DELETE /dwm/file?path=...` | Delete the manifest or one tile |
| `POST /dwm/reload` | Clear the tile cache and reload Browse |
| `POST /dwm/dash` | The whole Home dashboard (API 2): grid, tiles, what each shows, and the Manager's address |
| `POST /dwm/dash/values` | Only the tiles that changed; `409` asks for the whole dashboard instead |
| `POST /dwm/screen` | `{"flip": true/false}` upside-down mode (API 3) and/or `{"home_after": seconds}` Back to Home (API 4); `/dwm/info` reports both |
| `POST /dwm/alert` | Show an alert (`src/app/alert_msg.h` has the body), or `{"clear": true}` (API 4); `/dwm/info` reports `"alert"` |

Writes go to a `.tmp` file and are renamed into place, so Browse never reads a
half-written file. Nothing but the manifest and the tiles can be written (and
`dash.json`, the last dashboard, which only `/dwm/dash` writes).

Home's bodies are described in `src/app/dash.h`. The panel calls the Manager
back on two routes: `POST {manager}/api/dash/tap` (`{"tile","action":"tap"}`,
or `"level"` with a `value` of 0-100, `"color"` with `{"h":0-359,"s":0-100}`,
`"temp"` with kelvin), and `POST {manager}/api/dash/hello` when it has
a dashboard it can't vouch for: the copy it saved before a restart, or one the
Manager has gone quiet on (it sends an empty update at least once a minute;
after three minutes of silence the tiles dim). Until the Manager answers, the
tiles draw dimmed and the panel asks again, less often each time.

## What the fork changes

Kept deliberately small, so upstream releases merge cleanly:

- `src/net/dwm_api.c`, `src/net/dwm_api.h`: the API (new files).
- `src/app/dash.c`, `src/app/dash.h`, `src/ui/pages/page_home.c`,
  `src/net/dwm_client.c`, `src/net/dwm_client.h`: Home (new files).
- `src/board/display_flip.c`, `display_flip.h`: upside-down mode (new files):
  each whole frame is reversed in place just before it goes to the panel,
  and touch is turned to match. `display.c` hooks it in and turns touch,
  `main.c` applies the saved setting before the first frame, `settings.c`/`.h`
  keep it (`flip_180`), and `page_control.c` has its switch.
- `src/app/alert_msg.c`, `alert_msg.h` (new): the alert body; the popup is
  in `page_home.c`, taps go to `{manager}/api/alert/tap`. `screen_sleep.c`
  gains `screen_sleep_wake()` so an alert lights the screen.
- `ui.c`: the Back to Home idle timer; `page_control.c`: its chips;
  `settings.c`/`.h`: `home_after_s`.
- `src/ui/fonts/dash_*.c`, `tools/gen_dash_fonts.sh`: Home's icon, weather,
  clock and reading fonts (new files; the app's own fonts are untouched).
- `src/ui/ui.c`, `ui.h`: Home is the first tab (`UI_TAB_HOME`, so the other
  indices move up one) and `ui_set_tab_visible()` hides it until there is a
  dashboard.
- `src/net/ota.c`: registers the API; room for its routes
  (`max_uri_handlers`); **updates come from this fork's releases**, not
  upstream's, so a panel never updates itself back to a build without the API.
- `tools/fork_repo.py` (new, run by `platformio.ini`): names the repo the build
  came from (`$GITHUB_REPOSITORY` on GitHub Actions, else the `origin` remote).
- `tools/release_spec.py`: manifest links point at this repo.
- `src/ui/pages/page_browse.c`, `pages.h`: `page_browse_reload()`; Home's
  entry points.
- `src/CMakeLists.txt`, `sim/CMakeLists.txt`: build the new files.
- `sim/main_sim.c`: feeds Home from `dash-*.req` files and takes scripted
  taps (`tap.req`), so the desktop sim can be driven by a real Manager;
  `fb.req` dumps the next frame as sent to the panel (`fb.raw`), and
  `DWT_SIM_FLIP=1` starts upside down. `sim/lv_conf.h` renders FULL frames,
  as the panel does.
- `.github/workflows/sync-upstream.yml` (new): keeps the fork current.
- `tests/host/` (new): a host test for the API.
- `version.txt`: upstream's version plus `.N`.

## Testing

`tests/host/run.sh` builds `dwm_api.c` and `dash.c` with the computer's own C
compiler against stand-ins for ESP-IDF and runs every route against a temp
folder playing the card: what is accepted, what is refused (wrong sizes, paths
outside the card, broken manifests, dashboards that don't fit the grid) and
what lands on disk, plus the dashboard's restart and 409 handshake.

Home in the desktop sim, driven by the real Manager: run the Manager's fakes
(`sim/fake_ha.py`, `sim/fake_table.py`) and its `sim/fake_panel.py` with
`FAKE_PANEL_RELAY=/tmp/dwm`, point the Manager at them, then start the sim with
`DWT_SIM_SHOT_DIR=/tmp/dwm`. The sim draws what the Manager sends and its taps
go back to the Manager; `echo "104 207 80" > /tmp/dwm/tap.req` taps at
(104, 207) for 80 ms (hold 900 ms for a long press), and
`python3 sim/shot.py out.png --dir /tmp/dwm` takes a screenshot.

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
