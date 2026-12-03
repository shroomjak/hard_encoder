/*
 * ESP32 + TMC2208 — шаговый двигатель, ВЫСОКОСКОРОСТНОЙ РЕЖИМ
 * Порт из sketch_stepper_motor_256.ino (Arduino) в ESP-IDF.
 *
 * Аппаратно: DIR=25, STEP=26, EN=27 (LOW active), UART2 TX=17 RX=16 (PDN_UART через 1к)
 * Двигатель 17HS8401: 200 полных шагов/об, 1.8°/шаг.
 *
 * РЕЖИМ ШАГА: ПОЛНЫЙ ШАГ на входе STEP (CHOPCONF mres=8) + intpol=1 —
 * TMC2208 принимает один импульс STEP как один полный шаг и внутренне
 * интерполирует его в 256 микрошагов синусоидальных токов (microPlyer).
 * Электрически мотор работает так же плавно, как при 256 µstep, но
 * прошивке нужно в 256 раз меньше импульсов на оборот: 200 имп/об.
 *
 * ПОТОЛОК СКОРОСТИ задаёт не прошивка (50 к имп/с соответствовало бы
 * 25 000 об/мин — недостижимо), а физика мотора: у 17HS8401 (L≈3.2 мГн)
 * момент падает с оборотами; реалистично ~600–1000 об/мин при 24 В.
 * Кламп SPEED = 7200°/с (1200 об/мин вала).
 *
 * Команды по UART0 (115200, эхо, приглашение "> "):
 *   <угол>      — абсолютный угол, deg
 *   REL <угол>  — относительный
 *   ZERO        — сбросить позицию в 0
 *   STOP        — плавный тормоз v²/2a
 *   POS         — текущая/целевая позиция
 *   SPEED <deg/s>   (вал мотора; на выходе редуктора 6:1 делить на 6)
 *   ACCEL <deg/s²>
 *   CFG         — профиль и регистры TMC
 *
 * Архитектура:
 *   - CLI публикует pending_target + событие EV_CMD; таймером и профилем
 *     единолично владеет motor_task (EV_TICK — тик таймера шага).
 *   - esp_timer callback в контексте задачи → xTaskNotify (не FromISR).
 *   - Онлайн-планировщик скорости v_next = sqrt(v² ± 2a), dt = 2/(v+v_next):
 *     корректные STOP, ретаргет, смена SPEED/ACCEL на ходу, разворот
 *     через торможение.
 *   - Абсолютное расписание тиков (next_fire_us по esp_timer_get_time):
 *     латентность пробуждения задачи не накапливается в периоде шага,
 *     средняя скорость равна заданной.
 *   - current/target под критической секцией.
 */

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/*

| Режим входа STEP | mres | MOTOR_MICROSTEPS | TMC_CHOPCONF_VALUE        | шагов/об | °/шаг (вал) |
| ---------------- | ---- | ---------------- | ------------------------- | -------- | ----------- |
| полный шаг       | 8    | 1                | 0x18028055UL (как сейчас) | 200      | 1.8         |
| 1/2              | 7    | 2                | 0x17028055UL              | 400      | 0.9         |
| 1/4              | 6    | 4                | 0x16028055UL              | 800      | 0.45        |
| 1/8              | 5    | 8                | 0x15028055UL              | 1600     | 0.225       |

*/


/* ── Пины и константы двигателя ──────────────────────────────────────── */
#define MOTOR_STEP_PIN       GPIO_NUM_26
#define MOTOR_DIR_PIN        GPIO_NUM_25
#define MOTOR_EN_PIN         GPIO_NUM_27   // TMC2208 EN active LOW

#define MOTOR_FULL_STEPS     200
/* Вход STEP = полный шаг: 1 импульс = 1.8°. TMC2208 с intpol=1 растягивает
 * каждый импульс в 256 микрошагов внутри (microPlyer), поэтому плавность
 * токов сохраняется, а частота импульсов от прошивки — минимальная. */
#define MOTOR_MICROSTEPS     1
#define MOTOR_STEPS_PER_REV (MOTOR_FULL_STEPS * MOTOR_MICROSTEPS)  /* 200 */
#define MOTOR_ANGLE_PER_STEP (360.0f / MOTOR_STEPS_PER_REV)        /* 1.8° */

#define TMC_UART_NUM         UART_NUM_2
#define TMC_UART_RX_PIN      GPIO_NUM_16
#define TMC_UART_TX_PIN      GPIO_NUM_17
#define TMC_UART_BAUD        115200

