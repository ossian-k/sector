# AGENTS.md

## Project overview

Sector logs GPS and motion data from a group of cars, encrypts it on the
device, and syncs it to the cloud. A web app draws the result on a map, with
corner-by-corner comparisons and leaderboards.

- `src/embedded`: firmware (C++/Arduino, PlatformIO, ESP32-C3). Logs GPS at
  10 Hz and IMU at 50 Hz to encrypted files on SD. Uploads closed files over
  WiFi at boot only; the radio is off while logging.
- `src/worker`: backend (Cloudflare Workers, R2, Queues, D1). Accepts uploads,
  decrypts and parses them into D1, then syncs D1 into MotherDuck (cloud
  DuckDB).
- `src/web`: web app (Cloudflare Pages, vanilla JS, MapLibre GL, no build
  step). Reads MotherDuck through a `/query` proxy.
- `test`, `stubs`: host-side firmware tests and their Arduino/SD stand-ins.

Where to look next:

- [wiki/Specification.md](wiki/Specification.md): pinout, boot sequence, record
  format, endpoints.
- [wiki/Deployment.md](wiki/Deployment.md): cloud resources, secrets, read-only
  query access.
- `MEMORY.md`: past decisions, the reasons for them, and gotchas. Read the
  relevant section before changing sync, storage, the record format, sdkconfig
  or the MotherDuck macros.
- `TODO.md`: open work. `archive/README.md`: which archived plans still apply.
- `SLATE_WIFI_GATEWAY.md`: planned upload-while-driving design, not built. It
  replaces the ESP-NOW relay, removed 2026-12-30 (git tag
  `espnow-relay-final`).

`MEMORY.md`, `TODO.md`, `SLATE_WIFI_GATEWAY.md` and `archive/` are gitignored
working notes. They may be missing from a fresh clone, so don't link to them
from `README.md`.

## Build and test commands

Firmware, from the repo root:

```bash
pio test -e native                     # host-side test suite
pio run -e gps_runtime_full            # compile the car firmware
pio run -e <car-env> --target upload   # flash a car
```

Always pass `-e`. There is no default environment, so a bare `pio run` builds
all of them.

Worker, from `src/worker`:

```bash
npm install
npm test
npx wrangler dev       # local dev server
npx wrangler deploy    # deploys to production
```

Web app, from `src/web`, using the Worker's copy of Wrangler:

```bash
npx --prefix ../worker wrangler pages dev   # needs `wrangler dev` running for /query
```

## Working with subagents

- Use subagents where possible, especially for research, codebase searches,
  reviews and independent pieces of work that can run in parallel.
- Give each one a self-contained brief, and check its result before relying on
  it.
- Don't let two agents edit the same files at once.

## Code style

- No linter or formatter is configured. Match the surrounding code.
- The web app stays vanilla JS with no build step.

## Testing instructions

- Run `pio test -e native` after firmware changes and `npm test` after Worker
  changes. Both must pass.
- The firmware run must report one suite per `test/test_*` directory. If suites
  are missing, `.pio/build/native` is stale: delete that directory and rerun
  before trusting any failure it reports.
- After changing the orientation macros in `motherduck_macros.sql`, run
  `tools/check_orientation_epochs.py`. Its docstring has the command.
- `sdkconfig.defaults` edits do nothing for an environment whose
  `sdkconfig.<env>` already exists. Delete that file and rebuild.

## D1 schema workflow

- `src/worker/d1/schema.sql` is the single source of truth for D1, and
  `src/worker/motherduck/motherduck_schema.sql` is the same for MotherDuck. On a
  schema change, edit the file to describe the new end state.
- **Only apply a change to a live database with the user's direct permission for
  that change.** Otherwise the user applies the delta by hand in the web console.
- Don't create numbered migration files or set `migrations_dir` in
  `wrangler.toml`.
- Never replay `schema.sql` against a provisioned database.

## Documentation

- `README.md`: short, for human contributors. Reference detail goes in `wiki/`.
- `AGENTS.md`: instructions agents need on every task. Keep it lean.
- `MEMORY.md`: decisions with their reasons, dead ends and gotchas. Add what you
  learn there, dated, and update an existing section rather than duplicating it.
- `TODO.md` lists open work only. When an item is done or rejected, move it and
  its plan file to `archive/` and add a row to `archive/README.md`.

## Security considerations

- **Never commit secrets.** `platformio.local.ini`, `.env` and
  `provisioning/nvs_<car>.csv` stay out of git. Copy them from the checked-in
  examples.
- **Never commit absolute local paths or real device IDs.** Use repo-relative
  paths and placeholders such as `example-car`. History was rewritten once to
  remove both.
- **Device AES keys** are all that protects a car's raw logs. The Worker needs
  the matching `device_keys` row in D1 to decrypt uploads, so rotating a key
  means re-provisioning the device too.
- **Don't set `FLASH_NVS=1` unless provisioning data changed.** Reflashing NVS
  resets the boot counter, and log file identities can then collide.
- **`/query` runs caller-supplied SQL.** It is protected by `X-Query-Password`
  and a read-only MotherDuck share. Don't loosen the share to read/write, and
  don't add another way to authenticate to it.
- **Gateway upload is deny-by-default.** The Worker accepts a gateway upload only
  for cars listed in D1 `gateway_sources`, with matching `source_device_id` and
  `content_key_device_id`. No gateway exists today, but don't relax this check.
- **Presigned R2 URLs expire after 15 minutes**, and `/sync/commit` checks each
  object's existence and size before queuing ingest. Don't bypass either.
