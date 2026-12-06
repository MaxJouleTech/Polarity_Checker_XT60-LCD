/*
 *  ***  Calibration storage in flash (survives power-off and firmware updates)  ***
 *
 *  WHERE: the last 8 KB page of the flash (0x0807E000 on the STM32C551, end of bank 2),
 *  reserved in the linker script (CALIB region, symbols __calib_start / __calib_size),
 *  so code can never be placed there. The firmware runs from bank 1: erasing or writing
 *  bank 2 does not stop it (the two banks work independently).
 *
 *  HOW: a log of 32-byte records (two 128-bit flash words each, the flash's write unit).
 *  Every save adds one record after the last one; at boot the LAST VALID record is used.
 *  256 records fit in the page; when it is full, the page is erased (about 2 ms) and the
 *  log starts again. 256 saves per erase: the flash's 10 000 erase cycles are never a
 *  concern.
 *
 *  POWER LOSS DURING A SAVE: each record has a magic number and a CRC. A half-written
 *  record fails the check and is skipped: the PREVIOUS calibration stays in use. Reading
 *  a half-written flash word can raise an ECC "double error", which on this chip is a
 *  non-maskable interrupt (NMI): NMI_Handler in calstore.c notes it and returns, and that
 *  record is skipped too. Only a power loss during the page erase (once every 256 saves)
 *  can lose the calibration; the board then simply reads uncorrected until the next SAVE.
 *
 *  FIRMWARE UPDATES: ST-LINK / STM32CubeProgrammer erase only the pages they write, so the
 *  calibration survives a normal update. A "full chip erase" removes it.
 *
 *  WHY NOT THE SEPARATE DATA AREA: the STM32C551 also has a separate 64 KB flash area
 *  meant for data. By default it is extra user flash at 0x08400000 (2 KB pages); with
 *  the option bit EDATA_EN set it becomes 48 KB of "high-cycle" data flash at 0x09000000
 *  (1.5 KB pages, more erase cycles). It is not used here because:
 *    - endurance is not needed: 256 saves per erase x 10 000 erases = about 2.5 million
 *      saves, and a calibration is saved a few times in the life of the product;
 *    - no option byte to program: a board works straight after flashing the firmware;
 *    - the erase / program sequence is the standard one for program flash.
 *  The cost is 8 KB of program space (the firmware uses about 228 KB of the 504 KB left).
 *  To move the storage there later: change the CALIB region in the linker script, and in
 *  calstore.c the page erase (data area: FLASH_CR_EDATASEL, its own page numbers), after
 *  checking the reference manual for that area's write size and read rules.
 */
#ifndef CALSTORE_H
#define CALSTORE_H

#include <stdint.h>
#include "BareM_Def.h"
#include "calib.h"

/* Read the last valid calibration. Bare_OK: *line and *points filled (line->valid = 0
 * means "CLEAR was saved last"). Bare_ERROR: nothing stored yet (or nothing readable);
 * *line = no correction, *points = 0. */
BareM_StatusTypeDef CalStore_Load(Cal_Line *line, uint32_t *points);

/* Add a record (line->valid = 0 stores "no correction", for CLEAR). Erases the page first
 * if it is full. The record is read back and checked. Bare_ERROR: flash error (see
 * CalStore_LastError), the previous record is still the valid one. */
BareM_StatusTypeDef CalStore_Save(const Cal_Line *line, uint32_t points);

/* FLASH_SR at the last failure (0 if none), for the error message */
uint32_t CalStore_LastError(void);

#endif /* CALSTORE_H */
