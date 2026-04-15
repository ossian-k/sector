#include <Arduino.h>

#include "boot.h"
#include "runtime.h"
#include "app_state.h"

namespace {

static AppState appState;

}  // namespace

void setup() {
    boot::run(appState);
}

void loop() {
    runtime::tick(appState);
}
