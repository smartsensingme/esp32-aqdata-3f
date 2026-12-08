# ESP32-S3 High-Performance Digital Control Architecture

*Read this in other languages: [Português](README.pt-br.md)*

An ultra-low latency, bare-metal optimized digital control architecture for the ESP32-S3. This project demonstrates how to implement a **timing-sensitive Proportional-Resonant (PR) controller** for a single-phase system (phase R), coupled with a fixed-rate 60 Hz sine-wave lookup table and USB console telemetry.

## Core Architecture

The ADC DMA interrupt and control owner task run on Core 1. RMS processing and diagnostic presentation run on Core 0. Affinity reduces competition, but interrupts, shared kernel locks and flash/cache behavior can still introduce jitter; the measured results are not a hard real-time guarantee.

- **Core 1:** Processes one single-channel ADC frame (phase R) at 14.4 kHz, runs PR+I directly on the raw calibrated ADC error (without FIR filtering), and writes the single MCP4922 DAC (channel A = phase R, channel B = neutral). In demo mode, a 240-entry LUT supplies a 60 Hz sine output on channel A. The dedicated SPI bus remains reserved; DAC hardware waits have bounded polling and checked errors.
- **Core 0:** Captures RMS through an atomic buffer handoff and polls for completion once per tick. RMS logs and diagnostic presentation run here. Wi-Fi/MQTT support has been removed.

## Key Features

- **Continuous ADC DMA Triggering**: Releases the control task from ADC DMA frame callbacks. Sampling time and callback/task execution time are distinct.
- **Exact 60 Hz LUT Cadence**: The ADC controller is configured for 14.4 kHz on channel R (`ADC_CHANNEL_3`, 1 conversion per frame), yielding exactly 240 samples per 60 Hz cycle. A 240-sample LUT advances by one entry per frame in demo mode.
- **Bare-Metal SPI DAC Driver**: Uses direct SPI/GPIO register writes for a single MCP4922 chip (`CS1`) with exclusive bus ownership, bounded hardware-busy waits and error handling. Measured stage costs and limitations are recorded in the diagnostic reports.
- **Proportional-Resonant (PR) Controller**: Reusable damped multi-resonant `esp_pr` component with a shared proportional gain, per-branch tuning, output limits and configurable anti-windup. See [API, equations and tests](components/esp_pr/README.md).
- **Real-Time Diagnostics**: `esp_rt_diagnostics` accumulates timings, overruns, and ADC events in the control task. `esp_rt_diagnostics_reporter` moves snapshots to a Core 0 task and classifies windows that may have been affected by reporter logging.

## Project Structure

* `managed_components/esp_mcp4922/`: Git-managed MCP4922 driver, pinned in `main/idf_component.yml`; source changes belong to its independent repository.
* `components/esp_pr/`: Reusable multi-resonant PR controller and host tests.
* `main/app_control.c`: Application tuning, direct `esp_pr` integration, DAC conversion, and phase R RMS calculations.
* `main/app_diagnostics.c`: Control-loop diagnostics, ADC events, and asynchronous Core 0 presentation.
* `main/main.c`: The orchestrator. Configures the dual-core architecture, ADC DMA, and runs the high-speed critical section.

## Control-loop diagnostics

Every five-second window reports window and lifetime counters. `pool_lost` is confirmed ADC pool loss; `backlog` is recoverable accumulated work; `read_errors` means a notification did not yield a complete frame; and `cycle_overruns` compares CPU cycles with the exact 1/14400 s budget. Component microsecond deadlines are rounded up to 70 us, while cycle accounting preserves the approximately 69.44 us boundary.

`quiet` and `log-affected` describe possible interference from reporter output; neither proves absence of jitter. A sequence-tagged timestamp FIFO measures callback-to-task latency, and stage/interval summaries help locate delays. These measurements do not directly observe ADC conversion instants or the physical LDAC edge.

The checked-in configuration uses `-O2`, supported FreeRTOS/SPI/ring-buffer IRAM options, 240 MHz CPU frequency, RMS processing and logs. A true DAC transfer error stops acquisition and suspends the owner without releasing a possibly active SPI transaction; reset is required.


