#pragma once

#include <Arduino.h>
#include <SD.h>
#include "gps.h"
#include "accel.h"

enum class SdAccessMode : uint8_t {
    unavailable,
    read_only,
    read_write,
};

struct SdInitStatus {
    SdAccessMode mode = SdAccessMode::unavailable;
    uint32_t selectedClockHz = 0;
    uint32_t qualificationLatencyMs = 0;
    String failureReason;

    bool mounted() const { return mode != SdAccessMode::unavailable; }
    bool writable() const { return mode == SdAccessMode::read_write; }
};

bool initSD();

// Longest possible ladder: the cap's own rung plus 10/4/1/0.4 MHz.
constexpr size_t kSdClockLadderMax = 5;
// Fills `out` with the ordered, deduplicated SPI clock ladder for a `maxHz`
// cap, fastest rung first, and returns how many rungs it wrote. `maxHz` is
// both the cap and the top rung, so raising SD_MAX_CLOCK_HZ tries the higher
// clock first and still falls back through the fixed lower rungs.
//
// Extracted from initSD() so the two rules that are easy to get wrong stay
// testable without a card: a cap landing exactly on a lower rung must not
// mount the same frequency twice, and rungs above the cap must never be
// attempted at all.
size_t sdClockLadder(uint32_t maxHz, uint32_t *out, size_t capacity);

// ── Bounded SD recovery (CLOSED_FILE_SYNC_PLAN.md) ───────────────────────
// "On a runtime write fault, stop further SD writes, retain diagnostics,
// close what can safely be closed, and reboot into the qualification ladder.
// Never hot-remount." Re-running the ladder in-place would mean SD.end() /
// SD.begin() at runtime with handles potentially still live — the exact path
// scripts/patch_sd_library.py exists to patch a use-after-free out of — so a
// wedged card is recovered by restarting into initSD() instead.
//
// The budget lives in RTC memory: it survives esp_restart() but not a power
// cycle, so every power-on starts with a full allowance and a genuinely dead
// card can only cost SD_RECOVERY_REBOOT_LIMIT restarts before the device
// settles for logging-disabled rather than looping forever.
uint8_t sdRecoveryRebootsUsed();
// Spends one restart if any budget remains. True means the caller should
// reboot; false means the allowance is gone and the fault must be absorbed.
bool sdRecoveryConsumeRebootBudget();
// Restores the full allowance. Call only on proof the card is healthy again
// — a complete seal-and-register cycle — never merely on a successful mount,
// which would let a card that qualifies at boot and faults under load restart
// forever.
void sdRecoveryResetBudget();

const SdInitStatus &getSdInitStatus();
bool isSDMounted();
void configureStoragePaths(const String &deviceId);
bool initLogsDir();
bool probeSDWriteAccess();

// /<device-id>/log/YYYY-MM-DD-HH-bNNNNNNNN-v3.logenc
String getLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId = 0);
String getAvailableLogPath(int year, uint8_t month, uint8_t day, uint8_t hour, uint32_t bootSessionId = 0);

String getClosedFileCatalogRoot();
// CRC-32/ISO-HDLC over the exact sealed file bytes (IV | ciphertext | HMAC).
bool computeClosedFileCrc(const String &path, uint32_t &crcOut);
bool getClosedFileSize(const String &path, uint32_t &sizeOut);

bool openLogFile(const String &logPath);
void flushLogFile();
void closeLogFile();
// Checked close used by the car's journal -> HMAC -> catalogue transaction.
// False means the file was closed without a trustworthy final HMAC and must
// be recovered from the active journal on the next boot.
bool closeLogFileSafely();

// Active encrypted-payload accounting. It excludes the 16-byte IV and final
// 32-byte HMAC, exactly matching the v3 512 KiB rotation limit.
uint32_t getOpenLogPayloadBytes();
bool activeLogNeedsRotation(unsigned long nowMs);

bool writeRecord(const String &logPath, const GPSRecord &gps, const AccelSummary &accel);

float getSDFreeSpaceGB();

int countUnsyncedFiles();
int getUnsyncedFiles(String *paths, int maxFiles);
int getUnsyncedFilesPage(String *paths, int maxFiles, int skipFiles);

