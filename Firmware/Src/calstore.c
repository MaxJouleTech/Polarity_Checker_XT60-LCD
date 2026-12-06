/*
 *  ***  Calibration storage in flash  ---  see calstore.h  ***
 *
 *  Record (32 bytes = two 128-bit flash words, written in one go):
 *      magic   'C','A','L','1'
 *      seq     save counter (information only: the log order already gives the newest)
 *      gain    float
 *      offset  float, mV
 *      valid   1 = correction, 0 = "no correction" (CLEAR)
 *      points  number of calibration points used
 *      spare   0
 *      crc     CRC-32 of the 28 bytes above
 *  A never-written slot reads all 0xFF (erased flash). The log is sequential: the first
 *  erased slot marks its end.
 *
 *  Flash controller (STM32C5, same design as the STM32H5):
 *    unlock   KEYR = KEY1, KEY2 (CR.LOCK clears)
 *    erase    CR = PER | page number | bank, then STRT; wait BSY = 0
 *    program  CR = PG, then write 4 x 32-bit words to a 16-byte aligned address: the
 *             write buffer fills and the 128-bit word is programmed by itself; wait BSY
 *    errors   SR: WRPERR, PGSERR, STRBERR, INCERR; cleared through CCR
 *    lock     CR.LOCK = 1 again
 *  After an erase or a write the instruction cache (which also caches data read from
 *  flash) is invalidated, so the next read sees the new content.
 *  FLASH_ACR.WRHIGHFREQ (programming delay for 144 MHz) is set by clock_init().
 */
#include <stddef.h>
#include "calstore.h"

#define REC_MAGIC       0x314C4143UL        /* "CAL1" in memory order */
#define REC_WORDS       8U                  /* 32 bytes */
#define ERASED          0xFFFFFFFFUL

typedef struct {
    uint32_t magic;
    uint32_t seq;
    float    gain;
    float    offset_mv;
    uint32_t valid;
    uint32_t points;
    uint32_t spare;
    uint32_t crc;
} CalRecord;

typedef union {
    CalRecord r;
    uint32_t  w[REC_WORDS];
} CalSlot;

static uint32_t          last_error;
static volatile uint32_t ecc_error;          /* set by NMI_Handler on an ECC double error */

/* =========================================================================
 *  Flash access. On the board: the real controller. In the PC test
 *  (CALSTORE_HOST_TEST) these are replaced by a RAM copy of the page.
 * ========================================================================= */
#ifndef CALSTORE_HOST_TEST

#include "stm32c5xx.h"
#include "clock.h"

#define FLASH_KEY1          0x45670123UL
#define FLASH_KEY2          0xCDEF89ABUL
#define FLASH_SR_ERRORS     (FLASH_SR_WRPERR | FLASH_SR_PGSERR | FLASH_SR_STRBERR | FLASH_SR_INCERR)
#define FLASH_CCR_ERRORS    (FLASH_CCR_CLR_WRPERR | FLASH_CCR_CLR_PGSERR | FLASH_CCR_CLR_STRBERR \
                             | FLASH_CCR_CLR_INCERR | FLASH_CCR_CLR_EOP)
#define ERASE_TIMEOUT_MS    100U            /* page erase: a few ms */
#define PROGRAM_TIMEOUT_MS  10U             /* 128-bit word: well under 1 ms */

/* Page given by the linker script (CALIB region) */
extern const uint8_t __calib_start[];
extern const uint8_t __calib_size[];
#define PAGE_ADDR       ((uint32_t)(uintptr_t)__calib_start)
#define PAGE_SIZE       ((uint32_t)(uintptr_t)__calib_size)

static inline uint32_t read_word(uint32_t offset)
{
    return *(const volatile uint32_t *)(uintptr_t)(PAGE_ADDR + offset);
}

static void cache_invalidate(void)
{
    ICACHE->CR |= ICACHE_CR_CACHEINV;
    for (uint32_t i = 0U; (i < 100000UL) && ((ICACHE->SR & ICACHE_SR_BUSYF) != 0U); i++) {
    }
}

static BareM_StatusTypeDef wait_idle(uint32_t timeoutMs)
{
    uint32_t t0 = tick_ms();
    while ((FLASH->SR & (FLASH_SR_BSY | FLASH_SR_WBNE | FLASH_SR_DBNE)) != 0U) {
        if ((tick_ms() - t0) >= timeoutMs) {
            last_error = FLASH->SR;
            return Bare_TIMEOUT;
        }
    }
    if ((FLASH->SR & FLASH_SR_ERRORS) != 0U) {
        last_error = FLASH->SR;
        FLASH->CCR = FLASH_CCR_ERRORS;
        return Bare_ERROR;
    }
    return Bare_OK;
}

