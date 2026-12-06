/*
 * board.c - Board-level initialisation
 */
#include "board.h"

void board_init(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_GPIOBEN;
    (void)RCC->AHB2ENR;                     /* read back: clock is active */
}

/* The ID is in the factory data area (UID_BASE = 0x08FFF800). clock_init() makes that
 * area non-cacheable with the MPU: read through the instruction cache it would cause a
 * HardFault. So call this only after clock_init(). */
void board_uid(uint32_t uid[3])
{
    const volatile uint32_t *id = (const volatile uint32_t *)UID_BASE;
    uid[0] = id[0];
    uid[1] = id[1];
    uid[2] = id[2];
}
