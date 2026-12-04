/*
 * gpio.h - Small register-level GPIO helpers (inline, no state)
 *
 * The port clock must be enabled before use (see board_init()).
 */
#ifndef GPIO_H
#define GPIO_H

#include <stdint.h>
#include "stm32c5xx.h"

typedef enum {
    GPIO_MODE_INPUT  = 0U,
    GPIO_MODE_OUTPUT = 1U,
    GPIO_MODE_AF     = 2U,
    GPIO_MODE_ANALOG = 3U          /* reset state of every pin */
} gpio_mode_t;

typedef enum {
    GPIO_SPEED_LOW    = 0U,
    GPIO_SPEED_MEDIUM = 1U,
    GPIO_SPEED_HIGH   = 2U,
    GPIO_SPEED_VHIGH  = 3U
} gpio_speed_t;

typedef enum {
    GPIO_PULL_NONE = 0U,
    GPIO_PULL_UP   = 1U,
    GPIO_PULL_DOWN = 2U
} gpio_pull_t;

static inline void gpio_set_mode(GPIO_TypeDef *port, uint32_t pin, gpio_mode_t mode)
{
    port->MODER = (port->MODER & ~(3UL << (pin * 2U))) | ((uint32_t)mode << (pin * 2U));
}

static inline void gpio_set_speed(GPIO_TypeDef *port, uint32_t pin, gpio_speed_t speed)
{
    port->OSPEEDR = (port->OSPEEDR & ~(3UL << (pin * 2U))) | ((uint32_t)speed << (pin * 2U));
}

static inline void gpio_set_pull(GPIO_TypeDef *port, uint32_t pin, gpio_pull_t pull)
{
    port->PUPDR = (port->PUPDR & ~(3UL << (pin * 2U))) | ((uint32_t)pull << (pin * 2U));
}

/* Select alternate function af (0..15) and switch the pin to AF mode */
static inline void gpio_set_af(GPIO_TypeDef *port, uint32_t pin, uint32_t af)
{
    uint32_t idx   = pin >> 3;
    uint32_t shift = (pin & 7U) * 4U;
    port->AFR[idx] = (port->AFR[idx] & ~(0xFUL << shift)) | ((af & 0xFUL) << shift);
    gpio_set_mode(port, pin, GPIO_MODE_AF);
}

static inline void gpio_high(GPIO_TypeDef *port, uint32_t pin)   { port->BSRR = 1UL << pin; }
static inline void gpio_low(GPIO_TypeDef *port, uint32_t pin)    { port->BSRR = 1UL << (pin + 16U); }
static inline void gpio_toggle(GPIO_TypeDef *port, uint32_t pin) { port->ODR ^= 1UL << pin; }
static inline uint32_t gpio_read(const GPIO_TypeDef *port, uint32_t pin) { return (port->IDR >> pin) & 1UL; }

#endif /* GPIO_H */