static void flash_unlock(void)
{
    if ((FLASH->CR & FLASH_CR_LOCK) != 0U) {
        FLASH->KEYR = FLASH_KEY1;
        FLASH->KEYR = FLASH_KEY2;
    }
}

static void flash_lock(void)
{
    FLASH->CR |= FLASH_CR_LOCK;
}

/* Page number and bank of our page. With SWAP_BANK = 1 (option byte) the two banks are
 * exchanged in the memory map, so the bank select bit is inverted. */
static uint32_t page_cr_bits(void)
{
    const uint32_t bank_size = (FLASH_SIZE_MAX / 2U);
    uint32_t off   = PAGE_ADDR - FLASH_BASE;
    uint32_t bank2 = (off >= bank_size) ? 1U : 0U;
    if ((FLASH->OPTSR_CUR & FLASH_OPTSR_CUR_SWAP_BANK) != 0U) {
        bank2 ^= 1U;
    }
    uint32_t page = (off % bank_size) / FLASH_PAGE_SIZE;
    return ((page << FLASH_CR_PNB_Pos) & FLASH_CR_PNB) | ((bank2 != 0U) ? FLASH_CR_BKSEL : 0U);
}

static BareM_StatusTypeDef flash_erase_page(void)
{
    BareM_StatusTypeDef st = wait_idle(ERASE_TIMEOUT_MS);
    if (st != Bare_OK) {
        return st;
    }
    flash_unlock();
    FLASH->CCR = FLASH_CCR_ERRORS;
    FLASH->CR  = FLASH_CR_PER | page_cr_bits();
    FLASH->CR |= FLASH_CR_STRT;
    st = wait_idle(ERASE_TIMEOUT_MS);
    FLASH->CR &= ~(FLASH_CR_PER | FLASH_CR_PNB | FLASH_CR_BKSEL);
    flash_lock();
    cache_invalidate();
    return st;
}

/* Program 'n' 128-bit words (4 x 32 bits each) at 'offset' (16-byte aligned) */
static BareM_StatusTypeDef flash_program(uint32_t offset, const uint32_t *words, uint32_t n)
{
    BareM_StatusTypeDef st = wait_idle(PROGRAM_TIMEOUT_MS);
    if (st != Bare_OK) {
        return st;
    }
    flash_unlock();
    FLASH->CCR = FLASH_CCR_ERRORS;
    FLASH->CR |= FLASH_CR_PG;
    for (uint32_t q = 0U; (q < n) && (st == Bare_OK); q++) {
        volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(PAGE_ADDR + offset + (q * 16U));
        for (uint32_t i = 0U; i < 4U; i++) {
            dst[i] = words[(q * 4U) + i];       /* 4th word: the 128-bit write starts */
        }
        __DSB();
        st = wait_idle(PROGRAM_TIMEOUT_MS);
    }
    FLASH->CR &= ~FLASH_CR_PG;
    flash_lock();
    cache_invalidate();
    return st;
}

/* ECC double error on a flash read (for example a record half-written when the power
 * failed): the hardware raises an NMI. Note it, clear it, return: the read gave wrong
 * data, and the caller skips that record. Any other NMI: stop here (as before). */
void NMI_Handler(void);
void NMI_Handler(void)
{
    if ((FLASH->ECCDETR & FLASH_ECCDETR_ECCD) != 0U) {
        FLASH->ECCDETR = FLASH_ECCDETR_ECCD;    /* write 1 to clear */
        ecc_error = 1U;
        return;
    }
    for (;;) {
    }
}

#else   /* CALSTORE_HOST_TEST: provided by the test program */
extern uint32_t            host_page_size;
uint32_t                   read_word(uint32_t offset);
BareM_StatusTypeDef        flash_erase_page(void);
BareM_StatusTypeDef        flash_program(uint32_t offset, const uint32_t *words, uint32_t n);
#define PAGE_SIZE          host_page_size
#endif

#ifdef CALSTORE_HOST_TEST
void calstore_host_nmi(void);                   /* the test's "ECC double error" */
void calstore_host_nmi(void)
{
    ecc_error = 1U;
}
#endif

/* =========================================================================
 *  Records
 * ========================================================================= */

#define SLOTS   (PAGE_SIZE / (REC_WORDS * 4U))

/* CRC-32 (IEEE, reflected, as in zip / Ethernet), bitwise: small and fast enough here */
static uint32_t crc32(const uint32_t *w, uint32_t nwords)
{
    uint32_t crc = 0xFFFFFFFFUL;
    for (uint32_t i = 0U; i < nwords; i++) {
        uint32_t v = w[i];
        for (uint32_t b = 0U; b < 32U; b++) {
            uint32_t bit = (crc ^ v) & 1U;
            crc = (crc >> 1) ^ ((bit != 0U) ? 0xEDB88320UL : 0U);
            v >>= 1;
        }
    }
    return ~crc;
}

