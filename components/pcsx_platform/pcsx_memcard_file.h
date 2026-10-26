/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PCSX_MEMCARD_FILE_H
#define PCSX_MEMCARD_FILE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define PCSX_MCD_BYTES 131072
#define PCSX_MCD_PATH_BYTES 256

/* Card files of one game: <path> (raw card), <path>.bak, <path>.tmp,
   set-aside <path>.bad-N and <path>.old-N, <path>.cut (the last unused tmp
   a cut commit left), and empty markers
   <path>.vGGGGGGGG-CCCCCCCC (generation G of data with CRC-32 C, written
   and read back). A file is checked when it is 131072 bytes long and a
   marker has its CRC. */
struct pcsx_mcd_version
{
    uint32_t gen, crc;
};

struct pcsx_mcd_files
{
    char path[PCSX_MCD_PATH_BYTES];
    /* After a load or commit that left the files normal: primary is
       checked (gen != 0) or missing; bak is checked or missing. */
    struct pcsx_mcd_version primary, bak;
    /* Highest marker generation + 1; 0 when no generation is left. */
    uint32_t next;
};

enum pcsx_mcd_loaded
{
    PCSX_MCD_FORMATTED,     /* card left as it was (the core formats it) */
    PCSX_MCD_CHECKED,       /* the newest checked version */
    PCSX_MCD_IMPORTED,      /* a file without markers, now generation 1 */
};

/* Reads the card files into card (NULL: files only) and makes them normal.
   work is a PCSX_MCD_BYTES buffer. ESP_OK: commits may follow.
   Otherwise card still holds the best checked version read (or is as it
   was) and the files must not be written this boot. */
esp_err_t pcsx_mcd_file_load(struct pcsx_mcd_files *files, const char *path, uint8_t *card,
        uint8_t *work, enum pcsx_mcd_loaded *loaded);
/* Writes card as the next generation; work is a PCSX_MCD_BYTES buffer and
   may be card (its bytes are not used after a failure). ESP_FAIL: the files
   are normal again and a later commit may work. Other errors: no generation
   is left or the files could not be made normal. */
esp_err_t pcsx_mcd_file_commit(struct pcsx_mcd_files *files, const uint8_t *card,
        uint8_t *work);
/* Before the card file is replaced, deleted or renamed away: makes the
   files normal as a load would and puts the card a load picks in the
   primary (a checked bak alone is renamed to it), then removes the markers,
   the primary's last, so no older version comes back (without markers the
   next load keeps tmp as .cut and sets bak aside as .old-N). work is a PCSX_MCD_BYTES
   buffer. A cut or failure at any step leaves files that load that card
   (checked, or as an import). A card that would not load as an import
   (no "MC") keeps its markers: ESP_ERR_INVALID_RESPONSE. Any error: the
   change must not go on. */
esp_err_t pcsx_mcd_file_forget(const char *path, uint8_t *work);

#endif
