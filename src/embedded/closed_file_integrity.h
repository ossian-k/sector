#pragma once

#include <Arduino.h>
#include "app_state.h"
#include "config.h"

// Performs at most budgetMs of the resumable active-row verification pass.
// Returns true only once the current catalogue generation reaches EOF with no
// untrusted metadata records.
bool runClosedFileIntegritySweep(ProvisioningState &provisioning,
                                 unsigned long budgetMs = CLOSED_FILE_INTEGRITY_SWEEP_BUDGET_MS);
