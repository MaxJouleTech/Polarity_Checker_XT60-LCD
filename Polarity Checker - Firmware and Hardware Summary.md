# Polarity Checker XT60-LCD — Hardware and Firmware Summary

*Board V1 (Pol_Checker_1) · firmware V1.0, status as of 6 December 2026 · Max Joule*

The Polarity Checker plugs into a battery pack's XT60 lead and shows, on a small round display, whether the lead is wired the right way round (**OK**) or **REVERSED**, plus the pack voltage. It is meant for operators assembling packs, so a miswired lead is caught before it is connected to anything. The board has no battery of its own: it is powered by the pack it measures, through a diode bridge, so it works whichever way the lead is wired. The voltage reading can be calibrated from a PC terminal over the UART (section 2.12).

---

## 1. Hardware

### 1.1 Main parts

| Function         | Part                     | Notes                                                                                         |
| ---------------- | ------------------------ | --------------------------------------------------------------------------------------------- |
| MCU              | STM32C551KEU6 (UFQFPN32) | Cortex-M33, 144 MHz from the internal HSIS oscillator, no crystal                             |
| Display          | BuyDisplay ER-TFT0.90-1  | 0.9" round 128×128 TFT, ST7735P3 controller, 4-wire SPI, 12-pin FPC (J2)                      |
| Input            | XT60PW-M (J1)            | Right-angle male XT60                                                                         |
| Regulator        | LM5165Y (U1)             | Synchronous buck, fixed 3.3 V; 3–65 V input; EN tied to VIN                                   |
| Bridge           | 4 × SS110 (D1–D4)        | 1 A / 100 V Schottky; board GND = bridge negative output                                      |
| Surge protection | SMAJ51A (D5)             | TVS, 51 V standoff (continuous), ~56.7 V breakdown                                            |
| Fuses            | F1, F2, 250 mA           | One per XT60 contact; also protect against ground loops through the debugger                  |
| Backlight switch | Si2302CDS (Q1)           | Gate via R11 100 Ω from PB1; R13 100 kΩ pull-down keeps it off; LED current set by R12 = 15 Ω |
| ADC input clamps | BAV199 (D6, D7)          | Protect PA0/PA1                                                                               |
| Debug            | FTSH-107 (J3, STDC14)    | SWD + SWO + USART1 VCP for STLINK-V3                                                          |

### 1.2 Power path

XT60 → fuses F1/F2 → SS110 bridge → TVS (SMAJ51A) → LM5165Y → 3.3 V (digital) and 3.3 VA (analog, through a ferrite).

- **Lowest working voltage:** the LM5165 needs about 4.5 V at its VIN to keep 3.3 V regulated. With the two bridge diode drops added, that is **about 5 V at the XT60**. Below that the readings are still taken but the regulator starts to struggle, so the firmware shows "Low".
- **Highest voltage:** set by the TVS. 51 V is its continuous rating, so 51 V is the true limit for the board; the regulator alone would accept 65 V.
- **Current draw** (estimate): about 35–50 mA at 3.3 V, of which the backlight is about 20–30 mA. Through the buck that is roughly 10 mA from a 16 V pack. After the power-save shutdown, only the regulator's quiescent current and the MCU's Standby current remain (not measured yet).

### 1.3 Measurement front end

Each XT60 contact goes to its own identical divider (probe A → PA0, probe B → PA1):

- 220 kΩ 0.1 % in series from the XT60 contact
- 47 kΩ 1 % bias to VDDA
- 12 kΩ 0.1 % to GND
- 100 nF filter capacitor at the ADC pin

Because GND is the bridge's negative output (not either XT60 contact), each probe can sit slightly below GND. The bias to VDDA shifts the input up so the ADC can still read it. The battery voltage is the **difference** V_bat = V_A − V_B. This cancels the bridge diode drop and its temperature drift, and the **sign gives the polarity**. The bias comes from VDDA, which is also the ADC reference, so the measurement is ratiometric.

Divider constants (Thevenin): K = 0.041642 (probe gain), B = 0.194922 (bias fraction).
Measurable probe range: about −15.4 V to +63.8 V per probe, so the full 0–51 V range is covered with margin.

### 1.4 Pin map (board.h — the only place pins are defined)

