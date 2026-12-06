/*
 *  ***  Firmware name and version  ***
 *
 *  Sent by the HELP and INFO commands (calmode.c), with the build month below. Change FW_VERSION by hand for each
 *  release given out: V1.0, V1.1, ... V2.0.
 */
#ifndef VERSION_H
#define VERSION_H

#define FW_NAME     "Polarity Checker"
#define FW_VERSION  "V1.0"

/* Month and year of the build, e.g. "Dec 2026". Not written by hand:
 * cmake/build_info.cmake writes build/<preset>/build_info.c at every build. */
extern const char fw_build_date[];

#endif /* VERSION_H */
