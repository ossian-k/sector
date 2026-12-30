# AGENTS.md — `sector`

## Project overview

Sector logs GPS and motion data from a group of cars, encrypts it on the
device, and syncs it to the cloud. The web app draws the result on a map,
with corner-by-corner comparisons and leaderboards.

- **Firmware** (`src/embedded`, C++/Arduino via PlatformIO): runs on each
  car's ESP32-C3 Super Mini, logs GPS (10 Hz, u-blox M10050) and IMU (50 Hz,
  Bosch BMI160), encrypts hourly log files with AES-128-GCM, and syncs them
  to the cloud over WiFi at boot, plus continuously while driving via an
  ESP-NOW relay to a dedicated always-on gateway node.
- **Backend** (`src/worker`, Cloudflare Workers/R2/Queues/D1): accepts
  challenge/session/commit uploads, decrypts and parses closed log files, and
  writes rows into D1, which is then synced into MotherDuck (cloud DuckDB).
- **Web app** (`src/web`, Cloudflare Pages, vanilla JS + MapLibre GL): reads
  from MotherDuck via a `/query` proxy and renders tracks, corners, and
  leaderboards.

Full architecture diagram, stack table, hardware pinout, boot sequence,
endpoint list, and data format are in [README.md](README.md) — read that
first for anything not covered here.

The ESP-NOW relay is what the committed code does, but its planned replacement
is [SLATE_WIFI_GATEWAY.md](SLATE_WIFI_GATEWAY.md) (not built yet).
[archive/README.md](archive/README.md) says which archived docs still apply.

## Build and test commands

**Firmware** (from repo root, requires [PlatformIO](https://platformio.org/)):

```bash
pio run --target upload                # flash default env
pio run -e <car-env> --target upload    # flash a specific car
pio run -e gps_runtime_full             # build car firmware
pio run -e gateway                      # build gateway firmware
pio test -e native                      # host-side firmware test suite
```

**Worker** (from `src/worker`):

```bash
npm test           # node --test
wrangler dev        # local dev server
wrangler deploy      # deploy
```

**Web app** (from `src/web`, no build step):

```bash
wrangler pages dev   # local dev, reads the SYNC_WORKER binding from wrangler.toml
```

See [README.md](README.md#deploy) for one-off resource creation, secrets, and
D1 schema deploy steps.

## Ways of working

- **D1 schema: one master file, no migrations tooling.**
  `src/worker/d1/schema.sql` is the single source of truth for the D1 schema
  — there is no `src/worker/migrations/` folder and no `wrangler d1
  migrations`. Same pattern for MotherDuck: `src/worker/motherduck/motherduck_schema.sql`
  is the target-shape document. On a schema change, edit the `.sql` file to
  describe the new desired end state, but **don't execute the change against
  the live database yourself** — the user applies the delta by hand through
  the D1/MotherDuck web console and verifies it there. Don't recreate a
  numbered-migrations pattern or point `wrangler.toml` back at a migrations
  directory. See [MEMORY.md](MEMORY.md#d1-schema-workflow-decided-2026-08-14)
  for the full reasoning and the idempotency caveats.
- **Finished/rejected TODO items move to `archive/`.** [TODO.md](TODO.md)
  should only ever list open work. When an item is done or rejected, move it
  (and its associated plan file, if it has one — e.g. `FOO_PLAN.md`) out of
  the repo root/`TODO.md` and into [`archive/`](archive/), rather than
  deleting it or leaving it checked off in place. Archived plans stay
  citable as historical/design-of-record context; TODO.md itself says as
  much at the top.

## Testing instructions

- `pio test -e native` is the firmware suite: **168 cases, 19 suites** as of
  2026-08-18. If a run reports fewer suites than that (not just fewer
  passes), the `.pio/build/native` tree is stale — `rm -rf .pio/build/native`
  and rerun before trusting any failures it reports.
- `cd src/worker && npm test` is the Worker suite (Node's built-in test
  runner, `node --test`).
- There's no linter or formatter configured for either language — match the
  style of the surrounding code in whatever file you're editing.

## Security considerations

- **Never commit secrets.** `platformio.local.ini`, `.env`, and
  `provisioning/nvs_<car>.csv` (device WiFi credentials + AES key) must stay
  out of git — copy from the checked-in `.example` files locally instead.
- **Device AES keys** encrypt log files end-to-end and are the only thing
  that lets the ingest consumer decrypt a device's uploads (`device_keys` in
  D1). Losing or leaking one is equivalent to leaking that car's raw log
  data; rotating one requires re-provisioning the device's NVS.
- **`/query` executes caller-supplied SQL** and is gated only by
  `X-Query-Password` plus a read-only MotherDuck service-account share (the
  database itself refuses writes — see README's "Read-only analytics
  access"). Don't add features that call `/query` with anything other than
  the fixed password header, and don't loosen the share to read/write.
- **Gateway relay is deny-by-default.** A gateway can only upload on behalf
  of cars explicitly listed in D1 `gateway_sources`; the Worker rejects
  missing, mismatched, or unassigned `source_device_id`/`content_key_device_id`
  pairs. Don't relax this check.
- **Presigned R2 upload URLs expire in 15 minutes**, and `/sync/commit`
  verifies each uploaded object's existence and size before queuing ingest —
  don't bypass that verification when touching the commit path.
- This repo's git history was rewritten once (2026-07-22) to scrub a local
  Windows username and a real device ID that had leaked into docs. Never
  commit absolute local filesystem paths or real device identifiers —
  use repo-relative paths and placeholder device IDs (e.g. `example-car`).
