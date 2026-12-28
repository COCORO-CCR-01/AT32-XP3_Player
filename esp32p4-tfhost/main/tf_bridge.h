#pragma once

#include "sdmmc_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the native USB-OTG CDC private channel on the already-mounted card. */
void tf_bridge_start(sdmmc_card_t *card);

#ifdef __cplusplus
}
#endif