// ── Single-pass directory enumeration (boot-time orphan rebuild only) ──
// getUnsyncedFilesPage above has no directory cursor: each paginated call
// reopens the directory and re-walks from the start to reach its offset (see
// storage.cpp's getFilesPageWithExtension), which is O(offset) per call and
// was the root cause of a 2.8s-per-tick stall when a hot path used it on
// every tick. forEachLogFile instead opens the directory exactly once and
// visits every matching file in a single walk — safe for a boot-time sweep
// (closed_file_integrity.cpp's registerCarOrphan rebuild), never intended
// for a per-tick hot path.
//
// The visitor returns false to stop the walk. This is not an optimization
// detail — the walk is O(n^2), because each entry costs two FatFs
// name lookups (stat + fopen inside VFSFileImpl's constructor, one per
// openNextFile) and each lookup linearly scans a directory holding n
// entries. Measured on the gateway 2026-08-11: 195ms/file at file 250,
// 561ms/file at file 750, 247s to reach file 800 and still climbing. A
// visitor that knows it can no longer do anything useful (registerCarOrphan
// once its entry table is full) must say so rather than let the caller pay
// hundreds of seconds of SD I/O for guaranteed no-ops.
typedef bool (*LogFileVisitor)(const String &path, uint32_t sizeBytes, void *ctx);

// Optional pre-filter, called with a path before its size is known. Return
// false to skip the file entirely.
//
// This exists because the size is the expensive part. Listing a directory is
// one sequential pass, but learning any single file's size costs a FatFs
// lookup that linearly scans the whole directory. A caller that can decide
// from the path alone (registerCarOrphan: "is this path already in the
// catalog?") answers for free here and pays nothing, which is what keeps a
// re-scan of an already-reconciled card O(n) instead of O(n^2).
typedef bool (*LogFilePathFilter)(const String &path, void *ctx);

typedef int (*LogFileEnumerator)(LogFileVisitor fn, LogFilePathFilter filter, void *ctx);

// Visits every .logenc file in this device's own log directory (primary,
// falling back to the legacy single-directory layout exactly like
// getUnsyncedFilesPage). Returns the number of files visited.
int forEachLogFile(LogFileVisitor fn, LogFilePathFilter filter, void *ctx);

String getCurrentOpenLogPath();

// ── On-demand log rotation seam (wiki/ESP_NOW_Sync_Plan.md §8, Phase 2,
// Change 6) ────────────────────────────────────────────────────────────────
// Files otherwise only rotate on the hour or by size — but neither drain
// (espnow_sync.cpp) ever reads the still-open active file, so content
// written there is invisible to the backlog lane until it happens to close.
// Lets espnow_sync request an early rotation once it's caught up with
// nothing else to drain, so a car with fresh current-boot data and slack
// airtime doesn't have to wait out the rest of the hour to offer it.

// Requests that runtime::tick rotate the active log segment before its next
// write. Idempotent: a second call before the first is consumed is a no-op.
void requestLogRotation();

// Consumes (clears) a pending rotation request. Returns true exactly once
// per requestLogRotation() call — false otherwise.
bool consumeLogRotationRequest();

bool initEncryption(const String &aesKeyHex);

// ── AES-CTR read state (one per open reader) ─────────────────────────────
// This used to be four file-scope globals in storage.cpp, re-keyed whenever a
// read landed at file position 0, on the documented assumption that "only one
// file is ever read at a time". That stopped being true once the prior-boot
// backlog drain started running alongside the current-boot ring-recovery
// drain (espnow_sync.cpp): the backlog lane holds its File open across ticks,
// so a tick where the ring drops an un-ACKed record closes the caught-up gate,
// driveDrain opens its own file at position 0 and re-keys the shared state,
// and the backlog lane's next read then decrypts against the wrong keystream
// — silently yielding garbage plaintext (wrong seq, wrong timestamp, feeding
// the gateway's badTs/gap counters) with a record total that belongs to the
// other file, so EOF detection is wrong too. Both preconditions held
// continuously during the 2026-08-11 soak.
//
// Each reader now owns its stream, so two concurrently open readers cannot
// alias. Reset a stream (assign a default-constructed one) whenever its File
// is closed or reopened; `total < 0` is what marks it un-keyed.
struct CtrReadStream {
    uint8_t iv[16] = {};           // the file's IV
    uint8_t counter[16] = {};      // CTR nonce/counter, advanced per AES block
    uint8_t streamBlock[16] = {};  // mbedtls' partial-block cache
    size_t  offset = 0;            // mbedtls' nc_off
    int32_t total = -1;            // records in the file; < 0 = not yet keyed
    int32_t current = 0;           // records already returned from this stream
    // Identity of the File this stream was keyed from. Device builds don't
    // need one (owning the struct per reader *is* the fix); the native SD
    // double has one, and uses it to reproduce a mis-keyed read as real
    // garbage plaintext rather than as silently-correct bytes — without that,
    // this entire class of bug is invisible to the test suite, since the
    // native read path has no encryption to get wrong.
    int32_t streamId = -1;
};

