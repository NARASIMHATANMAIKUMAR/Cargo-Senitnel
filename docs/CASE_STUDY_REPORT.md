# CASE STUDY REPORT: SMART PARCEL CONDITION MONITORING SYSTEM
**Course:** 23CSE304 – Embedded Systems  
**Academic Year:** 2026–27 (Odd Semester)  
**Department:** Computer Science and Engineering  
**Institution:** Amrita School of Computing, Amrita Vishwa Vidyapeetham  

---

## 1. Title and Project Overview

### 1.1 Case Study Title
**Design and Implementation of an ARM Cortex-M4 Based Smart Parcel Condition and Tamper Monitoring System**

### 1.2 Three-Sentence Project Summary
This project implements an intelligent, low-power in-transit parcel monitoring node using the STM32F401CC microcontroller programmed at the register and CMSIS level. The system continuously samples a 6-axis MPU-6050 IMU over I2C and a magnetic reed switch via external interrupts (NVIC EXTI0) to detect free-fall drops, severe transit shocks, spatial tumbling, and unauthorized package unsealing. Critical alerts are visually displayed on an onboard 16x2 I2C LCD and indicator LEDs, while full telemetry is transmitted across UART to a Bluetooth bridge and relayed to a cloud tracking dashboard.

---

## 2. Problem Statement & Motivation

During high-value supply chain logistics (e.g., medical reagents, precision optical lenses, premium consumer electronics), cargo experiences rough handling, unauthorized tampering, drops, and orientation shifts. Standard passive tracking tags (such as bar codes and passive RFID tags) only register transit arrival checkpoints and provide zero real-time visibility into transit conditions or package integrity.

```
Conventional Logistics:
[Warehouse Dispatch] ─── (Black Box Transit: Drops / Tampering Unnoticed) ───► [Delivery & Delayed Dispute]

Proposed Smart Parcel Architecture:
[Warehouse Dispatch] ─── (Real-Time Shock & Tamper Detection via STM32) ───► [Immediate Alerts & Proof of Handling]
```

### Key Engineering Objectives:
1. **Physical Unsealing Detection:** Fast, low-latency detection of box opening using hardware-level edge interrupts.
2. **Dynamic Impact and Shock Grading:** High-speed acceleration sampling capable of distinguishing minor handling vibrations from critical drop and impact events.
3. **Local and Remote Diagnostic Telemetry:** Immediate visual indicators for warehouse operators alongside serialized data frames for gateway relay.
4. **Adherence to Bare-Metal Embedded Standards:** Pure CMSIS direct register manipulation on ARM Cortex-M4 without heavy third-party framework overhead.

---

## 3. Hardware Architecture & Component Justification

The system leverages the STM32F401CC microcontroller ("Black Pill", ARM Cortex-M4 running at 16 MHz HSI). Peripherals have been selected to adhere strictly to the case study constraints.

### 3.1 Hardware Components and Pin Mapping

| Component | Interface / Peripheral | Microcontroller Pins | Functional Justification |
| :--- | :--- | :--- | :--- |
| **STM32F401CCU6** | Core MCU | — | ARM Cortex-M4 with FPU, 256 KB Flash, 64 KB SRAM, low power sleep capabilities. |
| **MPU-6050 (6-DOF IMU)** | I2C1 (Standard 100 kHz) | PB6 (SCL), PB7 (SDA) | 3-axis accelerometer configured for $\pm 4g$ range + 3-axis gyroscope ($\pm 250^\circ/\text{s}$) to detect shock, drops, and tumbling. |
| **1602 Character LCD (PCF8574T)** | I2C1 (Shared Bus, 0x27) | PB6 (SCL), PB7 (SDA) | Real-time diagnostic readout of system states, drop warnings, and tamper count. |
| **Magnetic Reed Switch** | Digital Input / GPIO (EXTI0) | PA0 (Internal Pull-Up) | Detects lid/container opening. Connected to NVIC EXTI0 for edge-triggered tamper capture. |
| **HC-05 Bluetooth Module** | USART2 (Asynchronous, 9600-8-N-1) | PA2 (TX), PA3 (RX) | Wireless telemetry protocol transmitting structured ASCII packets to the edge gateway. |
| **Status Indicator LEDs** | Digital Output / GPIO | PA5 (Red), PA6 (Yellow), PA7 (Blue) | Immediate visual indication: Red (Shock/Drop/Tumble), Yellow (Tamper Open), Blue (Secure). |

