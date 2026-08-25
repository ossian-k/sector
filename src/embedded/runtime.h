#pragma once

#include "app_state.h"
#include "storage.h"

namespace runtime {

void tick(AppState &state);
bool registerRecoveredClosedFile(const String &path, const ProvisioningState &provisioning,
                                 const LogSlotSummary &summary);

}  // namespace runtime
