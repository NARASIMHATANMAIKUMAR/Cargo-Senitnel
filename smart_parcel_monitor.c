#include "stm32f4xx.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

/*
 * Smart Parcel Condition Monitor (STM32F401CC, 16 MHz HSI)
 *
 * Pinout:
 *   PB6 = I2C1_SCL, PB7 = I2C1_SDA  -> LCD (0x27) + MPU6050 (0x68)
 *   PA0 = Reed switch input (EXTI0 + pull-up, HIGH = open)
 *   PA2 = USART2_TX, PA3 = USART2_RX -> HC-05 Bluetooth (9600 baud)
 *   PA5 = Red LED (Shake/Drop/Rotation), PA6 = Yellow LED (Opened), PA7 = Blue LED (Secure)
 */

#define I2C_TIMEOUT              50000UL
#define MPU6050_ADDR             0x68U
#define LCD_ADDR                 0x27U
#define REED_OPEN_LEVEL          1U

#define REED_DEBOUNCE_SAMPLES    4U
#define SENSOR_SAMPLE_MS         10U
#define STATUS_REPORT_MS         1000U
#define LCD_REFRESH_MS           250U
#define DROP_LED_ALERT_MS        500U

/* MPU6050 thresholds (+/-4g = 8192 LSB/g, +/-250 dps = 131 LSB/dps) */
#define SHAKE_MED_TH             1200L
#define SHAKE_HIGH_TH            3500L
#define SHAKE_CLEAR_TH           500L
#define SHAKE_CONFIRM_N          2U
#define SHAKE_CLEAR_N            5U

#define FREEFALL_RAW             2867L    /* ~0.35g */
#define IMPACT_RAW               14746L   /* ~1.80g */
#define FREEFALL_CONFIRM_N       2U
#define DROP_WINDOW_MS           1000U
#define DROP_COOLDOWN_MS         2500U
#define ROTATION_TH_SQ           556016400UL /* (180 dps * 131)^2 */
#define ROTATION_COOLDOWN_MS     1500U

/* Active-high LEDs on GPIOA */
#define LED_RED                  (1U << 5)
#define LED_YELLOW               (1U << 6)
#define LED_BLUE                 (1U << 7)
#define LED_ALL                  (LED_RED | LED_YELLOW | LED_BLUE)

/* PCF8574 LCD bits */
#define LCD_RS                   (1U << 0)
#define LCD_EN                   (1U << 2)
#define LCD_BL                   (1U << 3)

typedef enum { SHAKE_LOW = 0, SHAKE_MEDIUM, SHAKE_INTENSE } ShakeLevel_t;
typedef enum { REED_CLOSED = 0, REED_OPEN } ReedState_t;

static volatile uint32_t g_ms = 0;
static volatile uint8_t  g_reed_irq = 0;
static uint32_t g_open_count = 0;
static uint8_t  g_mpu_ok = 0;

/* ------------------------- SysTick & Delay ------------------------- */

void SysTick_Handler(void) {
    g_ms++;
}

static void delay_ms(uint32_t ms) {
    uint32_t start = g_ms;
    while ((uint32_t)(g_ms - start) < ms) {}
}

/* ------------------------- USART2 (HC-05) ------------------------- */

static void BT_Init(void) {
    // 1. Enable GPIOA & USART2 clocks
    RCC->AHB1ENR |= (1U << 0);
    RCC->APB1ENR |= (1U << 17);

    // 2. Set PA2 (TX) and PA3 (RX) to Alternate Function AF7
    GPIOA->MODER &= ~((3U << 4) | (3U << 6));
    GPIOA->MODER |=  ((2U << 4) | (2U << 6));
    GPIOA->AFR[0] &= ~((0xFU << 8) | (0xFU << 12));
    GPIOA->AFR[0] |=  ((7U << 8) | (7U << 12));

    // 3. Configure 9600 baud at 16 MHz and enable TX/RX
    USART2->CR1 = 0;
    USART2->BRR = 0x0683U;
    USART2->CR1 = USART_CR1_TE | USART_CR1_RE | USART_CR1_UE;
}

static void BT_Send(const char *s) {
    while (*s != '\0') {
        uint32_t t = 1000000UL;
        while (!(USART2->SR & USART_SR_TXE)) {
            if (--t == 0U) return;
        }
        USART2->DR = (uint8_t)(*s++);
    }
}