## Hardware Setup

* **ADC Input (ADC1)**: GPIO 4 (Phase R / `ADC_CHANNEL_3`)
* **DAC SPI (SPI2, single MCP4922)**: MOSI (GPIO 17), SCK (GPIO 18), LDAC (GPIO 21), CS1 (GPIO 15)

## How to Build and Run

1. Clone the project with submodules (`git clone --recurse-submodules https://github.com/smartsensingme/esp32-aqdata-3f.git`), or run `git submodule update --init --recursive` in an existing checkout.
2. Activate your ESP-IDF v6.0 environment (`. export.sh`).
3. Build and flash:
   ```bash
   idf.py build flash monitor
   ```

---
![SmartSensing.me Logo](https://smartsensing.me/ssme-logo.png)

## 📝 Description

This project is part of the **SmartSensing.me** ecosystem and goes beyond basic examples found on the internet. Here, we apply the real fundamentals of high-performance instrumentation and embedded systems engineering.

Unlike superficial content aimed only at clicks, this repository delivers:
- **Originality:** Original implementations based on nearly 30 years of academic experience.
- **Technical Density:** Professional use of the ESP-IDF framework and FreeRTOS.
- **Didactics:** Documented and structured code for those seeking real technical evolution.

> "We transform signals from the physical world into digital intelligence, without shortcuts."

---

## 🛠️ Technologies
- **Hardware Target:** ESP32-S3
- **Framework:** ESP-IDF v5.x / v6.x
- **Language:** C / C++
- **Simulation:** LTSpice (Sensor Modeling)

---

## 👤 About the Author

**José Alexandre de França** *Adjunct Professor at the Electrical Engineering Department of UEL*

Electrical Engineer with nearly three decades of experience in undergraduate and graduate teaching. PhD in Electrical Engineering, researcher in electronic instrumentation and embedded systems developer. SmartSensing.me is my commitment to raising the level of technological education in Brazil.

- 🌐 **Website:** [smartsensing.me](https://smartsensing.me)
- 📧 **E-mail:** [info@smartsensing.me](mailto:info@smartsensing.me)
- 📺 **YouTube:** [@smartsensingme](https://youtube.com/@smartsensingme)
- 📸 **Instagram:** [@smartsensing.me](https://instagram.com/smartsensing.me)

---

## 📄 License

This project is licensed under the MIT License.

## Reusable PR component

`components/esp_pr` contains the controller and portable host tests.
`main/app_control.c` configures the shared model and independent phase states.
The initial anti-windup tracking time is 10 ms, configurable under
**Application control** in menuconfig; zero disables it. Physical-plant
tuning and control-loop timing with anti-windup still require bench validation.
See [component documentation](components/esp_pr/README.md).

## Startup offset calibration

The phase R ADC offset defaults to +1.65 V. An active-low GPIO7 at startup
requests calibration and NVS persistence (`calibration_v3`) before the control
loop starts. Both MCP4922 channels start at midpoint (2048). See the
[calibration procedure](docs/offset-calibration.md) for wiring, zero-error
conditions, configuration and failure handling.

## Controller commissioning

Single-phase R uses the provisional gains in `main/app_control.h`, directly on
the unfiltered ADC error (`esp_fir` has been removed). Only `TEST_IS_ON`
(single-phase 60 Hz sine) and `CALIB_IS_ON` (polarity check) select build modes.
Both zero run the phase R closed loop continuously. DC/RMS reports run every
10 s; detailed phase R DAC/ADC reports run every 60 s. See
[current operation](docs/operation-modes.md).

The current controller adds an I-only `esp_pid` branch in parallel with the PR.
See [PR/PID integration and commissioning](docs/pr-pid-integration.md) for
coordinated anti-windup of the summed command, AC/DC statistics, measured
1.985 kΩ current scale and remaining hardware-validation limits.

Reports separate mean, total RMS and AC RMS, including DC signals. Offset
calibration uses a trimmed mean of the raw calibrated ADC voltage, not total RMS.
See [RMS and offset calibration](docs/rms-and-offset.md).
