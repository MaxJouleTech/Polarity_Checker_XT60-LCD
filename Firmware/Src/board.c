/*
 * board.c - Board-level initialisation
 */
#include "board.h"

void board_init(void)
{
    RCC->AHB2ENR |= RCC_AHB2ENR_GPIOAEN | RCC_AHB2ENR_GPIOBEN;
    (void)RCC->AHB2ENR;                     /* read back: clock is active */
}
