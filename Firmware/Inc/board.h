/*
 * board.h - Polarity Checker V1 pin map (STM32C551KEU6, UFQFPN32)
 *
 * The only place where pins are defined. Checked against Pol_Checker_1.pdf
 * and ST's pinout data for the C551KxU (alternate function numbers).
 */
#ifndef BOARD_H
#define BOARD_H

#include "stm32c5xx.h"

/* ---- Display: ER-TFT0.90-1 (ST7735P3) on SPI1, transmit only ---------- */
#define LCD_SPI             SPI1
#define LCD_SPI_AF          5U              /* SPI1 on PA5/PA7 = AF5 */

#define LCD_SCK_PORT        GPIOA           /* pin 11 */
#define LCD_SCK_PIN         5U
#define LCD_SDA_PORT        GPIOA           /* pin 13, SPI1_MOSI */
#define LCD_SDA_PIN         7U
#define LCD_CS_PORT         GPIOA           /* pin 10 */
#define LCD_CS_PIN          4U
#define LCD_DC_PORT         GPIOA           /* pin 12 */
#define LCD_DC_PIN          6U
#define LCD_RST_PORT        GPIOB           /* pin 14, 10k pull-up */
#define LCD_RST_PIN         0U

/* ---- Backlight: Q1 gate, R13 100k pull-down --------------------------- */
#define LCD_BL_PORT         GPIOB           /* pin 15 */
#define LCD_BL_PIN          1U
#define LCD_BL_AF           2U              /* TIM5_CH4 (PWM, later) */

/* ---- Debug UART: USART1 -> STLINK-V3 virtual COM port ----------------- */
#define DBG_UART            USART1
#define DBG_UART_AF         7U
#define DBG_TX_PORT         GPIOB           /* pin 29 */
#define DBG_TX_PIN          6U
#define DBG_RX_PORT         GPIOB           /* pin 30 */
#define DBG_RX_PIN          7U

/* ---- Voltage sensing (ADC1/ADC2 channels 0 and 1) --------------------- */
#define ADC_A_PORT          GPIOA           /* pin 6, IN0 */
#define ADC_A_PIN           0U
#define ADC_B_PORT          GPIOA           /* pin 7, IN1 */
#define ADC_B_PIN           1U

void board_init(void);                      /* GPIO port clocks */

/* Unique 96-bit chip ID, written by ST at manufacturing (different on every chip):
 * uid[0] = bits 31..0, uid[1] = bits 63..32, uid[2] = bits 95..64 */
void board_uid(uint32_t uid[3]);

#endif /* BOARD_H */