### 3.2 Interconnection Diagram (System Wiring)

```
                     +-------------------------------------------------+
                     |                 STM32F401CCU6                   |
                     |               (ARM Cortex-M4)                   |
                     +-------------------------------------------------+
                         |         |       |      |     |     |     |
                 +-------+         |       |      |     |     |     +-------+
                 | PB6             | PB7   | PA0  | PA2 | PA3 | PA5,PA6,PA7 | 3.3V / GND
                 | (SCL)           | (SDA) |      | (TX)| (RX)|             |
                 v                 v       |      |     |     |             |
        +-----------------------------+    |      |     |     |             |
        |          I2C1 BUS           |    |      |     |     |             |
        +--------------+--------------+    |      |     |     |             |
                       |                   |      |     |     |             |
        +--------------+-------------+     |      |     |     |             |
        |                            |     |      |     |     |             |
        v                            v     |      v     v     v             v
 +---------------+           +-----------+ |   +-----------+  +-----+  +---------+
 |   MPU-6050    |           |  PCF8574T | |   |   HC-05   |  | R,Y |  | Power   |
 |  6-Axis IMU   |           |  16x2 LCD | |   | Bluetooth |  | & B |  | Rail    |
 | (Addr: 0x68)  |           | (Addr:0x27) |   | (USART2)  |  | LEDs|  | 3.3V/5V |
 +---------------+           +-----------+ |   +-----------+  +-----+  +---------+
                                           |         |           |
                                           v         v           v
                                     +-----------+ (Serial)  (Visual)
                                     | Magnetic  |  Telemetry Alerts
                                     |   Reed    |
                                     |  Switch   |
                                     +-----------+
```

---

## 4. Firmware Design & Register-Level Implementation

The firmware is developed in Keil MDK using CMSIS core register definitions without STM32Cube HAL libraries, ensuring predictable execution cycles and transparent peripheral operations.

### 4.1 Clock and SysTick Configuration
The system utilizes the internal High-Speed Internal (HSI) RC oscillator operating at 16 MHz ($f_{\text{PCLK1}} = 16\text{ MHz}$). A 1 kHz millisecond timebase is established using the ARM Cortex-M SysTick timer:
$$\text{SysTick Reload Value} = \frac{16\,000\,000\text{ Hz}}{1000\text{ Hz}} - 1 = 15\,999$$
Every 1 ms tick increments `g_ms_ticks`, driving cooperative, non-blocking execution tasks.

### 4.2 I2C1 Bus Master Driver
I2C1 is initialized on PB6 and PB7 in standard mode ($100\text{ kHz}$):
* **Peripheral Clock Frequency:** `I2C1->CR2 = 16;` (16 MHz APB1).
* **Clock Control Register (CCR):**
  $$T_{\text{high}} = T_{\text{low}} = 5\ \mu\text{s} \implies \text{CCR} = \frac{5\ \mu\text{s}}{1 / 16\text{ MHz}} = 80$$
* **Maximum Rise Time (TRISE):**
  $$\text{TRISE} = \frac{1000\text{ ns}}{62.5\text{ ns}} + 1 = 17$$
* **Bus Lockup Recovery:** The driver includes a `I2C_TIMEOUT_CYCLES` countdown on all status flag polls (`SB`, `ADDR`, `TXE`, `RXNE`, `BTF`). If an external slave hangs the bus, `I2C1_ResetBus()` reinitializes the peripheral to prevent program lockup.