#define CLI_UART_NUM         UART_NUM_0
#define CLI_UART_BAUD        115200

/* Пол интервала шага 20 мкс (латентность "тик→задача→перевзвод") и
 * верхний предел 500 мс. При полном шаге firmware-потолок 50 к имп/с
 * не достигается никогда — реальный предел моторный. */
#define STEP_INTERVAL_MIN_US 20.0f
#define STEP_INTERVAL_MAX_US 500000.0f

/* Кламп SPEED: 7200°/с = 1200 об/мин вала. Реально доступно меньше —
 * момент 17HS8401 на таких оборотах составляет малую долю от
 * удерживающего; следите за пропуском шагов по независимому датчику. */
#define MAX_SPEED_DEG_S      7200.0f

/* spreadCycle (1): полный момент на высокой скорости, но мотор шумнее.
 * stealthChop (0): тихо, но автоподстройка тока деградирует на оборотах
 * выше нескольких сотен rpm — для высокоскоростного режима не годится. */
#define TMC_USE_SPREADCYCLE  0

/* GCONF: pdn_disable=1 (UART активен), mstep_reg_select=1 (mres из
 * CHOPCONF, а не с пинов), multistep_filt=1 (обязателен для STEP/DIR
 * с интерполяцией), en_spreadcycle — выбор режима прерывателя. */
#define TMC_GCONF_VALUE      (0x000001C0UL | (TMC_USE_SPREADCYCLE ? 0x04UL : 0UL))

/* CHOPCONF: toff=5, hstrt=5, hend=0, tbl=1 (24 такта), vsense=1,
 * mres=8 (ПОЛНЫЙ ШАГ на входе STEP), intpol=1 (интерполяция до 256). */
#define TMC_CHOPCONF_VALUE   0x18028055UL

static const char *TAG = "esp32_motor";

/* ── События задачи мотора ───────────────────────────────────────────── */
#define EV_CMD   (1UL << 0)   /* новая цель / STOP / ZERO из CLI */
#define EV_TICK  (1UL << 1)   /* сработал esp_timer */

/* ── Состояние (шаги) ────────────────────────────────────────────────── */
static volatile long  current_steps = 0;       // текущая позиция
static volatile long  target_steps  = 0;       // применённая цель
static volatile long  pending_target = 0;      // цель от CLI (ещё не применена)
static volatile bool  pending_valid   = false;
static volatile float max_speed_sps = 200.0f;  // шаг/с  (360°/с = 60 об/мин)
static volatile float accel_sps2    = 2000.0f; // шаг/с² (3600°/с²)

/* Кинематика — владелец motor_task, читается CLI для отображения */
static volatile float v_s            = 0.0f;  // знаковая скорость последнего шага, шаг/с
static volatile float cur_interval_us = 0.0f;  // текущий интервал, мкс

/* Защита позиции/цели от гонки CLI <-> motor_task */
static portMUX_TYPE motor_mux = portMUX_INITIALIZER_UNLOCKED;

/* ── Таймер и задача шага ────────────────────────────────────────────── */
static TaskHandle_t       motor_task_handle = NULL;
static esp_timer_handle_t  step_timer       = NULL;

/* ── TMC2208 по UART2 ────────────────────────────────────────────────── */
static uint8_t tmc_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        for (int k = 0; k < 8; k++) {
            if ((crc >> 7) ^ (b & 0x01))
                crc = (crc << 1) ^ 0x07;
            else
                crc <<= 1;
            b >>= 1;
        }
    }
    return crc;
}

static void tmc_write(uint8_t reg, uint32_t val)
{
    uint8_t pkt[8] = {
        0x05, 0x00, (uint8_t)(reg | 0x80),
        (uint8_t)(val >> 24), (uint8_t)(val >> 16),
        (uint8_t)(val >> 8),  (uint8_t)val, 0x00
    };
    pkt[7] = tmc_crc8(pkt, 7);
    uart_write_bytes(TMC_UART_NUM, (char *)pkt, 8);
    uart_wait_tx_done(TMC_UART_NUM, pdMS_TO_TICKS(20));
}