/* ------------------------- I2C1 (PB6/PB7) ------------------------- */

static void I2C1_Init(void) {
    // 1. Enable GPIOB & I2C1 clocks
    RCC->AHB1ENR |= (1U << 1);
    RCC->APB1ENR |= (1U << 21);

    // 2. Set PB6 (SCL) and PB7 (SDA) to AF4, open-drain, pull-up
    GPIOB->MODER &= ~((3U << 12) | (3U << 14));
    GPIOB->MODER |=  ((2U << 12) | (2U << 14));
    GPIOB->OTYPER |= (1U << 6) | (1U << 7);
    GPIOB->OSPEEDR |= (3U << 12) | (3U << 14);
    GPIOB->PUPDR &= ~((3U << 12) | (3U << 14));
    GPIOB->PUPDR |=  ((1U << 12) | (1U << 14));
    GPIOB->AFR[0] &= ~((0xFU << 24) | (0xFU << 28));
    GPIOB->AFR[0] |=  ((4U << 24) | (4U << 28));

    // 3. Configure I2C1 for 100 kHz at 16 MHz PCLK1
    I2C1->CR1 |= I2C_CR1_SWRST;
    I2C1->CR1 &= ~I2C_CR1_SWRST;
    I2C1->CR2 = 16U;
    I2C1->CCR = 80U;
    I2C1->TRISE = 17U;
    I2C1->CR1 = I2C_CR1_PE;
}

static void I2C1_Reset(void) {
    I2C1->CR1 &= ~I2C_CR1_PE;
    for (volatile uint32_t i = 0; i < 100U; i++) {}
    I2C1->CR1 |= I2C_CR1_PE;
}

static uint8_t I2C1_Start(void) {
    uint32_t t = I2C_TIMEOUT;
    I2C1->CR1 |= I2C_CR1_START;
    while (!(I2C1->SR1 & I2C_SR1_SB)) {
        if (--t == 0U) { I2C1_Reset(); return 1U; }
    }
    return 0U;
}

static void I2C1_Stop(void) {
    I2C1->CR1 |= I2C_CR1_STOP;
}

static uint8_t I2C1_Addr(uint8_t addr, uint8_t read) {
    uint32_t t = I2C_TIMEOUT;
    I2C1->DR = (uint8_t)((addr << 1U) | (read ? 1U : 0U));
    while (!(I2C1->SR1 & I2C_SR1_ADDR)) {
        if (I2C1->SR1 & I2C_SR1_AF) {
            I2C1->SR1 &= ~I2C_SR1_AF;
            I2C1_Stop();
            return 1U;
        }
        if (--t == 0U) { I2C1_Reset(); return 1U; }
    }
    (void)I2C1->SR1;
    (void)I2C1->SR2;
    return 0U;
}

static uint8_t I2C1_Write(uint8_t data) {
    uint32_t t = I2C_TIMEOUT;
    while (!(I2C1->SR1 & I2C_SR1_TXE)) {
        if (--t == 0U) { I2C1_Reset(); return 1U; }
    }
    I2C1->DR = data;
    t = I2C_TIMEOUT;
    while (!(I2C1->SR1 & I2C_SR1_BTF)) {
        if (--t == 0U) { I2C1_Reset(); return 1U; }
    }
    return 0U;
}

static uint8_t I2C1_ReadByte(uint8_t *data, uint8_t ack) {
    uint32_t t = I2C_TIMEOUT;
    if (ack) I2C1->CR1 |= I2C_CR1_ACK;
    else     I2C1->CR1 &= ~I2C_CR1_ACK;

    while (!(I2C1->SR1 & I2C_SR1_RXNE)) {
        if (--t == 0U) { I2C1_Reset(); return 1U; }
    }
    *data = (uint8_t)I2C1->DR;
    if (!ack) I2C1_Stop();
    return 0U;
}

/* ------------------------- 16x2 I2C LCD ------------------------- */

static void LCD_WriteByte(uint8_t val) {
    if (I2C1_Start() || I2C1_Addr(LCD_ADDR, 0U)) return;
    (void)I2C1_Write(val);
    I2C1_Stop();
}