### 4.3 Nested Vector Interrupt Controller (NVIC) & EXTI0
Tamper sensing uses an external magnetic reed switch wired between PA0 and Ground, utilizing internal pull-up resistors:
* **SYSCFG Configuration:** `SYSCFG->EXTICR[0] &= ~SYSCFG_EXTICR1_EXTI0` maps EXTI0 to Port A.
* **Dual Edge Trigger:** Rising and falling edge registers (`EXTI->RTSR` and `EXTI->FTSR`) are both armed so that any change in lid position immediately triggers an interrupt.
* **NVIC Priority:** `NVIC_SetPriority(EXTI0_IRQn, 2U)` assigns priority level 2, enabling prompt service above background polling tasks.
* **Interrupt Service Routine (ISR):**
```c
void EXTI0_IRQHandler(void) {
    if ((EXTI->PR & EXTI_PR_PR0) != 0U) {
        EXTI->PR = EXTI_PR_PR0;  /* Clear pending interrupt */
        g_reed_irq_seen = 1U;    /* Flag for main loop debouncer */
    }
}
```

### 4.4 Multi-State Drop and Impact Detection FSM
To prevent false alarms caused by vehicle vibrations or loading handling, free-fall drop detection employs a two-phase Finite State Machine (FSM):

```
                     +---------------------------------------+
                     |              DROP_IDLE                |
                     | (Magnitude ≈ 1.0g under normal motion)|
                     +---------------------------------------+
                                         |
                                         | Net Accel < 0.35g
                                         | (Freefall confirmed across 2 samples)
                                         v
                     +---------------------------------------+
                     |          DROP_FREEFALL_SEEN           |
                     |      (Awaiting Ground Collision)      |
                     +---------------------------------------+
                            |                         |
          Impact > 1.8g     |                         | Window Timeout (> 1000ms)
          within 1000ms     v                         v
                     +-------------------+     +-------------------+
                     | IMPACT DETECTED!  |     |   DROP ABORTED    |
                     |  Raise Critical   |     |  (False positive  |
                     |     Drop Alert    |     |   or soft float)  |
                     +-------------------+     +-------------------+
                               |                         |
                               +------------+------------+
                                            |
                                            v
                                     Return to DROP_IDLE
                                     (2500ms cooldown)
```

1. **Phase 1 (Free-Fall Phase):** When an object enters free-fall, the vector sum of acceleration drops close to zero:
   $$A_{\text{net}}^2 = a_x^2 + a_y^2 + a_z^2 < (0.35g)^2$$
   If this low-g condition persists for 2 consecutive 10 ms samples, the state transitions from `DROP_IDLE` to `DROP_FREEFALL_SEEN`.
2. **Phase 2 (Impact Phase):** Once free-fall is identified, a 1000 ms detection window is armed. If the parcel collides with a floor or conveyor, an acceleration spike exceeds $1.8g$ ($A_{\text{net}}^2 > 1.8g^2$). The system triggers a confirmed drop alert, logs the event, flashes the red LED, and notifies the LCD and Bluetooth bridge.

### 4.5 Shake and Rotation Classification
* **Shake Thresholding:** Continuous deviation of acceleration from steady-state 1g is calculated. Sustained anomalies categorize shock into:
  * $\text{LOW}$: Normal transport vibration.
  * $\text{MEDIUM}$: Road bumps and rough handling.
  * $\text{INTENSE}$: Extreme kinetic impact.
* **Gyroscope Rotation / Tumble Detection:** Angular rates from MPU-6050 registers (`0x43..0x48`) are evaluated. If $\omega_x^2 + \omega_y^2 + \omega_z^2$ exceeds threshold limits ($> 150^\circ/\text{s}$), a package rollover/tumble incident is recorded.

---

## 5. Wireless Communication & Data Protocol

The STM32 transmits formatted ASCII telemetry over USART2 at 9600 baud (8 data bits, no parity, 1 stop bit) every 1000 ms or immediately upon an asynchronous tamper/drop trigger.

