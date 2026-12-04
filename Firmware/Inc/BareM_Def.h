/*
 * BareM_Def.h - Common return status for the bare-metal drivers
 *
 * Same names as the F4 drivers (Bare_OK, Bare_ERROR, Bare_TIMEOUT), plus Bare_BUSY.
 */
#ifndef BAREM_DEF_H
#define BAREM_DEF_H

typedef enum {
    Bare_OK      = 0x00U,
    Bare_ERROR   = 0x01U,   /* bad parameter, driver not initialised */
    Bare_BUSY    = 0x02U,   /* a previous transfer did not finish in time */
    Bare_TIMEOUT = 0x03U    /* the hardware did not complete within the timeout */
} BareM_StatusTypeDef;

#endif /* BAREM_DEF_H */