| Signal              | Pin                         | Use                                                         |
| ------------------- | --------------------------- | ----------------------------------------------------------- |
| LCD_SCK             | PA5 (pin 11), AF5           | SPI1 SCK                                                    |
| LCD_SDA             | PA7 (pin 13), AF5           | SPI1 MOSI (display is write-only)                           |
| LCD_CS              | PA4 (pin 10)                | GPIO; R14 10 kΩ pull-up keeps it high in Standby            |
| LCD_DC              | PA6 (pin 12)                | GPIO, command/data                                          |
| LCD_RST             | PB0 (pin 14)                | GPIO, 10 kΩ pull-up                                         |
| BL_PWM              | PB1 (pin 15)                | Backlight on/off (GPIO now; TIM5_CH4 AF2 available for PWM) |
| ADC_A               | PA0 (pin 6)                 | ADC1 IN0, probe A                                           |
| ADC_B               | PA1 (pin 7)                 | ADC1 IN1, probe B                                           |
| USART1_TX / RX      | PB6 / PB7 (pins 29/30), AF7 | UART to the STLINK-V3 VCP: calibration commands, 115200 8N1 |
| SWDIO / SWCLK / SWO | standard                    | Debug                                                       |

### 1.5 Debugging safely (from the schematic notes)

- Normal debugging: battery **disconnected**, board powered from a bench supply on the 3.3 V / GND test pads (the STLINK-V3 has no target supply).
- Never power the board from both the debugger/bench 3.3 V and a battery at the same time.
- With a battery connected, break the ground loop: laptop on its own battery, or a USB isolator (ADuM3160) between PC and ST-Link. Otherwise, if the battery's positive or a mid-point is earthed, the debugger ground can short the battery through a bridge diode; the 250 mA fuse is what protects the PC in that case.

---

## 2. Firmware

### 2.1 Toolchain and project

- Plain C, register level, **CMSIS only (no HAL)**.
- VS Code + STM32Cube extension, CMake + Ninja, arm-none-eabi GCC.
- Project folder: `Polarity_Checker_XT60-LCD/Firmware`.
- `CMakeLists.txt`:
  - all `Src/*.c` are picked up automatically (GLOB with CONFIGURE_DEPENDS), so new files need no CMake change;
  - LVGL is built as its own static library, always at **-O2**, so the UI stays smooth in Debug builds;
  - `LINK_DEPENDS` on the linker script, so editing the `.ld` relinks;
  - post-build `objcopy` / `size` located with `find_program`;
  - a `build_info` target runs `cmake/build_info.cmake` at every build and writes `build_info.c` (build month for INFO). That small file is recompiled and the firmware relinked on every build, even when nothing else changed;
  - `uart.c` always compiled at -O2 (also in Debug).
- LVGL **9.6.0** is a git submodule in `Middlewares/lvgl`.
- Flash use: about 235 KB (Debug) / 225 KB (Release) of the 504 KB program area; the last 8 KB page is reserved for the calibration (section 2.12).

### 2.2 Source files

| File                                 | Role                                                                                         |
| ------------------------------------ | -------------------------------------------------------------------------------------------- |
| `board.h / board.c`                  | Pin map, GPIO port clocks, `board_uid()` (96-bit chip ID)                                    |
| `clock.h / clock.c`                  | 144 MHz clock, MPU region, ICACHE, 1 ms SysTick, `tick_ms()`, `delay_ms()` (sleeps with WFI) |
| `gpio.h`                             | Small inline GPIO helpers                                                                    |
| `spi.h / spi.c`                      | Reusable SPI driver for STM32C5 (polling + LPDMA)                                            |
| `uart.h / uart.c`                    | Reusable UART driver for STM32C5 (polling, interrupt, LPDMA); used by `calmode.c`            |
| `st7735.h / st7735.c`                | ST7735 display driver (blocking and non-blocking writes)                                     |
| `lv_conf.h`, `lv_port.h / lv_port.c` | LVGL configuration and display port                                                          |
| `adc.h / adc.c`                      | Reusable ADC1/ADC2 sequence driver with oversampling                                         |
| `polarity.h / polarity.c`            | Probe measurement, voltage maths, debounce                                                   |
| `ui.h / ui.c`                        | All screens: logo, main screen, zones, power-save warning                                    |
| `font_fandore_22.c`                  | Logo font subset ("Max Joule")                                                               |
| `font_volt_28.c`                     | Voltage font: Montserrat Medium 28 subset with tabular digits                                |
| `calib.h / calib.c`                  | Calibration maths: points, checks, least-squares line, apply                                 |
| `calmode.h / calmode.c`              | UART commands (READ, CAL, UNDO, SAVE, CLEAR, HELP/INFO), calibration mode, replies           |
| `calstore.h / calstore.c`            | Calibration storage in flash (record log, erase/program, CRC, ECC NMI handler)               |
| `version.h`                          | Firmware name and version (`FW_VERSION "V1.0"`), build month                                 |
| `cmake/build_info.cmake`             | Writes `build_info.c` (month and year) at every build                                        |
| `main.c`                             | Start-up sequence, measurement loop, averaging, power saving                                 |
| `stm32c551xe_flash.ld`               | Linker script, **stack 8 KB** (`STACK_SIZE = 0x2000`), CALIB region (last 8 KB page)         |

