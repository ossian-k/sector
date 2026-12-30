# Deployment

How to stand up the Sector backend and web app. For flashing a car, see the
[README](../README.md#flashing-a-car).

## Worker

Run everything here from [`src/worker`](../src/worker), after `npm install`, which
includes Wrangler. Sign in once with `npx wrangler login`.

### 1. Create the resources

```bash
npx wrangler d1 create sector-prod-db
npx wrangler r2 bucket create sector-raw-uploads
npx wrangler queues create sector-upload-ingest
```

Put your own D1 `database_id` in [`wrangler.toml`](../src/worker/wrangler.toml),
which also declares the bindings: D1 as `DB`, R2 as `RAW_UPLOADS`, and
`UPLOAD_INGEST_QUEUE` as the producer for `sector-upload-ingest`.

### 2. Create the schemas

On a **fresh, empty** D1 database:

```bash
npx wrangler d1 execute sector-prod-db --remote --file d1/schema.sql
```

Use `--local` instead of `--remote` for a dry run. Never replay the whole file
against a database that already has data; see [Schema changes](#schema-changes).

In the MotherDuck web UI, run
[`motherduck_schema.sql`](../src/worker/motherduck/motherduck_schema.sql) once,
then [`motherduck_macros.sql`](../src/worker/motherduck/motherduck_macros.sql).

### 3. Set the secrets

```bash
npx wrangler secret put R2_ACCOUNT_ID
npx wrangler secret put R2_ACCESS_KEY_ID
npx wrangler secret put R2_SECRET_ACCESS_KEY
npx wrangler secret put MOTHERDUCK_DATABASE
npx wrangler secret put MOTHERDUCK_TOKEN         # read/write, ingest only
npx wrangler secret put MOTHERDUCK_QUERY_TOKEN   # read-only, see below
npx wrangler secret put QUERY_PASSWORD           # shared password for the web app
```

### 4. Deploy

```bash
npx wrangler deploy
```

### 5. Register each device

Add one row per device to D1 `device_keys`, with the same AES key as its NVS
partition. Without it the consumer can't decrypt that device's uploads. Cars use
the default `role='car'`.

## Read-only analytics access

`/query` executes caller-supplied SQL, so it never uses the read/write token
that the ingest path uses. Instead:

1. Create a MotherDuck **service account**. It gets its own database (`my_db`)
   and cannot see the production database at all.
2. **Share** the production database with that service account, with automatic
   updates enabled, and attach it once as `sector_share`:

   ```sql
   ATTACH 'md:_share/<db>/<share-uuid>' AS sector_share;
   ```

   The attachment persists, so the Worker never re-attaches.
3. Store the service account's token as `MOTHERDUCK_QUERY_TOKEN`.

MotherDuck attaches shares in read-only mode, so the engine itself refuses
writes. No inspection of the SQL text is involved:

```text
Cannot execute statement of type "DELETE" on database "sector_share"
which is attached in read-only mode!
```

Two consequences:

- The share auto-updates roughly once a minute, and each request issues
  `REFRESH DATABASE` because a new session does not otherwise observe the
  newest snapshot.
- Queries can still read external URLs via `read_csv('https://…')`. MotherDuck
  offers no way to disable that per account. The request originates from
  MotherDuck's compute, and any caller able to reach `/query` already holds
  `QUERY_PASSWORD`, so this is accepted, not mitigated.

## Web app

[`src/web`](../src/web) is deployed to Cloudflare Pages separately from the
Worker:

```bash
cd src/web
npx --prefix ../worker wrangler pages deploy
```

It calls `/query` on its own origin, so the real Worker domain never ships to
the browser. A Pages Function,
[`functions/query.js`](../src/web/functions/query.js), forwards the request to
the Worker over the `SYNC_WORKER` service binding declared in
[`wrangler.toml`](../src/web/wrangler.toml). `wrangler pages dev` resolves the
same binding to a locally running `wrangler dev`. For `/query` to return data
locally, that Worker needs `QUERY_PASSWORD` and `MOTHERDUCK_QUERY_TOKEN` in
`src/worker/.dev.vars`, which is gitignored.

A `_redirects` rewrite can't do this job: Pages only proxies `GET` through
`_redirects` and answers `405` to the app's `POST /query`.

## Schema changes

[`d1/schema.sql`](../src/worker/d1/schema.sql) is the single source of truth for
the D1 schema, and there is no migrations tooling.

1. Edit `schema.sql` to describe the new end state.
2. Run only the delta by hand in the Cloudflare dashboard's D1 console, and
   verify each statement there. A coding agent may run it only with the user's
   direct permission for that change.
3. Then deploy any Worker revision that depends on it.

Replaying the whole file against a provisioned database fails, because SQLite
has no `ADD COLUMN IF NOT EXISTS`. The notes at the top of the file cover this
workflow in more detail.

## Gateways

No gateway exists today, but the Worker supports one: a device that uploads on
behalf of cars. Set `role='gateway'` explicitly on its `device_keys` row.

Gateway upload is deny-by-default. Authorize each gateway/car pair once both
keys are provisioned:

```bash
npx wrangler d1 execute sector-prod-db --remote --command \
  "INSERT OR IGNORE INTO gateway_sources(gateway_device_id, source_device_id) VALUES ('gateway-1', 'car-1')"
```

An upload must send the same car ID in both `source_device_id` and
`content_key_device_id`; the Worker rejects missing, mismatched or unassigned
attribution. Gateway and direct-car uploads of the same file produce separate R2
objects, and matching `(source_device_id, file_id)` content is deduplicated when
records enter D1.
