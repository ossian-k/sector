#pragma once

#include "app_state.h"

// Provisioning load shared by the car boot path (boot.cpp) and the gateway
// boot path (gateway_main.cpp).

// Reads device_id/device_id_alt/sync_base_url/WiFi networks/AES key from NVS
// and reserves a new boot session id (see reserveBootSessionId below). Core
// config must already be present in NVS (see provisioning/gen_espnow_keys.py
// or the fleet's flashing process) — there is no interactive fallback.
void loadProvisioning(ProvisioningState &provisioning);

// Increments and read-back-verifies NVS_KEY_BOOT_COUNT, returning the new
// value. On write failure or wrap it returns zero and clears
// ProvisioningState::bootSessionIdValid; callers must stop before creating a
// log identity.
uint32_t reserveBootSessionId(ProvisioningState &provisioning);

// Records the start of a session before any SD/catalogue operation. The
// previous clean marker and an eight-boot safety cadence determine whether
// boot must perform an integrity sweep. The marker stays dirty until the
// orderly shutdown path has preserved the active journal or registered it.
void beginClosedFileSession(ProvisioningState &provisioning);
bool markClosedFileSessionClean(ProvisioningState &provisioning);

enum class ClosedFileSweepReason : uint8_t {
    none = 0,
    unclean_session = 1,
    metadata_fault = 2,
    periodic = 3,
    transient_io = 4,
};

// A/B NVS checkpoint for bounded, multi-boot integrity repair. `rowOffset`
// is the catalogue byte cursor; `directory`/`ordinal` reserve independent
// progress for the car/gateway orphan walks.
struct ClosedFileSweepCheckpoint {
    ClosedFileSweepReason reason = ClosedFileSweepReason::none;
    uint8_t directory = 0;
    uint32_t rowOffset = 0;
    uint32_t ordinal = 0;
    uint32_t passGeneration = 0;
};
bool loadClosedFileSweepCheckpoint(ProvisioningState &provisioning,
                                   ClosedFileSweepCheckpoint &checkpoint);
bool saveClosedFileSweepCheckpoint(ProvisioningState &provisioning,
                                   const ClosedFileSweepCheckpoint &checkpoint);
uint32_t getClosedFileSweepOffset(ProvisioningState &provisioning);
bool setClosedFileSweepOffset(ProvisioningState &provisioning, uint32_t offset);
