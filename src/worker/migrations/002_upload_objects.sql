CREATE TABLE IF NOT EXISTS upload_objects (
  id               INTEGER PRIMARY KEY,
  device_id        TEXT NOT NULL,
  mac              TEXT,
  path             TEXT NOT NULL,
  file_type        TEXT NOT NULL,
  size_bytes       INTEGER NOT NULL,
  mtime_epoch      INTEGER NOT NULL DEFAULT 0,
  session_id       TEXT NOT NULL,
  object_key       TEXT NOT NULL,
  upload_token     TEXT NOT NULL,
  upload_state     TEXT NOT NULL DEFAULT 'pending',
  ingest_status    TEXT NOT NULL DEFAULT 'pending',
  ingested_row_count INTEGER NOT NULL DEFAULT 0,
  uploaded_at      TEXT,
  committed_at     TEXT,
  error_text       TEXT,
  UNIQUE (device_id, path, size_bytes, mtime_epoch)
);

CREATE INDEX IF NOT EXISTS idx_upload_objects_state
  ON upload_objects (upload_state, ingest_status, committed_at);

CREATE INDEX IF NOT EXISTS idx_upload_objects_object
  ON upload_objects (device_id, object_key);

CREATE TABLE IF NOT EXISTS device_keys (
  device_id   TEXT PRIMARY KEY,
  aes_key_hex TEXT NOT NULL,
  created_at  TEXT DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ', 'now'))
);
