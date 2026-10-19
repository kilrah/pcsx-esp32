/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef P4_NANO_SDREAD_H
#define P4_NANO_SDREAD_H

#include "esp_err.h"
#include "sdmmc_cmd.h"

/* Install after mounting, before other tasks use the card.
   Allocation failure frees resources and leaves the IDF functions installed. */
esp_err_t p4_nano_sdread_init(sdmmc_card_t *card);

#endif
