import { Client } from "pg";

const MOTHERDUCK_HOST = "pg.eu-central-1-aws.motherduck.com";
const MOTHERDUCK_PORT = 5432;
const MOTHERDUCK_USER = "postgres";

// The ingest path uses the read/write token. The public /query path uses a
// separate read-only service-account token, so a leak of QUERY_PASSWORD cannot
// modify or destroy telemetry — see createReadOnlyMotherDuckClient below.
export function buildMotherDuckConnectionString(env, { token, database } = {}) {
  const db = database ?? env.MOTHERDUCK_DATABASE;
  const secret = token ?? env.MOTHERDUCK_TOKEN;

  if (!db) {
    throw new Error("MOTHERDUCK_DATABASE secret not configured");
  }
  if (!secret) {
    throw new Error("MotherDuck token not configured");
  }

  const user = encodeURIComponent(MOTHERDUCK_USER);
  const password = encodeURIComponent(secret);
  const databaseName = encodeURIComponent(db);
  return `postgresql://${user}:${password}@${MOTHERDUCK_HOST}:${MOTHERDUCK_PORT}/${databaseName}?sslmode=verify-full`;
}

export function createMotherDuckClient(env, overrides = {}) {
  return new Client({
    connectionString: buildMotherDuckConnectionString(env),
    ssl: true,
    ...overrides,
  });
}

// Read-only client for /query.
//
// Connects as the service account, whose own database is MOTHERDUCK_QUERY_DATABASE
// (default "my_db"). The production data is reachable only through a MotherDuck
// share attached as MOTHERDUCK_QUERY_SHARE_ALIAS, which MotherDuck attaches in
// read-only mode — any INSERT/UPDATE/DELETE/CREATE against it is refused by the
// engine, not by keyword inspection here.
export function createReadOnlyMotherDuckClient(env, overrides = {}) {
  if (!env.MOTHERDUCK_QUERY_TOKEN) {
    throw new Error("MOTHERDUCK_QUERY_TOKEN secret not configured");
  }
  return new Client({
    connectionString: buildMotherDuckConnectionString(env, {
      token: env.MOTHERDUCK_QUERY_TOKEN,
      database: env.MOTHERDUCK_QUERY_DATABASE || "my_db",
    }),
    ssl: true,
    ...overrides,
  });
}
