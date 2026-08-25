// node:sqlite DatabaseSync -> D1 adapter, for tests that need real SQL
// semantics (WHERE/ORDER BY/LIMIT, UNIQUE constraints) rather than hand-rolled
// fakes. Pattern already proven inline in schema.test.js and session.test.js;
// pulled out here because reconcile.test.js needs the real d1/schema.sql
// loaded, not a hand-rolled fake, to exercise a four-lane state machine.

import { DatabaseSync } from "node:sqlite";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const schemaPath = join(here, "..", "..", "d1", "schema.sql");

// Wrap a raw node:sqlite DatabaseSync so it matches the subset of the D1
// binding surface upload.js / reconcile.js call: prepare().bind().first() /
// .all() / .run(), plus a top-level batch().
export function wrapD1(sqlite) {
  function prepare(sql) {
    return {
      bind(...args) {
        return {
          async first() {
            const row = sqlite.prepare(sql).get(...args);
            return row === undefined ? null : row;
          },
          async all() {
            const rows = sqlite.prepare(sql).all(...args);
            return { results: rows };
          },
          async run() {
            const result = sqlite.prepare(sql).run(...args);
            return { meta: { changes: Number(result.changes) } };
          },
        };
      },
    };
  }

  async function batch(statements) {
    const results = [];
    for (const statement of statements) {
      results.push(await statement.run());
    }
    return results;
  }

  return { prepare, batch, sqlite };
}

// A fresh in-memory D1-shaped database provisioned from the real
// d1/schema.sql — the single source of truth for the schema (see AGENTS.md
// "D1 schema workflow"), so tests exercise the actual columns/indexes rather
// than a drifted hand copy.
export function freshDb() {
  const sqlite = new DatabaseSync(":memory:");
  sqlite.exec(readFileSync(schemaPath, "utf8"));
  return wrapD1(sqlite);
}