```
STM32 UART TX (PA2) ──► HC-05 Module ──► Bluetooth SPP (Wireless) ──► Android Edge Gateway
```

### 5.1 Serial Frame Structure
Each frame is structured as a comma-delimited key-value message terminated with a newline (`\r\n`):

```text
STATUS,REED:1,SHAKE:INTENSE,DROPS:2,OPENS:3,AX:120,AY:-35,AZ:8100,TUMBLE:0\r\n
```

* `REED`: `0` for Secured / Closed, `1` for Tamper Alert / Open.
* `SHAKE`: Current vibration level (`LOW`, `MEDIUM`, `INTENSE`).
* `DROPS`: Cumulative counter of confirmed free-fall impact events.
* `OPENS`: Cumulative counter of box opening tamper transitions.
* `AX, AY, AZ`: Raw 16-bit tri-axial acceleration values.
* `TUMBLE`: Flag indicating severe angular rotation or rollover.

---

## 6. Challenges Faced & Solutions Implemented

### 6.1 Mechanical Switch Contact Bouncing
* **Challenge:** Physical reed switch contacts produce electrical chatter (high-frequency toggling over a 5–20 ms window) when opened or closed, triggering dozens of erroneous EXTI0 interrupts and artificially inflating tamper counts.
* **Solution:** A hybrid interrupt-poll debouncer was developed. EXTI0 captures the initial edge instantly with minimal latency. The main loop then requires the pin state to remain consistent across 4 consecutive sample ticks ($40\text{ ms}$) before accepting a state transition and updating the counter.

### 6.2 I2C Bus Lockups During Live Hot-Plugging
* **Challenge:** If the MPU-6050 or I2C LCD backpack experiences a transient power dip or disconnected line, the hardware I2C controller can hang indefinitely waiting for the `SB` (Start Bit) or `ADDR` flags to clear.
* **Solution:** All blocking `while` loops in `I2C1_WriteByte`, `I2C1_SendAddress`, and `I2C1_ReadAck` were bounded with a cycle countdown (`I2C_TIMEOUT_CYCLES`). If a timeout occurs, `I2C1_ResetBus()` triggers a software reset on the peripheral (`I2C_CR1_SWRST`), releases SDA/SCL, and restores system execution without crashing the MCU.

### 6.3 Differentiation Between Intentional Drops and Vehicle Vibrations
* **Challenge:** Vehicle motion on rough roads produces sudden acceleration spikes exceeding $2g$, which simple peak-detector thresholds mistakenly label as package drops.
* **Solution:** Implemented the two-stage time-correlated drop detector. A high acceleration reading is **only** marked as a dropped parcel if it was immediately preceded by a verified zero-g free-fall signature within a 1000 ms time window.

---

## 7. Results and Performance Evaluation

The completed system was assembled on a breadboard prototyping platform and subjected to physical validation testing.

| Test Parameter | Observed Behavior | Benchmark Status |
| :--- | :--- | :--- |
| **Tamper Latency** | Reed switch opening detected and LCD/LED updated within $< 45\text{ ms}$. | Passed |
| **Drop Detection** | 0.5-meter vertical drops onto a cushioned surface reliably triggered drop counter increment. | Passed (10/10 trials) |
| **Vibration Filtering** | Continuous horizontal hand-shaking registered `SHAKE:INTENSE` without false drop triggers. | Passed |
| **I2C Bus Stability** | Continuous execution over 4 hours with 0 bus lockups or unhandled exceptions. | Passed |
| **Serial Telemetry Throughput** | Clean 9600-baud packet transmission with 0 dropped frames over Bluetooth link. | Passed |

---

## 8. Conclusion

The Smart Parcel Condition Monitoring System successfully satisfies all requirements specified under Course Outcome CO4 of 23CSE304. By combining CMSIS register-level programming on the ARM Cortex-M4, robust peripheral management (I2C, USART, GPIO, and NVIC EXTI), and responsive edge-gateway communication, the prototype delivers an end-to-end embedded IoT solution ready for real-world logistical asset protection.