/* Values a SAVE could have written (it only stores lines that passed calib.c's checks) */
static uint32_t plausible(const CalRecord *r)
{
    if (r->valid == 0U) {
        return 1U;                              /* "no correction" */
    }
    float g = r->gain - 1.0f;
    float o = r->offset_mv;
    if (g < 0.0f) { g = -g; }
    if (o < 0.0f) { o = -o; }
    return ((g <= CAL_MAX_GAIN_ERR) && (o <= CAL_MAX_OFFSET_MV)) ? 1U : 0U;
}

/* Read slot i. Returns 1 = all erased (end of the log), 0 = something written.
 * *ok = 1 if it is a complete, correct record (magic, CRC, no ECC error, plausible values). */
static uint32_t read_slot(uint32_t i, CalSlot *s, uint32_t *ok)
{
    uint32_t erased = 1U;
    ecc_error = 0U;
    for (uint32_t k = 0U; k < REC_WORDS; k++) {
        s->w[k] = read_word((i * REC_WORDS * 4U) + (k * 4U));
        if (s->w[k] != ERASED) {
            erased = 0U;
        }
    }
    *ok = ((erased == 0U) && (ecc_error == 0U) && (s->r.magic == REC_MAGIC)
           && (s->r.crc == crc32(s->w, REC_WORDS - 1U)) && (plausible(&s->r) != 0U)) ? 1U : 0U;
    if (ecc_error != 0U) {
        erased = 0U;                            /* damaged, not free */
    }
    return erased;
}

/* Scan the log: index of the last valid record (or -1), and of the first free slot
 * (SLOTS if the page is full) */
static void scan(int32_t *last_valid, uint32_t *first_free, CalSlot *best)
{
    *last_valid = -1;
    *first_free = SLOTS;
    for (uint32_t i = 0U; i < SLOTS; i++) {
        CalSlot  s;
        uint32_t ok;
        if (read_slot(i, &s, &ok) != 0U) {
            *first_free = i;                    /* end of the log */
            return;
        }
        if (ok != 0U) {
            *last_valid = (int32_t)i;
            *best = s;
        }
    }
}

/* =========================================================================
 *  Public functions
 * ========================================================================= */

BareM_StatusTypeDef CalStore_Load(Cal_Line *line, uint32_t *points)
{
    int32_t  last;
    uint32_t free_slot;
    CalSlot  best;

    line->gain      = 1.0f;
    line->offset_mv = 0.0f;
    line->valid     = 0U;
    *points         = 0U;

    scan(&last, &free_slot, &best);
    if (last < 0) {
        return Bare_ERROR;
    }
    if (best.r.valid != 0U) {
        line->gain      = best.r.gain;
        line->offset_mv = best.r.offset_mv;
        line->valid     = 1U;
        *points         = best.r.points;
    }
    return Bare_OK;
}

BareM_StatusTypeDef CalStore_Save(const Cal_Line *line, uint32_t points)
{
    int32_t  last;
    uint32_t slot;
    CalSlot  prev;
    CalSlot  rec;

    last_error = 0U;
    scan(&last, &slot, &prev);

    rec.r.magic     = REC_MAGIC;
    rec.r.seq       = (last >= 0) ? (prev.r.seq + 1U) : 1U;
    rec.r.gain      = (line->valid != 0U) ? line->gain : 1.0f;
    rec.r.offset_mv = (line->valid != 0U) ? line->offset_mv : 0.0f;
    rec.r.valid     = (line->valid != 0U) ? 1U : 0U;
    rec.r.points    = (line->valid != 0U) ? points : 0U;
    rec.r.spare     = 0U;
    rec.r.crc       = crc32(rec.w, REC_WORDS - 1U);

    if (slot >= SLOTS) {                        /* page full: start a new log */
        BareM_StatusTypeDef st = flash_erase_page();
        if (st != Bare_OK) {
            return Bare_ERROR;
        }
        slot = 0U;
    }

    if (flash_program(slot * REC_WORDS * 4U, rec.w, REC_WORDS / 4U) != Bare_OK) {
        return Bare_ERROR;
    }

    /* Read back: the record must now be the last valid one, with our content */
    CalSlot  chk;
    uint32_t ok;
    (void)read_slot(slot, &chk, &ok);
    for (uint32_t k = 0U; k < REC_WORDS; k++) {
        if (chk.w[k] != rec.w[k]) {
            ok = 0U;
        }
    }
    return (ok != 0U) ? Bare_OK : Bare_ERROR;
}

uint32_t CalStore_LastError(void)
{
    return last_error;
}
