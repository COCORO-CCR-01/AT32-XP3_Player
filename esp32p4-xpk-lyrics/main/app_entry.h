#pragma once

#include <stdint.h>

#define APP_MODE_LAUNCHER 0u
#define APP_MODE_LYRICS   1u

/* Persist the next-boot application choice (namespace "xp3boot", key "mode"). */
void app_mode_set(uint8_t mode);