### 2.3 Clock, memory and the two HardFault lessons

- SYSCLK = HSIS 144 MHz, all buses /1, flash 4 wait states (raised *before* switching), ICACHE on.
- **Stack 8 KB:** LVGL needs it. With the original 1 KB stack the board HardFaulted at start-up (black screen). MSPLIM catches any future overflow.
- **MPU region 0 on 0x08FFF800–0x08FFF8FF (factory data), non-cacheable:** reading VREFINT_CAL through the ICACHE causes a HardFault on this family (same as the STM32H5). The region is set up before the ICACHE is enabled.

### 2.4 SPI driver (reusable for future STM32C5 projects)

Modelled on the earlier F4 drivers: **polling and DMA only, no interrupt-driven mode.**

- Polling: `SPI_Transmit`, `SPI_Receive`, `SPI_TransmitReceive`.
- DMA: `SPI_Transmit_DMA`, `SPI_Receive_DMA`, `SPI_TransmitReceive_DMA`, `SPI_Transmit16_DMA` (16-bit frames from a 2-byte-aligned buffer).
- Control: `SPI_WaitReady`, `SPI_Abort`, `SPI_SetDoneHook` (one-shot hook, so an upper driver can release CS at the end of a transfer).
- Weak callbacks: Tx / Rx / TxRx complete, Error.
- C5 specifics handled:
  - H7-style SPI: TSIZE ≤ 0xFFFE, CRCSIZE must equal the data size, AFCNTR keeps pins driven between transfers, byte-wide data register access.
  - EOTIE is enabled only from the DMA transfer-complete interrupt (EOT also covers TXC).
  - LPDMA1: CH0 = TX (request 5), CH1 = RX (request 4); CTR2 holds REQSEL only; BNDT counts bytes (≤ 65535); clean stop = suspend → wait SUSPF → reset.
- Display bus: SPI1 at 144 MHz / 8 = **18 MHz**.

### 2.4b UART driver (reusable for future STM32C5 projects)

Port of the earlier F4 driver (UART3 on STM32F469), rebuilt for the C5 USART and LPDMA and designed for high baud rates (5 Mbaud = 2 µs per byte). Same layout as the SPI driver: `UART_HwConfig` in flash, one `UART_Driver` instance per USART, BareM status codes, weak callbacks that receive the driver pointer.