static void LCD_Nibble(uint8_t nibble, uint8_t rs) {
    uint8_t v = (uint8_t)((nibble & 0xF0U) | LCD_BL | (rs ? LCD_RS : 0U));
    LCD_WriteByte(v | LCD_EN);
    for (volatile uint32_t i = 0; i < 120U; i++) {}
    LCD_WriteByte(v & (uint8_t)~LCD_EN);
    for (volatile uint32_t i = 0; i < 120U; i++) {}
}

static void LCD_Cmd(uint8_t cmd) {
    LCD_Nibble(cmd & 0xF0U, 0U);
    LCD_Nibble((uint8_t)(cmd << 4U), 0U);
    if (cmd == 0x01U || cmd == 0x02U) delay_ms(2U);
}

static void LCD_Data(uint8_t data) {
    LCD_Nibble(data & 0xF0U, 1U);
    LCD_Nibble((uint8_t)(data << 4U), 1U);
}

static void LCD_Init(void) {
    delay_ms(50U);
    LCD_Nibble(0x30U, 0U); delay_ms(5U);
    LCD_Nibble(0x30U, 0U); delay_ms(1U);
    LCD_Nibble(0x30U, 0U); delay_ms(1U);
    LCD_Nibble(0x20U, 0U); delay_ms(1U);
    LCD_Cmd(0x28U); /* 4-bit, 2-line */
    LCD_Cmd(0x0CU); /* Display ON */
    LCD_Cmd(0x06U); /* Auto-increment */
    LCD_Cmd(0x01U); /* Clear */
}

static void LCD_PrintLine(uint8_t row, const char *text) {
    LCD_Cmd((uint8_t)(0x80U | (row == 0U ? 0x00U : 0x40U)));
    for (uint8_t i = 0; i < 16U; i++) {
        if (*text != '\0') LCD_Data((uint8_t)*text++);
        else               LCD_Data(' ');
    }
}

/* ------------------------- MPU6050 IMU ------------------------- */

static uint8_t MPU_WriteReg(uint8_t reg, uint8_t val) {
    if (I2C1_Start() || I2C1_Addr(MPU6050_ADDR, 0U)) return 1U;
    if (I2C1_Write(reg) || I2C1_Write(val)) { I2C1_Stop(); return 1U; }
    I2C1_Stop();
    return 0U;
}

static uint8_t MPU_Init(void) {
    if (MPU_WriteReg(0x6BU, 0x00U)) return 1U; /* Wake up */
    delay_ms(100U);
    if (MPU_WriteReg(0x1AU, 0x03U)) return 1U; /* DLPF ~44 Hz */
    if (MPU_WriteReg(0x19U, 0x04U)) return 1U; /* Sample rate divider */
    if (MPU_WriteReg(0x1BU, 0x00U)) return 1U; /* Gyro +/-250 dps */
    if (MPU_WriteReg(0x1CU, 0x08U)) return 1U; /* Accel +/-4g */
    return 0U;
}

static uint8_t MPU_ReadXYZ(uint8_t start_reg, int16_t *x, int16_t *y, int16_t *z) {
    uint8_t b[6];
    if (I2C1_Start() || I2C1_Addr(MPU6050_ADDR, 0U)) return 1U;
    if (I2C1_Write(start_reg)) { I2C1_Stop(); return 1U; }
    if (I2C1_Start() || I2C1_Addr(MPU6050_ADDR, 1U)) return 1U;

    for (uint8_t i = 0; i < 5U; i++) {
        if (I2C1_ReadByte(&b[i], 1U)) return 1U;
    }
    if (I2C1_ReadByte(&b[5], 0U)) return 1U;

    *x = (int16_t)(((uint16_t)b[0] << 8U) | b[1]);
    *y = (int16_t)(((uint16_t)b[2] << 8U) | b[3]);
    *z = (int16_t)(((uint16_t)b[4] << 8U) | b[5]);
    return 0U;
}

static uint32_t MagSq(int16_t x, int16_t y, int16_t z) {
    return (uint32_t)((int32_t)x * x) + (uint32_t)((int32_t)y * y) + (uint32_t)((int32_t)z * z);
}

/* ------------------------- Reed Switch & LEDs ------------------------- */

