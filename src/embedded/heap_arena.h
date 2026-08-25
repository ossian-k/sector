#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "config.h"

// ── Shared static arena (HEAP_BUDGET_PLAN.md §2b) ─────────────────────────
// One block of static RAM, used by the boot WiFi upload path and by the live
// ESP-NOW relay path at different times, instead of one block each.
//
// The problem it solves: static RAM is fixed at link time and subtracts
// directly from the heap pool mbedTLS draws on. The ESP-NOW work added 53KB of
// it, which left the TLS handshake ~8.9KB of free heap where it used to have
// ~48KB, and a largest-contiguous block of 5,632 bytes against the 8,192 that
// CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN needs. Measured 2026-08-12: the car's boot
// WiFi sync failed all 22 attempts, burning 250 seconds before logging started.
//
// Why sharing is safe here, and not merely convenient: boot.cpp runs
// runBootWifiSync() to completion and *then* calls initEspNowSync(). Nothing
// else on a car can start a WiFi upload — the opportunistic background-sync
// state machine that used to be able to was deleted 2026-08-12 (see config.h's
// "Sync tick budgets" note). The two phases are therefore disjoint by
// construction rather than by convention, and claim()/release() below are a
// cheap check on that rather than the thing that makes it true. Reintroducing
// any upload-during-logging path breaks this and must not be done without
// re-reading HEAP_BUDGET_PLAN.md §2b first: the failure mode is silently
// corrupted records, not an error.
//
// Only plain-byte buffers live here. gUploadEntries and espnow_sync.cpp's
// gSender are deliberately excluded even though they are larger:
// their elements hold String members, i.e. pointers to separately-allocated
// heap that a destructor has to give back. Overwriting such an object leaks
// the block it points at, and reading the overwritten bytes back as a String
// hands the allocator a garbage pointer to free. The types below need no
// lifetime management at all, which is what makes the overlay mechanical.
//
// Firmware only. Cars hand this from boot WiFi to logging. The gateway is
// explicitly deaf during its WiFi window: gateway_main stops ESP-NOW before
// handing the same bytes to TLS, then reclaims/zeroes the RX view when relay
// mode resumes. Native tests keep separate buffers so one suite's writes never
//     surface as another module's state. The owner state machine below is
//     compiled everywhere and is what the host tests cover.
#if !defined(UNIT_TEST)
#define SECTOR_HEAP_ARENA 1
#else
#define SECTOR_HEAP_ARENA 0
#endif

#if SECTOR_HEAP_ARENA
#include "espnow_link.h"  // RxFrame / RxRing, for the ESP-NOW view's size
#endif

namespace heapArena {

enum Owner : uint8_t {
    OWNER_NONE = 0,
    OWNER_UPLOAD,  // boot WiFi sync: gPipelineBuffers / gSyncUploadBuffer
    OWNER_ESPNOW,  // live relay: espnowSync::gSender, espnow_link's gRxRing
};

inline const char *ownerName(Owner o) {
    switch (o) {
        case OWNER_UPLOAD: return "upload";
        case OWNER_ESPNOW: return "espnow";
        default:           return "none";
    }
}

// One buffer of the pipelined upload's producer/consumer ring (sync.cpp).
// Defined here rather than in sync.cpp because its size is what sizes the
// arena's upload view.
struct PipelineBuffer {
    uint8_t data[SYNC_UPLOAD_BUFFER_SIZE];
    size_t  len;
    bool    eof;
    bool    error;
};

namespace detail {

inline Owner &ownerSlot() {
    static Owner slot = OWNER_NONE;  // constant-initialised: no guard variable
    return slot;
}

}  // namespace detail

#if SECTOR_HEAP_ARENA

// Upload phase. A union because config.h's SYNC_PIPELINED_UPLOAD selects
// exactly one of the two streamFileBody implementations, so only one of these
// is ever referenced in a given build — and both belong to the same phase, so
// they would never need to coexist even if both were compiled.
union UploadView {
    PipelineBuffer pipeline[SYNC_PIPELINE_BUFFERS];  // pipelined path
    uint8_t        buffer[SYNC_UPLOAD_BUFFER_SIZE];  // non-pipelined fallback
};

// Logging phase. Both are live for the whole session once ESP-NOW is up.
struct EspNowView {
    RxRing  rxRing;
    // One SD transaction refills this buffer; FILE_DATA frames are then
    // carved from RAM. This avoids twelve 240-byte FAT reads in a logging
    // tick and remains overlaid with the boot-only TLS upload buffers.
    uint8_t closedFileReadAhead[CLOSED_FILE_READ_AHEAD_BYTES];
};

union ArenaLayout {
    UploadView upload;
    EspNowView espnow;
};

// The point of the whole exercise: the two views overlap rather than sit
// side by side. If this ever fails, something non-trivial was added to a view
// and the union quietly became a struct's worth of RAM.
static_assert(sizeof(ArenaLayout) < sizeof(UploadView) + sizeof(EspNowView),
              "arena must overlay its two views, not concatenate them");

inline ArenaLayout &arena() {
    // Trivially default-constructible with no initialiser, so this lands in
    // .bss zero-initialised with no lazy-init guard.
    alignas(8) static ArenaLayout instance;
    return instance;
}

inline size_t capacityBytes() { return sizeof(ArenaLayout); }

#endif  // SECTOR_HEAP_ARENA

inline Owner owner() { return detail::ownerSlot(); }

// Hands the arena to `next`, zeroing every byte so the incoming views start
// from a defined state (RxRing's all-zero state is its empty state; the send
// ring is zeroed by espnowSync::resetState in any case). Returns false — and
// changes nothing — if a *different* owner already holds it, in which case the
// caller must not touch its views. Re-claiming for the current owner is
// allowed and re-zeroes.
inline bool claim(Owner next) {
    Owner &held = detail::ownerSlot();
    if (held != OWNER_NONE && held != next) {
        // Short literals, no printf: this fires on a path where the heap is
        // the thing under suspicion, and Print::printf mallocs past 63 bytes.
        Serial.print("heap_arena: refused claim by ");
        Serial.print(ownerName(next));
        Serial.print(", held by ");
        Serial.println(ownerName(held));
        return false;
    }
    held = next;
#if SECTOR_HEAP_ARENA
    memset(&arena(), 0, sizeof(ArenaLayout));
#endif
    return true;
}

// Releases only if `expected` currently holds it, so a stale release cannot
// hand another owner's memory away.
inline void release(Owner expected) {
    Owner &held = detail::ownerSlot();
    if (held == expected) held = OWNER_NONE;
}

}  // namespace heapArena
