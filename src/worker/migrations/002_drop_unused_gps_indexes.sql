-- Drop unused secondary indexes on gps_logs.
--
-- Rationale: on D1, gps_logs is effectively write-only. The only D1 reader is
-- the MotherDuck export (sync.js), which pages with
--   SELECT * FROM gps_logs WHERE id > ? ORDER BY id ASC LIMIT n
-- and uses the INTEGER PRIMARY KEY (verified via EXPLAIN QUERY PLAN). All
-- analytical queries run against MotherDuck via /query, never against D1.
--
-- These three secondary indexes therefore serve no read path and were only
-- being maintained on every insert, inflating ingest write time on a 7.9M-row
-- table and saturating D1's single writer — which in turn stalled the device
-- auth/session path (observed ~26s wall on /sync/challenge). The UNIQUE
-- constraint index (sqlite_autoindex_gps_logs_1) is retained because
-- INSERT OR IGNORE dedup depends on it.
--
-- Reversible: recreate any of these if a future D1 read path needs them.

DROP INDEX IF EXISTS idx_gps_device_time;
DROP INDEX IF EXISTS idx_gps_device_seq;
DROP INDEX IF EXISTS idx_gps_valid;
