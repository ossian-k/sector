import { Client } from "pg";

const MOTHERDUCK_HOST = "pg.eu-central-1-aws.motherduck.com";
const MOTHERDUCK_PORT = 5432;
const MOTHERDUCK_USER = "postgres";

export function buildMotherDuckConnectionString(env) {
  if (!env.MOTHERDUCK_DATABASE) {
    throw new Error("MOTHERDUCK_DATABASE secret not configured");
  }
  if (!env.MOTHERDUCK_TOKEN) {
    throw new Error("MOTHERDUCK_TOKEN secret not configured");
  }

  const user = encodeURIComponent(MOTHERDUCK_USER);
  const password = encodeURIComponent(env.MOTHERDUCK_TOKEN);
  const database = encodeURIComponent(env.MOTHERDUCK_DATABASE);
  return `postgresql://${user}:${password}@${MOTHERDUCK_HOST}:${MOTHERDUCK_PORT}/${database}?sslmode=verify-full`;
}

export function createMotherDuckClient(env, overrides = {}) {
  return new Client({
    connectionString: buildMotherDuckConnectionString(env),
    ssl: true,
    ...overrides,
  });
}
