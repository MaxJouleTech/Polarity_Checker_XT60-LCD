# Writes build_info.c with the month and year of the build, e.g. "Dec 2026".
# Run at every build by the build_info target in CMakeLists.txt; OUT = file to write.
# The month name comes from this list (not from the PC's language settings).
string(TIMESTAMP MONTH "%m")
string(TIMESTAMP YEAR "%Y")
set(NAMES Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec)
math(EXPR IDX "${MONTH} - 1")
list(GET NAMES ${IDX} MONTH_NAME)
file(WRITE "${OUT}"
"/* Written by cmake/build_info.cmake at every build: do not edit */\n"
"#include \"version.h\"\n"
"const char fw_build_date[] = \"${MONTH_NAME} ${YEAR}\";\n")