// ── Writer slots (wiki/ESP_NOW_Sync_Plan.md §6, Phase C) ─────────────────
// Slot 0 backs the single-file API above — openLogFile/writeRecord/
// flushLogFile/closeLogFile all delegate to it, so existing call sites are
// unaffected. Gateway builds raise LOG_WRITER_SLOTS (config.h) to hold one
// open file per source car.

// Opens logPath into the given slot. Same rules as openLogFile: re-opening
// the slot's current path is a no-op success; a non-empty file is refused
// (CTR reuse guard) rather than appended to.
bool openLogSlot(int slot, const String &logPath);

// Encrypts and HMACs (device builds) or writes raw (native tests) one packed
// record into an already-open slot. len must equal RECORD_BYTES.
bool writeRawRecordToSlot(int slot, const uint8_t *record, size_t len);

void flushLogSlot(int slot);
void closeLogSlot(int slot);
bool closeLogSlotSafely(int slot);

// Finishes an encrypted file left open by a power loss. `recordBytes` is the
// durable ciphertext payload length excluding IV/HMAC. The implementation
// copies ciphertext only, appends a rebuilt HMAC, and atomically replaces the
// interrupted file; plaintext is never written to SD.
bool finalizeInterruptedLogFile(const String &logPath, uint32_t recordBytes);

// Same recovery operation, but derives the largest complete encrypted-record
// prefix from the file itself. Used for an active file recorded in the tiny
// close journal when power was removed before its normal close path ran.
bool finalizeInterruptedLogFileAuto(const String &logPath);

// Per-slot content summary accumulated as records are written: lets the car
// offer a per-file coverage claim to /sync/session (sync.cpp) without a
// second SD read at upload time.
// Reset when the slot's file is freshly (re)opened; valid to read any time
// after — including once the slot has been closed, right up until the next
// openLogSlot call starts a new file.
struct LogSlotSummary {
    uint32_t firstSeq = 0;
    uint32_t lastSeq = 0;
    int64_t firstTsMs = 0;
    int64_t lastTsMs = 0;
    uint32_t recordCount = 0;
};
void getLogSlotSummary(int slot, LogSlotSummary &out);
// Returns the exact size and CRC accumulated as bytes were successfully
// written, including IV and final HMAC on device builds. Valid only after a
// successful checked close and avoids rereading a 512 KiB file at rotation.
bool getSealedLogIntegrity(int slot, uint32_t &sizeBytes, uint32_t &crc32);
bool logSlotWriteFaulted(int slot);

// Formats an epoch-ms timestamp as the same "YYYY-MM-DDTHH:MM:SS.mmmZ" string
// written into gps_logs.timestamp (D1) and produced by the Worker's
// records.js (new Date(tsMs).toISOString()) — used to offer a summary's
// first/last timestamp to /sync/session in a form the Worker can compare
// against upload_objects.first_ts/last_ts with plain lexical ordering, no
// epoch-ms round trip needed on either side.
String formatEpochMsToIso8601(int64_t epochMs);

// Raw record reader: same file-format handling (IV +
// AES-CTR, optional trailing HMAC), but returns the packed plaintext record
// bytes instead of a CSV line.
int readRawRecord(File &file, CtrReadStream &stream, uint8_t *outBuf, size_t outBufLen);

// seekRawRecordStream() was removed with record v3. Its only consumer was
// espnow_sync.cpp's closeDrainScan on the live record lane, which no longer
// exists — the closed-file sender relays whole sealed files as opaque bytes.
// See the note above its former definition in storage.cpp before
// reintroducing any seek-by-record-index helper: the CTR counter it derived
// from the byte offset is only exact for record sizes whose 4-record stride is
// a multiple of the 16-byte AES block.
