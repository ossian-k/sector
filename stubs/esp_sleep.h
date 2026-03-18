#pragma once

static bool _mock_deep_sleep_called = false;
inline void esp_deep_sleep_start() { _mock_deep_sleep_called = true; }
