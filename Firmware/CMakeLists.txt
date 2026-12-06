cmake_minimum_required(VERSION 3.22)

project(PolarityChecker C ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)       # IntelliSense / clangd

file(GLOB APP_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/Src/*.c)

# Build month for the INFO command (version.h): build_info.c is written again at every
# build by cmake/build_info.cmake. That small file is then recompiled and the firmware
# relinked every time, even when nothing else changed (a second or so).
# The step runs cmake itself, by its FULL path: with the STM32Cube extension,
# ${CMAKE_COMMAND} can be a short name ("cube-cmake") that exists only inside VS Code,
# so a build started from a plain PowerShell window could not find it. CMAKE_ROOT is
# always the real cmake installation (<install>/share/cmake-x.y), its program is in
# <install>/bin.
set(BUILD_INFO_C ${CMAKE_BINARY_DIR}/build_info.c)
get_filename_component(CMAKE_INSTALL_BIN "${CMAKE_ROOT}/../../bin" ABSOLUTE)
find_program(BUILD_INFO_CMAKE NAMES cmake HINTS "${CMAKE_INSTALL_BIN}" NO_DEFAULT_PATH)
if(NOT BUILD_INFO_CMAKE)
    set(BUILD_INFO_CMAKE ${CMAKE_COMMAND})
endif()
add_custom_target(build_info
    COMMAND "${BUILD_INFO_CMAKE}" -DOUT=${BUILD_INFO_C} -P ${CMAKE_SOURCE_DIR}/cmake/build_info.cmake
    BYPRODUCTS ${BUILD_INFO_C}
    VERBATIM
)

add_executable(${PROJECT_NAME}
    ${APP_SOURCES}
    ${BUILD_INFO_C}
    ${CMAKE_SOURCE_DIR}/system_stm32c5xx.c
    ${CMAKE_SOURCE_DIR}/startup_stm32c551xx.c
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/Inc
    ${CMAKE_SOURCE_DIR}/Drivers/CMSIS
    ${CMAKE_SOURCE_DIR}/Drivers/CMSIS_Device
)

target_compile_definitions(${PROJECT_NAME} PRIVATE STM32C551xx)
add_dependencies(${PROJECT_NAME} build_info)

target_compile_options(${PROJECT_NAME} PRIVATE
    -Wall -Wextra -ffunction-sections -fdata-sections
    $<$<CONFIG:Debug>:-O0 -g3>
    $<$<CONFIG:Release>:-Os -g>
)

# Communication drivers always optimised (-O2), like LVGL: their interrupt handlers
# must keep up with Mbaud rates in Debug builds too (-O0 makes them ~3x slower).
# Breakpoints inside them may then jump around; set them in the callbacks instead.
set_source_files_properties(${CMAKE_SOURCE_DIR}/Src/uart.c PROPERTIES COMPILE_OPTIONS "-O2")

# ---- LVGL (Middlewares/lvgl, git submodule at tag v9.6.0) -------------------
# Built as its own library, always optimised (-O2): the UI stays fluid in Debug
# builds too, while the application code keeps -O0 for easy debugging.
# lv_conf.h is in Inc/ (LV_CONF_INCLUDE_SIMPLE).
file(GLOB_RECURSE LVGL_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/Middlewares/lvgl/src/*.c)
add_library(lvgl STATIC ${LVGL_SOURCES})
target_include_directories(lvgl PUBLIC
    ${CMAKE_SOURCE_DIR}/Middlewares/lvgl
    ${CMAKE_SOURCE_DIR}/Inc
)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE)
target_compile_options(lvgl PRIVATE -O2 -g -ffunction-sections -fdata-sections)
target_link_libraries(${PROJECT_NAME} PRIVATE lvgl)

# Relink when the linker script changes (CMake does not track it by itself)
set_target_properties(${PROJECT_NAME} PROPERTIES
    LINK_DEPENDS ${CMAKE_SOURCE_DIR}/stm32c551xe_flash.ld)

target_link_options(${PROJECT_NAME} PRIVATE
    -T${CMAKE_SOURCE_DIR}/stm32c551xe_flash.ld
    --specs=nano.specs
    -Wl,--gc-sections
    -Wl,-Map=${PROJECT_NAME}.map
    -Wl,--print-memory-usage
)

# .hex / .bin next to the .elf, and a size summary after each build.
# objcopy and size are taken from the compiler's own folder, so the build also
# works from a terminal where the toolchain is not on PATH.
get_filename_component(ARM_TOOLCHAIN_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
find_program(ARM_OBJCOPY arm-none-eabi-objcopy HINTS "${ARM_TOOLCHAIN_BIN}" REQUIRED)
find_program(ARM_SIZE    arm-none-eabi-size    HINTS "${ARM_TOOLCHAIN_BIN}" REQUIRED)

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND "${ARM_OBJCOPY}" -O ihex   $<TARGET_FILE:${PROJECT_NAME}> ${PROJECT_NAME}.hex
    COMMAND "${ARM_OBJCOPY}" -O binary $<TARGET_FILE:${PROJECT_NAME}> ${PROJECT_NAME}.bin
    COMMAND "${ARM_SIZE}" $<TARGET_FILE:${PROJECT_NAME}>
    VERBATIM
)