- Instances: USART1/2/3, UART4/5 (LPUART1 not supported). Instance `uart1`: PB6/PB7 AF7 to the STLINK-V3 virtual COM port, LPDMA1 CH2 = TX (request 13), CH3 = RX (request 12).
- Setup: `UART_Init(&uart1, &UART_LINE_8N1(115200))`. Baud rate from SystemCoreClock and the APB prescaler (kernel clock = PCLK, the CCIPR1 reset value), PRESC for low rates, correct oversampling-by-8 formula, refuses > 2 % error. Exact at 144 MHz: 1, 2, 3, 4.5, 6, 9 Mbaud; 5 Mbaud gives 4.966 Mbaud (−0.7 %). Option `singleWire` (half-duplex on TX, needs a pull-up).
- 8-byte TX and RX FIFOs always on: a received byte can wait 8 byte times (16 µs at 5 Mbaud) instead of 1.
- Polling: `UART_Transmit`, `UART_Receive` (total timeout, count of bytes received), `UART_FlushRx`.
- Interrupt: `UART_Transmit_IT` (one interrupt per 8 bytes, FIFO empty), `UART_ReceiveToIdle_IT` (one interrupt per 4 bytes, FIFO half full; ends when full or at line idle; re-arm in the callback), `UART_AbortTransmit`, `UART_AbortReceive`. Before the callback the FIFO is moved to an 8-byte holding area, so the callback has 8 byte times; held bytes start the next buffer. Callback time limit: 16 µs at 5 Mbaud, 8.9 µs at 9 Mbaud (memcpy only; heavy work in the main loop).
- DMA: `UART_Transmit_DMA` (≤ 65 535 bytes); `UART_StartReceiveToIdle_DMA(uart, buf0, buf1, size)` (packet mode, two buffers: the DMA restarts on the other buffer before the callback, so the callback has a whole packet's time); `UART_StartReceiveToIdleOnly_DMA` (stream mode: circular buffer, chunks at idle, half and end, two callbacks on a wrap); `UART_StopReceiveToIdle_DMA`. RX channel high priority on the LPDMA.
- Circular buffer without a circular bit: a one-word LPDMA linked-list item holds the buffer address; CLLR has only UDA set (ULL = 0), so the LPDMA reloads the destination and BNDT at the end of each block and never completes.
- `UART_DeInit`: stops any transfer, disables the USART and its DMA interrupts, resets its LPDMA channels (LPDMA clock kept for the display), RCC reset + clock off, pins back to analog through the optional `lowLevelDeInit`, states RESET. **Not yet run on the board**; its self-test is ready (UART_DeInit_Test_v3).
- Documentation: `uart.h` = how to use (quick start for each mode, what decides where a message ends, how long data given to a callback stays valid, stopping); `uart.c` = how it works inside (register sequences, diagrams, reasons, recipe to add another instance).
- In stream mode IDLE only delivers sooner; message ends must come from the data (length, `\n`, COBS). Stop / Abort / DeInit give no final callback: bytes after the last callback are dropped. A ring overwrite (application too slow) is not detected.
- `uart.c` is always compiled at -O2 (CMake `set_source_files_properties`), also in Debug.
- Used by the Polarity Checker for the calibration commands (`calmode.c`: stream mode, 64-byte ring, 115200 baud, replies with `UART_Transmit_DMA`, `UART_ErrorCallback` throws away damaged bytes). Also intended for reuse in the next project (STM32C552); `main.c` has a comment pointing to the quick start in `uart.h`.
- Changes from the F4 driver: no malloc (Init and ISR), per-instance callbacks, CR1/CR3 read-modify-write protected against the interrupt, every wait bounded, BUSY instead of an endless wait in Transmit_DMA, no "-1" in the interrupt receive, FIFOs, ping-pong packet mode, bytes beyond a full packet kept for the next one (the F4 dropped them).
- Errors: `rx_errors`, `last_error`, `last_isr` and `UART_ErrorCallback`. Interrupt mode restarts the packet; DMA mode keeps the byte.
- Verified on the board (6 Dec 2026), self-test in single-wire mode, 2000 random bytes per test, display SPI DMA running as load, 7 TX/RX combinations (polling, IT, DMA packet, DMA stream): all pass at 5 Mbaud and 9 Mbaud, at full line speed (4030–4036 µs and 2225–2229 µs). Earlier at 115200 with Hercules: echo, timeouts, abort, ring wrap offsets, 200-byte burst, framing errors counted at 57600.
- Large messages (e.g. 2 KB from a PC): stream mode with a 256-byte ring, the callback appends each chunk to the application's 2 KB assembly buffer (two buffers ping-pong), message end from the data (COBS 0x00 for binary, `\n` for text), not from line idle (USB-serial adapters pause mid-message).

### 2.5 ST7735 display driver

- `ST7735_Init`, `ApplySettings`, `DisplayOn`, `FillRect`, `FillScreen`, `DrawPixel`, `FillRam`, `Sleep`.
- Non-blocking: `ST7735_WriteArea` (DMA), `IsBusy`, `WaitReady`, weak `ST7735_WriteDoneCallback`.
- Panel settings found on the board: **MADCTL = BGR (0x08), inversion on, offsets x = 2, y = 1**. RGB565 is sent as 16-bit SPI frames, MSB first, so no byte swapping is needed.
- `ST7735_Sleep`: DISPOFF, SLPIN, 5 ms.
- Init uses only the generic command set (SWRESET, SLPOUT, COLMOD 16-bit, NORON, DISPON). The vendor's gamma/power init sequence is not used; colours were tuned by eye instead.
- If the display init fails at start-up, the backlight blinks at 5 Hz as an error signal.

### 2.6 LVGL

- RGB565, 48 KB LVGL heap, 20 ms refresh, DPI 140, dark theme, asserts on.
- Two partial draw buffers of 16 lines (4 KB each); the flush callback starts `ST7735_WriteArea`, and the write-done callback calls `lv_display_flush_ready`, so drawing and sending overlap.
- Only the widgets and draw formats used are enabled (arc, bar, image, label, led, line, scale, spinner; RGB565 / ARGB8888 / A8).
- **Hardware finding:** opacity on a whole object or screen (layer rendering) did not show on the board. Fades are done per element instead (`text_opa`, `arc_opa`, `image_opa`, `border_opa`), which works.

### 2.7 ADC and measurement

- ADC1 clock = HCLK / 8 = 18 MHz; calibration at start-up.
- Sequence: IN0 (probe A), IN1 (probe B), VREFINT.
- 289-cycle sampling (16 µs, VREFINT needs > 4 µs), **×64 oversampling** → 16-bit results (full scale 65520). About 3.2 ms per measurement.
- VDDA is computed from VREFINT and the factory value VREFINT_CAL (0x08FFF810, measured at 3.300 V), so regulator tolerance cancels.
- Probe voltage: **V = VDDA × (raw/65520 − B) / K**; battery voltage V_bat = V_A − V_B.
- Polarity: |V_bat| < 1 V → no battery ("---"); V_A > V_B → **OK**; V_B > V_A → **REVERSED**.
- First reading not before 20 ms after power-up (input filter 9.16 kΩ × 100 nF settles to ½ LSB in ~10 ms; 2× margin).
- **Accuracy on the board:** 16.18 V on the checker vs 16.16 V on a Metrix MX54C (0.12 %), with no calibration.

### 2.8 Timing in `main.c`

| What                      | Value                                       | Constant                            |
| ------------------------- | ------------------------------------------- | ----------------------------------- |
| Measurement period        | 100 ms                                      | `MEASURE_PERIOD_MS`                 |
| Polarity debounce         | 3 identical readings (~0.3 s)               | `POL_STABLE_COUNT`                  |
| Voltage update            | every 500 ms, average of exactly 5 readings | `VOLT_DISPLAY_MS`, `VOLT_AVG_COUNT` |
| Readings during the logo  | every 50 ms                                 | `LOGO_MEASURE_MS`                   |
| Logo before the crossfade | 250 ms                                      | `LOGO_MS`                           |
| Power-save warning starts | 10 min after power-up or the last command   | `POWER_SAVE_AFTER_MS`               |
| Countdown                 | 60 s                                        | `POWER_SAVE_WARN_S`                 |
| Final fade-out            | 300 ms                                      | `POWER_OFF_FADE_MS`                 |
| Calibration point         | 30 readings = 3 s                           | `calmode.c`: `CAL_AVG_COUNT`        |
| Calibration mode timeout  | 10 min without a command                    | `calmode.c`: `IDLE_EXIT_MS`         |
| READ average              | last 10 readings = 1 s                      | `calmode.c`: `READ_AVG_COUNT`       |

Because readings are taken during the logo, the debounce is already complete when the main screen appears, so "OK" and the voltage appear together.

### 2.9 Screens

**Start-up logo**
- Background: Bayer 4×4 dithered vertical gradient, black at the top to very dark slate blue (0x0A1020) at the bottom. Dithering avoids visible banding at these dark levels in RGB565.
- "Max / Joule" in white, Fandore 22 px, two rows.
- Brown ring (0x8B5A2B, 5 px) drawn in two halves at once: the left half from the top down to the bottom, the right half from the bottom up to the top, meeting after 300 ms.
- Sequence: 0–50 ms text and ring fade in; ring traces until 300 ms; from 250 ms a 300 ms **crossfade**: the logo fades out while the main screen fades in.

**Main screen**
- Coloured ring (5 px) around the edge, state word, battery voltage below it.
- Voltage: "16.16 V" in a custom Montserrat 28 subset with **tabular digits** (every digit the same width), so the line never shifts when digits change. Shown with 10 mV resolution, without a sign (polarity is shown by the state word).

| Situation          | Ring                | State word                                      | Voltage                  | Word below       |
| ------------------ | ------------------- | ----------------------------------------------- | ------------------------ | ---------------- |
| No battery (< 1 V) | grey                | "---"                                           | reading shown (near 0 V) | —                |
| OK, normal         | deep green 0x008C4A | "OK" green                                      | white                    | —                |
| OK, below 5 V      | deep green          | "OK" light blue                                 | white                    | "Low" light blue |
| OK, from 49 V      | deep green          | "OK" orange                                     | light orange             | —                |
| OK, above 51 V     | deep green          | "OK" orange                                     | light orange             | "High" orange    |
| REVERSED           | dark red 0xA60F2C   | "REVERSED" red, flashing 750 ms on / 250 ms off | white                    | —                |
| Measurement error  | orange              | "ERROR"                                         | "--.-- V"                | —                |

The Low / orange / High zones apply to the OK state. All have 300 mV hysteresis (Low clears at 5.3 V, orange at 48.7 V, High at 50.7 V), so the display doesn't flicker at a boundary.

**Power-save warning**
After 10 minutes connected, the voltage and labels are replaced by "Power-saving / will turn off / in N sec", counting down 60 s. The ring keeps its polarity colour. The time is paused in calibration mode, and any command from the PC starts it again from zero (and cancels a countdown already showing).

The calibration screens are described in section 2.12.

### 2.10 Power-save shutdown

At 11 minutes: 300 ms fade-out, then `power_off()`:
1. backlight off, display DISPOFF + SLPIN;
2. interrupts disabled, SysTick stopped, all NVIC interrupts disabled and cleared;
3. **Standby** (PWR->PMCR LPMS = Standby, SLEEPDEEP, WFI).

No wake-up source is enabled: **unplugging and replugging is the only way to restart**, which is intended. In Standby the pins float, so R13 keeps the backlight MOSFET off and R14 keeps the display's CS high.

### 2.11 Fonts and licences

- **Montserrat** (voltage and labels): SIL Open Font License — fine for a commercial product.
- **Fandore** (logo): the font file says "Copyright 2022 Gelasmantra". **Check that a commercial licence covers use in a product** before production.

### 2.12 Voltage calibration over the UART

The voltage reading can be corrected from a PC terminal (Hercules, PuTTY...) on the STLINK-V3 virtual COM port. Without a calibration the reading is used as measured.

**Terminal settings:** 115200 baud, 8N1, no flow control. One command per line, ended by CR and/or LF. Commands are case-insensitive. In Hercules: click Send, then press Enter in the main window; or put `$0D$0A` after the command in the Send box. The board never sends anything on its own, with one exception (the calibration-mode timeout below).

| Command        | What it does                                                                                                              |
| -------------- | ------------------------------------------------------------------------------------------------------------------------- |
| `READ`         | Voltage now (average of the last 1 s, as on the screen) with the polarity; the raw value too when a correction is in use  |
| `CAL`          | Calibration mode: the screen shows "CAL", earlier points cleared; the answer explains the values and tells what is stored |
| `CAL <volts>`  | Add a point: the battery voltage measured with a good meter at the XT60, e.g. `CAL 24.00`. Also enters calibration mode   |
| `UNDO`         | During the 3 s of measuring: stop it. Otherwise: remove the last accepted point. Calibration mode only                    |
| `SAVE`         | Once, after the last point: the line through all the points is stored in flash, then back to the main screen              |
| `CLEAR`        | Remove all calibration points: no more correction (stored in flash too)                                                   |
| `HELP`, `INFO` | Name, version, build month, chip ID, calibration stored, list of commands (same text for both)                            |

**Points.** 1 to 4 points. A value has 0 to 3 decimals, "." or ",", optional "V" at the end (`24`, `24.5`, `24,50`, `24.000 V`); answers and screen use 2 decimals. Checked before measuring: 5–51 V, at least 3 V from the other points, at most 4. The board then averages 30 readings (3 s), all with polarity OK, and checks: PC value within 1 V of the reading, and the resulting line plausible (|gain − 1| ≤ 2 %, |offset| ≤ 1 V). Every refusal is answered with its reason.

**Maths.** corrected = gain × measured + offset, least squares through the points (1 point = offset only, gain 1). The same line is applied to the signed reading V_A − V_B, so REVERSED is not calibrated separately. While in calibration mode, the big number on the screen is corrected by the line through the points so far (what SAVE would give).

**Screens.**
- Calibration mode: title "CAL" / "CAL n" in yellow (0xFFD740), voltage near the centre, bottom row with the PC's value in light blue. Ring khaki 0x6B6B2B (red if REVERSED, orange on a measurement error, grey with no battery).
- While a point is measured (3 s) the bottom row blinks 150 ms on / 75 ms off; then "24.00 V ✓" in light blue, or "refused" in red.
- After SAVE, for 2 s: only "Calibration" / "saved" (large, light green 0x81C784) / "n point(s)", with the khaki ring erasing counterclockwise; then the main screen.
- A failed flash write shows "flash error" in red and stays in calibration mode (SAVE can be sent again).

**Leaving calibration mode:** SAVE (after the 2 s screen); 10 minutes without any command (the points not saved are dropped and the board says so on the terminal: the only message it sends on its own); unplugging (nothing saved). Power saving is paused while in calibration mode.

**Storage in flash (`calstore.c`).**
- The last 8 KB page of the program flash, 0x0807E000 (bank 2, page 31). The linker script reserves it as the CALIB region (`ROM` is 8 KB shorter; symbols `__calib_start`, `__calib_size`), so no code can be placed there. The firmware runs from bank 1, so writing bank 2 doesn't stall it.
- A log of 32-byte records (two 128-bit flash words): magic "CAL1", save counter, gain, offset, valid flag, number of points, spare, CRC-32. Every SAVE or CLEAR adds a record after the last one; at power-up the last valid record is used. 256 records per page; when full, the page is erased and the log starts again (2.5 million saves over the 10 000 erase cycles).
- SAVE writes the record and reads it back before using the new line; if the write fails, the old calibration stays and the answer gives FLASH_SR.
- Power loss during a save: the half-written record fails its CRC (or raises an ECC double error, an NMI; `NMI_Handler` in `calstore.c` notes it and returns) and is skipped, so the previous calibration stays.
- Loaded in `CalMode_Init()`, called before the start-up logo, so the first voltage shown is already corrected.
- A normal firmware download (ST-LINK, CubeProgrammer, VS Code) erases only the pages it writes, so the calibration should survive updates (to check once on the board). A full chip erase removes it.
- The chip's separate data area (64 KB extended user flash at 0x08400000 with 2 KB pages, or 48 KB high-cycle data flash at 0x09000000 with 1.5 KB pages when the EDATA_EN option bit is set) is not used: the endurance isn't needed, no option byte has to be programmed, and the erase/program sequence is the standard one. Cost: 8 KB of program space. `calstore.h` explains what would change to move there.

**Command input (`calmode.c`).**
- Received in DMA stream mode; the interrupt callback only assembles lines (max 31 characters), and the main loop executes them.
- Printable characters only; Backspace / DEL delete the last character; other control codes, 0x00, 0xFF are ignored.
- A byte flagged damaged by the UART (framing or noise error: wrong baud rate in the terminal, or a glitch on the line) throws away the bytes delivered with it and the line typed so far.
- Characters sent without Enter stay in the line until the next Enter. An unknown command is answered with the text received, e.g. `unknown command "REAREAD": send HELP for the list`, which shows any stray characters.
- Replies are sent by DMA from a 1024-byte buffer (HELP is about 890 characters, 77 ms at 115200); a new reply waits at most 150 ms for the previous one.

**Version and identification.** `version.h`: `FW_NAME "Polarity Checker"`, `FW_VERSION "V1.0"` (by hand for each release: V1.0, V1.1... V2.0). The build month ("Dec 2026") comes from `cmake/build_info.cmake`; the month name is taken from a fixed list, not from the PC's language. The chip ID is the 96-bit factory unique ID (`board_uid()`, read from the non-cacheable factory area set up by the MPU).

**Tests.** A PC test program (calmode, calib and calstore compiled for the PC, with the flash simulated in RAM including torn writes and ECC errors, and 115200-baud send times) runs 65 checks. On the board, HELP / INFO, READ and command input were checked with Hercules (6 Dec 2026).

---

## 3. Design decisions worth remembering

- **Difference measurement with VDDA bias**: one ADC, no op-amps, polarity from the sign, diode drop cancelled, ratiometric.
- **51 V upper limit** comes from the TVS, not the regulator. Orange from 49 V warns before it is reached.
- **5 V lower limit** comes from the LM5165 plus two bridge diode drops.
- **Voltage averaged over a counted 5 readings** (not a time window): steady last digit, and every update uses the same number of samples.
- **Power saving instead of a power switch**: the board drains the pack it measures (about 10 mA from 16 V), so a lead left plugged in must not flatten a pack.
- **Cell count is not guessed**: LCFX, LiPo, SVO and other chemistries are used, so voltage alone can't tell the cell count reliably.
- **Per-element fades and dithering**: chosen after testing what actually looks right on this panel.
- **Calibration over the UART, 1 to 4 points**: the 1 % bias resistors give an offset of up to about ±0.25 V on V_bat; a straight line through up to 4 points corrects offset and the small gain error. REVERSED uses the same line (only the small difference between the two probes is left).
- **Calibration stored in the last page of program flash**, not in the separate data area: no option byte, endurance far beyond need (section 2.12).
- **The board stays silent** on the UART until it receives a command (only exception: the 10-minute calibration-mode timeout).
- **115200 baud** for the commands: the HELP text (about 890 characters) takes 77 ms instead of 0.9 s at 9600.
- **No watchdog (decided 5 Dec 2026)**: every new connection is a power-up, so a frozen screen still shows the right polarity. Accepted risk: a hang (HardFault, LVGL assert, stuck DMA) would also stop the power-save shutdown. If a watchdog is ever added, the `IWDG_STDBY` option bit must be set to freeze it in Standby, otherwise it resets the board out of Standby.

---

## 4. Optional, later

- Backlight PWM on TIM5_CH4 (PB1, AF2) for adjustable brightness.
- Readout protection (RDP level 1) on production units.
- The display vendor's full init sequence (gamma, power), if BuyDisplay can supply it.
- 0.1 % bias resistors (47 kΩ) instead of 1 %: they would make the calibration mostly unnecessary.
- Run the `UART_DeInit` self-test on the board (UART_DeInit_Test_v3).
- One stale comment at the top of `main.c` ("which contact is +").

---

## 5. Quick tuning reference

| To change                                    | Where                                                              |
| -------------------------------------------- | ------------------------------------------------------------------ |
| Power-save delay / countdown                 | `main.c`: `POWER_SAVE_AFTER_MS`, `POWER_SAVE_WARN_S`               |
| Measurement rate, voltage update rate        | `main.c`: `MEASURE_PERIOD_MS`, `VOLT_DISPLAY_MS`                   |
| Polarity threshold, debounce                 | `polarity.c`: `POL_THRESHOLD_MV`; `polarity.h`: `POL_STABLE_COUNT` |
| Divider resistor values                      | `polarity.c`: `R_SERIES`, `R_BIAS`, `R_GND`                        |
| Zone limits and hysteresis                   | `ui.c`: `OK_LOW_MV`, `OK_HIGH_MV`, `OVER_MV`, `*_HYST_MV`          |
| Colours, ring width, text positions          | `ui.c`: "Look: change here" block                                  |
| Logo colours and timings                     | `ui.c`: `LOGO_*`, `CROSSFADE_MS`                                   |
| Logo duration                                | `main.c`: `LOGO_MS`                                                |
| Pins                                         | `board.h` only                                                     |
| Display orientation / colour order / offsets | `st7735.c`: `lcd1` settings                                        |
| Calibration limits (range, spacing, gain...) | `calib.h`: `CAL_MIN_MV`, `CAL_MAX_MV`, `CAL_MIN_SPACING_MV`...     |
| Calibration baud rate, timeouts, averaging   | `calmode.c`: `CAL_BAUD`, `IDLE_EXIT_MS`, `CAL_AVG_COUNT`           |
| Calibration screen colours, blink timing     | `ui.c`: `COLOR_CAL`, `RING_CAL`, `COLOR_SAVED`, `CAL_BLINK_*_MS`   |
| Firmware version                             | `version.h`: `FW_VERSION`                                          |
| Calibration flash page                       | `stm32c551xe_flash.ld`: CALIB region                               |