static void GPIO_Setup(void) {
    // 1. Enable GPIOA & SYSCFG clocks
    RCC->AHB1ENR |= (1U << 0);
    RCC->APB2ENR |= (1U << 14);

    // 2. Set PA0 as input with pull-up (Reed switch)
    GPIOA->MODER &= ~(3U << 0);
    GPIOA->PUPDR &= ~(3U << 0);
    GPIOA->PUPDR |=  (1U << 0);

    // 3. Configure EXTI0 on PA0 (both edges)
    SYSCFG->EXTICR[0] &= ~0xFU;
    EXTI->IMR  |= (1U << 0);
    EXTI->RTSR |= (1U << 0);
    EXTI->FTSR |= (1U << 0);
    EXTI->PR    = (1U << 0);
    NVIC_SetPriority(EXTI0_IRQn, 2U);
    NVIC_EnableIRQ(EXTI0_IRQn);

    // 4. Set PA5 (Red), PA6 (Yellow), PA7 (Blue) as outputs
    GPIOA->MODER &= ~((3U << 10) | (3U << 12) | (3U << 14));
    GPIOA->MODER |=  ((1U << 10) | (1U << 12) | (1U << 14));
    GPIOA->ODR   &= ~LED_ALL;
}

void EXTI0_IRQHandler(void) {
    if (EXTI->PR & (1U << 0)) {
        EXTI->PR = (1U << 0);
        g_reed_irq = 1U;
    }
}

static ReedState_t Reed_Read(void) {
    uint8_t pin = (GPIOA->IDR & (1U << 0)) ? 1U : 0U;
    return (pin == REED_OPEN_LEVEL) ? REED_OPEN : REED_CLOSED;
}

static const char *Shake_Str(ShakeLevel_t s) {
    if (s == SHAKE_INTENSE) return "INTENSE";
    if (s == SHAKE_MEDIUM)  return "MEDIUM";
    return "LOW";
}

static void LEDs_Update(ReedState_t reed, ShakeLevel_t shake, uint8_t rot, uint32_t now, uint32_t last_drop) {
    uint8_t drop_alert = (last_drop != 0U) && ((uint32_t)(now - last_drop) < DROP_LED_ALERT_MS);
    uint8_t red    = (shake != SHAKE_LOW) || rot || drop_alert;
    uint8_t yellow = (reed == REED_OPEN);
    uint8_t blue   = (reed == REED_CLOSED) && !red;

    GPIOA->ODR = (GPIOA->ODR & ~LED_ALL)
               | (red    ? LED_RED    : 0U)
               | (yellow ? LED_YELLOW : 0U)
               | (blue   ? LED_BLUE   : 0U);
}

/* ------------------------- Main Loop ------------------------- */