static bool tmc_read(uint8_t reg, uint32_t *out)
{
    uart_flush_input(TMC_UART_NUM);

    uint8_t req[4] = { 0x05, 0x00, reg, 0x00 };
    req[3] = tmc_crc8(req, 3);
    uart_write_bytes(TMC_UART_NUM, (char *)req, 4);
    uart_wait_tx_done(TMC_UART_NUM, pdMS_TO_TICKS(20));

    /* Ровно 12 байт: 4 эха + 8 ответа, короткий таймаут */
    uint8_t rx[12] = {0};
    int len = uart_read_bytes(TMC_UART_NUM, rx, sizeof(rx), pdMS_TO_TICKS(10));
    if (len < 12)
        return false;

    uint8_t *rep = &rx[4];
    if (rep[0] != 0x05 || rep[1] != 0xFF || rep[2] != reg)
        return false;
    if (tmc_crc8(rep, 7) != rep[7])
        return false;

    *out = ((uint32_t)rep[3] << 24) | ((uint32_t)rep[4] << 16)
         | ((uint32_t)rep[5] << 8)  |  rep[6];
    return true;
}

static void tmc_init(void)
{
    uart_config_t cfg = {
        .baud_rate = TMC_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    uart_driver_install(TMC_UART_NUM, 256, 0, 0, NULL, 0);
    uart_param_config(TMC_UART_NUM, &cfg);
    uart_set_pin(TMC_UART_NUM, TMC_UART_TX_PIN, TMC_UART_RX_PIN,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_set_pull_mode(TMC_UART_RX_PIN, GPIO_PULLUP_ONLY);
    vTaskDelay(pdMS_TO_TICKS(100));

    // GCONF: pdn_disable=1, mstep_reg_select=1, multistep_filt=1 (+spreadCycle)
    tmc_write(0x00, TMC_GCONF_VALUE);
    vTaskDelay(pdMS_TO_TICKS(10));

    // IHOLD_IRUN: IRUN=16 (~530 мА, vsense=1), IHOLD=14, IHOLDDELAY=1
    tmc_write(0x10, 0x00011008UL);
    vTaskDelay(pdMS_TO_TICKS(10));

    // TPOWERDOWN = 20 (~0.4 с до снижения тока удержания)
    tmc_write(0x11, 0x00000014UL);
    vTaskDelay(pdMS_TO_TICKS(10));

    // CHOPCONF: mres=8 (полный шаг на входе), intpol=1 (интерполяция
    // до 256 µstep внутри), toff=5, hstrt=5, tbl=1, vsense=1
    tmc_write(0x6C, TMC_CHOPCONF_VALUE);
    vTaskDelay(pdMS_TO_TICKS(10));

    // PWMCONF: настройки stealthChop — используются, только если
    // TMC_USE_SPREADCYCLE = 0
    tmc_write(0x70, 0xC10D0024UL);
    vTaskDelay(pdMS_TO_TICKS(10));

    uint32_t v;
    if (tmc_read(0x00, &v)) printf("TMC GCONF=0x%08lX\n", (unsigned long)v);
    if (tmc_read(0x10, &v)) printf("TMC IHOLD_IRUN=0x%08lX\n", (unsigned long)v);
    if (tmc_read(0x6C, &v)) printf("TMC CHOPCONF=0x%08lX (mres=8 fullstep, intpol=1)\n",
                                    (unsigned long)v);
    if (tmc_read(0x02, &v)) printf("TMC IFCNT=%lu\n", (unsigned long)v);
}

/* ── Конверсия угол ↔ шаги ──────────────────────────────────────────── */
static inline long deg_to_steps(float deg)
{
    return (long)llroundf(deg / 360.0f * MOTOR_STEPS_PER_REV);
}

static inline float steps_to_deg(long steps)
{
    return (float)steps * 360.0f / MOTOR_STEPS_PER_REV;
}

/* ── Онлайн-планировщик скорости ───────────────────────────────────────
 * Дискретная кинематика постоянного ускорения: v_next = sqrt(v² ± 2a)
 * (один шаг = Δ(v²)/2a), интервал шага dt = 2/(v + v_next).
 * STOP = перенос цели на v²/2a; смена SPEED/ACCEL на ходу; разворот
 * через предварительное торможение.
 */
static float plan_next_step(long cur, long tgt, long *step_dir_out)
{
    long rem = labs(tgt - cur);
    if (rem == 0) {
        v_s = 0.0f;
        *step_dir_out = 0;
        return 0.0f;
    }

    float acc  = accel_sps2;
    float vmax = max_speed_sps;
    if (acc  < 1.0f) acc  = 1.0f;
    if (vmax < 1.0f) vmax = 1.0f;

    long desired = (tgt > cur) ? 1 : -1;
    float v = v_s;

    /* Разворот: гасим скорость в прежнем направлении */
    if (v != 0.0f && (v > 0.0f ? 1 : -1) != desired) {
        float vm = fabsf(v);
        if (vm * vm > 2.0f * acc) {
            float vn = sqrtf(vm * vm - 2.0f * acc);
            v_s = (v > 0.0f ? 1.0f : -1.0f) * vn;
            *step_dir_out = (v > 0.0f) ? 1 : -1;
            return (2.0f / (vm + vn)) * 1e6f;
        }
        v_s = 0.0f;
        v = 0.0f;
    }

    float vm = fabsf(v);

    /* Предел по тормозному пути: после этого шага останется rem-1 шагов */
    float vcap = (rem > 1) ? sqrtf(2.0f * acc * (float)(rem - 1)) : 0.0f;
    if (vcap > vmax) vcap = vmax;

    /* Пол скорости 1 шаг/с — защита от нуля; пол длительности берёт
     * STEP_INTERVAL_MAX_US (500 мс). */
    const float vn_floor = 1.0f;

    float vn;
    if (vm >= vcap + 0.5f) {
        /* сбрасываем скорость к цели */
        float vv = vm * vm - 2.0f * acc;
        vn = (vv > 0.0f) ? sqrtf(vv) : vn_floor;
        if (vn > vcap && vcap > vn_floor) vn = vcap;
        if (vn < vn_floor) vn = vn_floor;
    } else if (vm < vmax) {
        /* разгон */
        vn = sqrtf(vm * vm + 2.0f * acc);
        if (vn > vmax) vn = vmax;
        if (vn > vcap) vn = vcap;
        if (vn < vn_floor) vn = vn_floor;
    } else {
        /* крейсер */
        vn = vm;
        if (vn > vcap) vn = vcap;
    }

    *step_dir_out = desired;
    v_s = (float)desired * vn;
    return (2.0f / (vm + vn)) * 1e6f;
}

/* ── Callback таймера шага ──────────────────────────────────────────────
 * esp_timer (dispatch по умолчанию ESP_TIMER_TASK) вызывает callback в
 * контексте задачи esp_timer, а не из ISR → xTaskNotify, не FromISR.
 */
static void step_timer_cb(void *arg)
{
    (void)arg;
    xTaskNotify(motor_task_handle, EV_TICK, eSetBits);
}

/* ── Задача мотора: единственный владелец таймера и профиля ──────────── */
static void motor_task_func(void *arg)
{
    (void)arg;

    uint32_t bits;
    long step_dir = 0;       /* направление запланированного шага */
    long cur_dir_gpio = 0;   /* текущий уровень DIR (меняем только при смене) */
    bool armed = false;
    bool have_schedule = false;
    int64_t next_fire_us = 0;   /* абсолютное время следующего тика */

    while (1) {
        xTaskNotifyWait(0, EV_CMD | EV_TICK, &bits,
                        armed ? portMAX_DELAY : pdMS_TO_TICKS(100));

        if (bits & EV_CMD) {
            portENTER_CRITICAL(&motor_mux);
            if (pending_valid) {
                target_steps = pending_target;
                pending_valid = false;
            }
            portEXIT_CRITICAL(&motor_mux);
            esp_timer_stop(step_timer);
            ulTaskNotifyValueClear(motor_task_handle, EV_TICK);
            armed = false;
            have_schedule = false;      /* расписание перезапускается */
        }

        if (bits & EV_TICK) {
            armed = false;
            bool do_step = false;
            portENTER_CRITICAL(&motor_mux);
            if (current_steps != target_steps && step_dir != 0) {
                current_steps += step_dir;
                do_step = true;
            }
            portEXIT_CRITICAL(&motor_mux);

            if (do_step) {
                if (step_dir != cur_dir_gpio) {
                    gpio_set_level(MOTOR_DIR_PIN, step_dir > 0 ? 1 : 0);
                    cur_dir_gpio = step_dir;
                }
                gpio_set_level(MOTOR_STEP_PIN, 1);
                esp_rom_delay_us(3);
                gpio_set_level(MOTOR_STEP_PIN, 0);
            }
        }

        if (current_steps == target_steps) {
            esp_timer_stop(step_timer);
            armed = false;
            have_schedule = false;
            v_s = 0.0f;
            cur_interval_us = 0.0f;
            step_dir = 0;
            continue;
        }

        long dir = 0;
        float iv = plan_next_step(current_steps, target_steps, &dir);
        step_dir = dir;

        if (iv < STEP_INTERVAL_MIN_US) iv = STEP_INTERVAL_MIN_US;
        if (iv > STEP_INTERVAL_MAX_US) iv = STEP_INTERVAL_MAX_US;
        cur_interval_us = iv;

        /* Абсолютное расписание: тик назначается на точку ГРАФИКА,
         * латентность пробуждения вычитается из следующего интервала
         * и не накапливается в периоде шага. */
        int64_t now = esp_timer_get_time();
        if (!have_schedule) {
            next_fire_us = now + (int64_t)iv;
            have_schedule = true;
        } else {
            next_fire_us += (int64_t)iv;
            if (next_fire_us <= now)
                next_fire_us = now + (int64_t)iv;
        }

        esp_timer_stop(step_timer);
        esp_timer_start_once(step_timer, (uint64_t)(next_fire_us - now));
        ulTaskNotifyValueClear(motor_task_handle, EV_TICK);
        armed = true;
    }
}

/* ── Публикация новой цели из CLI ────────────────────────────────────── */
static void motor_start_move(long new_target)
{
    portENTER_CRITICAL(&motor_mux);
    pending_target = new_target;
    pending_valid = true;
    portEXIT_CRITICAL(&motor_mux);
    xTaskNotify(motor_task_handle, EV_CMD, eSetBits);
}

/* ── CLI ─────────────────────────────────────────────────────────────── */
static void handle_command(char *line)
{
    while (*line && isspace((unsigned char)*line))
        line++;
    if (*line == '\0')
        return;

    if (strcasecmp(line, "POS") == 0) {
        long cur, tgt;
        portENTER_CRITICAL(&motor_mux);
        cur = current_steps;
        tgt = target_steps;
        portEXIT_CRITICAL(&motor_mux);
        printf("POS cur %.3f (%ld)  tgt %.3f (%ld)  v %.1f deg/s  iv %.0f us\n",
               steps_to_deg(cur), cur, steps_to_deg(tgt), tgt,
               fabsf(v_s) * MOTOR_ANGLE_PER_STEP, cur_interval_us);

    } else if (strcasecmp(line, "ZERO") == 0) {
        portENTER_CRITICAL(&motor_mux);
        current_steps = 0;
        target_steps  = 0;
        pending_valid = false;
        portEXIT_CRITICAL(&motor_mux);
        gpio_set_level(MOTOR_STEP_PIN, 0);
        xTaskNotify(motor_task_handle, EV_CMD, eSetBits);
        printf("OK ZERO\n");

    } else if (strcasecmp(line, "STOP") == 0) {
        long cur, tgt;
        portENTER_CRITICAL(&motor_mux);
        cur = current_steps;
        tgt = target_steps;
        portEXIT_CRITICAL(&motor_mux);

        if (cur == tgt) {
            portENTER_CRITICAL(&motor_mux);
            pending_valid = false;
            portEXIT_CRITICAL(&motor_mux);
            xTaskNotify(motor_task_handle, EV_CMD, eSetBits);
            printf("OK STOP (already)\n");
            return;
        }

        float v = fabsf(v_s);
        long dir = (v_s > 0.0f) ? 1 : ((v_s < 0.0f) ? -1 : ((tgt > cur) ? 1 : -1));

        float acc = accel_sps2;
        if (acc < 1.0f) acc = 1.0f;
        long steps_to_stop = (long)((v * v) / (2.0f * acc));
        if (steps_to_stop < 1) steps_to_stop = 1;

        long remain = labs(tgt - cur);
        if (steps_to_stop > remain) steps_to_stop = remain;

        long stop_target = cur + dir * steps_to_stop;
        motor_start_move(stop_target);
        printf("OK STOP %.1f deg/s  brake %ld steps (%.2f deg) -> %.3f deg\n",
               v * MOTOR_ANGLE_PER_STEP,
               steps_to_stop, steps_to_deg(steps_to_stop), steps_to_deg(stop_target));

    } else if (strcasecmp(line, "CFG") == 0) {
        float spd_deg = max_speed_sps * MOTOR_ANGLE_PER_STEP;
        float acc_deg = accel_sps2    * MOTOR_ANGLE_PER_STEP;
        float v_deg   = fabsf(v_s)    * MOTOR_ANGLE_PER_STEP;

        printf("CFG %d steps/rev (full step input, TMC intpol=1 -> 256)\n",
               MOTOR_STEPS_PER_REV);
        printf("    SPEED %.2f deg/s (%.0f rpm)  ACCEL %.2f deg/s2\n",
               spd_deg, spd_deg / 6.0f, acc_deg);
        printf("    v %.2f deg/s  iv %.0f us\n", v_deg, cur_interval_us);
        printf("    gearbox 6:1: output speed = motor / 6, resolution %.3f deg\n",
               MOTOR_ANGLE_PER_STEP / 6.0f);

        uint32_t v;
        if (tmc_read(0x6F, &v))
            printf("    DRV_STATUS 0x%08lX  cs=%lu  stst=%d\n",
                   (unsigned long)v, (unsigned long)((v >> 16) & 0x1F), (int)((v >> 31) & 1));

    } else if (strncasecmp(line, "SPEED ", 6) == 0) {
        float d = strtof(line + 6, NULL);
        if (d > 0) {
            if (d > MAX_SPEED_DEG_S) {
                printf("WARN clamped to %.0f deg/s; real limit is motor "
                       "torque (~600-1000 rpm @24V), watch for lost steps!\n",
                       MAX_SPEED_DEG_S);
                d = MAX_SPEED_DEG_S;
            }
            max_speed_sps = d / MOTOR_ANGLE_PER_STEP;
            printf("OK SPEED %.2f deg/s (%.0f step/s, %.0f rpm motor, "
                   "%.1f deg/s at 6:1 output)\n",
                   d, max_speed_sps, d / 6.0f, d / 6.0f);
        } else {
            printf("ERR SPEED\n");
        }

    } else if (strncasecmp(line, "ACCEL ", 6) == 0) {
        float d = strtof(line + 6, NULL);
        if (d > 0) {
            accel_sps2 = d / MOTOR_ANGLE_PER_STEP;
            printf("OK ACCEL %.2f deg/s2 (%.0f step/s2)\n", d, accel_sps2);
        } else {
            printf("ERR ACCEL\n");
        }

    } else if (strncasecmp(line, "REL ", 4) == 0) {
        float d = strtof(line + 4, NULL);
        long delta = deg_to_steps(d);
        long base;
        portENTER_CRITICAL(&motor_mux);
        base = (current_steps == target_steps) ? current_steps : target_steps;
        portEXIT_CRITICAL(&motor_mux);
        motor_start_move(base + delta);
        printf("OK REL %.3f deg (%ld) -> %.3f deg\n",
               d, delta, steps_to_deg(base + delta));

    } else {
        char *e = NULL;
        float a = strtof(line, &e);
        if (e != line) {
            long t = deg_to_steps(a);
            motor_start_move(t);
            printf("OK ABS %.3f deg (%ld steps)\n", a, t);
        } else {
            printf("ERR %s\n", line);
        }
    }
}

/* ── app_main ────────────────────────────────────────────────────────── */
void app_main(void)
{
    uart_config_t uc = {
        .baud_rate = CLI_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    uart_driver_install(CLI_UART_NUM, 1024, 0, 0, NULL, 0);
    uart_param_config(CLI_UART_NUM, &uc);

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << MOTOR_STEP_PIN) | (1ULL << MOTOR_DIR_PIN)
                      | (1ULL << MOTOR_EN_PIN),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(MOTOR_EN_PIN, 0);   // EN active LOW: драйвер включён

    tmc_init();

    esp_timer_create_args_t targs = {
        .callback = step_timer_cb,
        .name = "step",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &step_timer));

    xTaskCreatePinnedToCore(motor_task_func, "motor", 4096, NULL, 6, &motor_task_handle, 1);

    ESP_LOGI(TAG, "ready STEPS/REV=%d (full step, intpol=256 inside TMC)",
             MOTOR_STEPS_PER_REV);
    printf("\n> ");
    fflush(stdout);

    char line[128];
    size_t pos = 0;
    uint8_t ch;

    while (1) {
        int n = uart_read_bytes(CLI_UART_NUM, &ch, 1, pdMS_TO_TICKS(20));
        if (n > 0) {
            if (ch == '\r' || ch == '\n') {
                printf("\n");
                line[pos] = '\0';
                if (pos > 0) handle_command(line);
                pos = 0;
                printf("> ");
                fflush(stdout);
            } else if (ch == '\b' || ch == 0x7F) {
                if (pos > 0) { pos--; printf("\b \b"); fflush(stdout); }
            } else if (pos + 1 < sizeof(line) && isprint(ch)) {
                line[pos++] = (char)ch;
                putchar(ch);
                fflush(stdout);
            }
        }
    }
}