int main(void) {
    int16_t ax = 0, ay = 0, az = 0, pax = 0, pay = 0, paz = 0;
    int16_t gx = 0, gy = 0, gz = 0;
    uint8_t has_prev = 0;

    ReedState_t reed_stable, reed_cand;
    uint8_t reed_cnt = 0;

    ShakeLevel_t shake = SHAKE_LOW;
    uint8_t shake_cnt = 0, clear_cnt = 0;

    uint8_t  rot_active = 0, freefall_seen = 0, freefall_cnt = 0, err_sent = 0;
    uint32_t drop_deadline = 0, last_drop_ms = 0, last_rot_ms = 0;
    uint32_t last_lcd_ms = 0, last_status_ms = 0, last_err_ms = 0;

    char lcd1[17], lcd2[17], msg[256];

    // 1. Configure SysTick for 1 ms interrupts at 16 MHz
    SysTick->LOAD = 16000U - 1U;
    SysTick->VAL  = 0U;
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;

    // 2. Initialize peripherals
    I2C1_Init();
    BT_Init();
    GPIO_Setup();
    LCD_Init();

    LCD_PrintLine(0U, "Parcel Monitor");
    LCD_PrintLine(1U, "Initializing...");
    BT_Send("EVENT=STARTUP,STATUS=INITIALIZING\r\n");

    g_mpu_ok = (MPU_Init() == 0U) ? 1U : 0U;
    if (!g_mpu_ok) {
        LCD_PrintLine(0U, "MPU6050 ERROR");
        LCD_PrintLine(1U, "Check I2C/wiring");
        BT_Send("ERROR=MPU6050_INIT_FAILED\r\n");
    } else {
        BT_Send("EVENT=STARTUP,STATUS=READY\r\n");
    }

    reed_stable = Reed_Read();
    reed_cand   = reed_stable;

    snprintf(msg, sizeof(msg),
             "STATUS=READY,REED=%s,OPEN_COUNT=%lu,SHAKE=LOW,MPU=%s\r\n",
             (reed_stable == REED_OPEN) ? "OPEN" : "CLOSED",
             (unsigned long)g_open_count, g_mpu_ok ? "OK" : "ERROR");
    BT_Send(msg);

    while (1) {
        uint32_t now = g_ms;
        g_reed_irq = 0U;

        // 1. Reed switch debounce
        ReedState_t raw = Reed_Read();
        if (raw == reed_cand) {
            if (reed_cnt < REED_DEBOUNCE_SAMPLES) reed_cnt++;
        } else {
            reed_cand = raw;
            reed_cnt = 1U;
        }
        if (reed_cnt >= REED_DEBOUNCE_SAMPLES && reed_stable != reed_cand) {
            reed_stable = reed_cand;
            if (reed_stable == REED_OPEN) g_open_count++;
            snprintf(msg, sizeof(msg), "EVENT=%s,OPEN_COUNT=%lu,SHAKE=%s\r\n",
                     (reed_stable == REED_OPEN) ? "PARCEL_OPENED" : "PARCEL_CLOSED",
                     (unsigned long)g_open_count, Shake_Str(shake));
            BT_Send(msg);
        }

        // 2. Read MPU6050 accelerometer & gyroscope
        if (MPU_ReadXYZ(0x3BU, &ax, &ay, &az) == 0U) {
            if (!g_mpu_ok) {
                g_mpu_ok = 1U;
                err_sent = 0U;
                BT_Send("STATUS=MPU6050_RECOVERED\r\n");
            }

            int32_t motion = 0;
            if (has_prev) {
                motion = abs((int32_t)ax - pax) + abs((int32_t)ay - pay) + abs((int32_t)az - paz);
            } else {
                has_prev = 1U;
            }
            pax = ax; pay = ay; paz = az;

            // Gyroscope rotation check
            if (MPU_ReadXYZ(0x43U, &gx, &gy, &gz) == 0U) {
                if (MagSq(gx, gy, gz) >= ROTATION_TH_SQ) {
                    if (!rot_active && (last_rot_ms == 0U || (uint32_t)(now - last_rot_ms) >= ROTATION_COOLDOWN_MS)) {
                        rot_active = 1U;
                        last_rot_ms = now;
                        snprintf(msg, sizeof(msg),
                                 "EVENT=ROTATION_DETECTED,GX=%d,GY=%d,GZ=%d,OPEN_COUNT=%lu\r\n",
                                 (int)gx, (int)gy, (int)gz, (unsigned long)g_open_count);
                        BT_Send(msg);
                    }
                } else {
                    rot_active = 0U;
                }
            }

            // Freefall -> Impact drop check
            uint32_t accel_sq = MagSq(ax, ay, az);
            if (!freefall_seen) {
                if (accel_sq < (uint32_t)(FREEFALL_RAW * FREEFALL_RAW)) {
                    if (++freefall_cnt >= FREEFALL_CONFIRM_N) {
                        freefall_seen = 1U;
                        drop_deadline = now + DROP_WINDOW_MS;
                    }
                } else {
                    freefall_cnt = 0U;
                }
            } else {
                if (accel_sq >= (uint32_t)(IMPACT_RAW * IMPACT_RAW) &&
                    (last_drop_ms == 0U || (uint32_t)(now - last_drop_ms) >= DROP_COOLDOWN_MS)) {
                    snprintf(msg, sizeof(msg),
                             "EVENT=DROP_DETECTED,IMPACT=HIGH,OPEN_COUNT=%lu\r\n",
                             (unsigned long)g_open_count);
                    BT_Send(msg);
                    last_drop_ms = now;
                    freefall_seen = 0U;
                    freefall_cnt = 0U;
                } else if ((int32_t)(now - drop_deadline) >= 0) {
                    freefall_seen = 0U;
                    freefall_cnt = 0U;
                }
            }

            // Shake level with confirmation & hysteresis
            uint8_t shake_changed = 0U;
            if (motion >= SHAKE_HIGH_TH) {
                if (shake != SHAKE_INTENSE && ++shake_cnt >= SHAKE_CONFIRM_N) {
                    shake = SHAKE_INTENSE; shake_changed = 1U; clear_cnt = 0U;
                } else if (shake == SHAKE_INTENSE) {
                    shake_cnt = 0U;
                }
            } else if (motion >= SHAKE_MED_TH) {
                clear_cnt = 0U;
                if (shake == SHAKE_LOW && ++shake_cnt >= SHAKE_CONFIRM_N) {
                    shake = SHAKE_MEDIUM; shake_changed = 1U;
                } else if (shake != SHAKE_LOW) {
                    shake_cnt = 0U;
                }
            } else if (motion < SHAKE_CLEAR_TH) {
                shake_cnt = 0U;
                if (shake != SHAKE_LOW && ++clear_cnt >= SHAKE_CLEAR_N) {
                    shake = SHAKE_LOW; shake_changed = 1U; clear_cnt = 0U;
                }
            } else {
                shake_cnt = 0U;
                clear_cnt = 0U;
            }

            if (shake_changed) {
                snprintf(msg, sizeof(msg),
                         "EVENT=SHAKE_LEVEL_CHANGED,SHAKE=%s,OPEN_COUNT=%lu\r\n",
                         Shake_Str(shake), (unsigned long)g_open_count);
                BT_Send(msg);
            }
        } else {
            I2C1_Reset();
            g_mpu_ok = 0U;
            has_prev = 0U;
            if (!err_sent || (uint32_t)(now - last_err_ms) >= 5000U) {
                BT_Send("ERROR=MPU6050_READ_FAILED\r\n");
                last_err_ms = now;
                err_sent = 1U;
            }
        }

        // 3. Update LEDs
        LEDs_Update(reed_stable, shake, rot_active, now, last_drop_ms);

        // 4. Refresh 16x2 LCD every 250 ms
        if ((uint32_t)(now - last_lcd_ms) >= LCD_REFRESH_MS) {
            last_lcd_ms = now;
            if (!g_mpu_ok) {
                LCD_PrintLine(0U, "MPU6050 ERROR");
                snprintf(lcd2, sizeof(lcd2), "Open:%lu", (unsigned long)g_open_count);
                LCD_PrintLine(1U, lcd2);
            } else if (reed_stable == REED_OPEN) {
                LCD_PrintLine(0U, "PARCEL WAS OPENED");
                snprintf(lcd2, sizeof(lcd2), "Open Count:%lu", (unsigned long)g_open_count);
                LCD_PrintLine(1U, lcd2);
            } else {
                snprintf(lcd1, sizeof(lcd1), "Parcel: SECURE");
                snprintf(lcd2, sizeof(lcd2), "Shake: %-7s", Shake_Str(shake));
                LCD_PrintLine(0U, lcd1);
                LCD_PrintLine(1U, lcd2);
            }
        }

        // 5. Send 1 Hz status telemetry over Bluetooth
        if ((uint32_t)(now - last_status_ms) >= STATUS_REPORT_MS) {
            last_status_ms = now;
            snprintf(msg, sizeof(msg),
                     "STATUS=%s,REED=%s,OPEN_COUNT=%lu,SHAKE=%s,"
                     "AX=%d,AY=%d,AZ=%d,GX=%d,GY=%d,GZ=%d,ROTATION=%s,MPU=%s\r\n",
                     (reed_stable == REED_OPEN) ? "OPENED" : "SECURE",
                     (reed_stable == REED_OPEN) ? "OPEN" : "CLOSED",
                     (unsigned long)g_open_count, Shake_Str(shake),
                     (int)ax, (int)ay, (int)az, (int)gx, (int)gy, (int)gz,
                     rot_active ? "ACTIVE" : "NORMAL", g_mpu_ok ? "OK" : "ERROR");
            BT_Send(msg);
        }

        delay_ms(SENSOR_SAMPLE_MS);
    }
}
