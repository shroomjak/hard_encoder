#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Настройки из sketch_stepper_motor_256/sketch_stepper_motor_256.ino */
#define MOTOR_STEP_PIN      GPIO_NUM_26
#define MOTOR_DIR_PIN       GPIO_NUM_25
#define MOTOR_EN_PIN        GPIO_NUM_27   /* TMC2208 EN active LOW */
#define MOTOR_STEPS_PER_REV (200.0f * 256.0f)

#define CLI_UART_NUM        UART_NUM_0
#define CLI_UART_BAUD       115200

static const char *TAG = "esp32_motor";

static volatile int64_t current_steps = 0;
static volatile int64_t target_steps = 0;
static volatile float max_speed_sps = 7500.0f;
static volatile float accel_sps2 = 5000.0f;
static volatile float cur_speed_sps = 0.0f;
static volatile bool motor_running = false;
static volatile bool step_level = false;

static gptimer_handle_t step_timer = NULL;

static inline int64_t deg_to_steps(float deg) {
    return (int64_t)llroundf((deg / 360.0f) * MOTOR_STEPS_PER_REV);
}

static inline float steps_to_deg(int64_t steps) {
    return ((float)steps * 360.0f) / MOTOR_STEPS_PER_REV;
}

static bool IRAM_ATTR on_step_timer(gptimer_handle_t timer,
                                    const gptimer_alarm_event_data_t *edata,
                                    void *user_ctx) {
    (void)edata;
    (void)user_ctx;

    int64_t diff = target_steps - current_steps;
    if (diff == 0) {
        gpio_set_level(MOTOR_STEP_PIN, 0);
        step_level = false;
        cur_speed_sps = 0.0f;
        motor_running = false;
        gptimer_stop(timer);
        return false;
    }

    if (!step_level) {
        gpio_set_level(MOTOR_DIR_PIN, (diff > 0) ? 1 : 0);
        gpio_set_level(MOTOR_STEP_PIN, 1);
        step_level = true;
    } else {
        gpio_set_level(MOTOR_STEP_PIN, 0);
        step_level = false;
        current_steps += (diff > 0) ? 1 : -1;

        int64_t rem = llabs(target_steps - current_steps);
        float v = cur_speed_sps;
        float a = accel_sps2;
        float vmax = max_speed_sps;
        if (v < 10.0f) v = 10.0f;

        float decel_dist = (v * v) / (2.0f * a);
        float dt = 1.0f / v;
        if ((float)rem <= decel_dist) {
            v -= a * dt;
            if (v < 10.0f) v = 10.0f;
        } else if (v < vmax) {
            v += a * dt;
            if (v > vmax) v = vmax;
        }
        cur_speed_sps = v;

        uint64_t half_period_us = (uint64_t)(500000.0f / v);
        if (half_period_us < 2) half_period_us = 2;
        gptimer_alarm_config_t alarm = {
            .alarm_count = edata->count_value + half_period_us,
        };
        gptimer_set_alarm_action(timer, &alarm);
        return false;
    }

    gptimer_alarm_config_t alarm = {
        .alarm_count = edata->count_value + 5,
    };
    gptimer_set_alarm_action(timer, &alarm);
    return false;
}

static void motor_start_move(int64_t new_target) {
    target_steps = new_target;
    if (target_steps == current_steps) return;
    if (!motor_running) {
        motor_running = true;
        step_level = false;
        cur_speed_sps = 20.0f;
        gptimer_set_raw_count(step_timer, 0);
        gptimer_alarm_config_t alarm = { .alarm_count = 50 };
        gptimer_set_alarm_action(step_timer, &alarm);
        gptimer_start(step_timer);
    }
}

static void handle_command(char *line) {
    while (*line && isspace((unsigned char)*line)) line++;
    if (*line == '\0') return;

    if (strcasecmp(line, "POS") == 0) {
        printf("POS %.4f\n", steps_to_deg(current_steps));
    } else if (strcasecmp(line, "ZERO") == 0) {
        if (motor_running) {
            gptimer_stop(step_timer);
            motor_running = false;
        }
        current_steps = 0;
        target_steps = 0;
        cur_speed_sps = 0.0f;
        printf("OK ZERO\n");
    } else if (strcasecmp(line, "STOP") == 0) {
        target_steps = current_steps;
        printf("OK STOP\n");
    } else if (strcasecmp(line, "CFG") == 0) {
        float spd_deg = (max_speed_sps * 360.0f) / MOTOR_STEPS_PER_REV;
        float acc_deg = (accel_sps2 * 360.0f) / MOTOR_STEPS_PER_REV;
        printf("CFG SPEED=%.2f deg/s ACCEL=%.2f deg/s2\n", spd_deg, acc_deg);
    } else if (strncasecmp(line, "SPEED ", 6) == 0) {
        float deg_s = strtof(line + 6, NULL);
        if (deg_s > 0.0f) {
            max_speed_sps = (deg_s / 360.0f) * MOTOR_STEPS_PER_REV;
            printf("OK SPEED %.2f\n", deg_s);
        } else {
            printf("ERR SPEED\n");
        }
    } else if (strncasecmp(line, "ACCEL ", 6) == 0) {
        float deg_s2 = strtof(line + 6, NULL);
        if (deg_s2 > 0.0f) {
            accel_sps2 = (deg_s2 / 360.0f) * MOTOR_STEPS_PER_REV;
            printf("OK ACCEL %.2f\n", deg_s2);
        } else {
            printf("ERR ACCEL\n");
        }
    } else if (strncasecmp(line, "REL ", 4) == 0) {
        float rel_deg = strtof(line + 4, NULL);
        motor_start_move(current_steps + deg_to_steps(rel_deg));
        printf("OK REL %.4f\n", rel_deg);
    } else {
        char *endp = NULL;
        float abs_deg = strtof(line, &endp);
        if (endp != line) {
            motor_start_move(deg_to_steps(abs_deg));
            printf("OK ABS %.4f\n", abs_deg);
        } else {
            printf("ERR UNKNOWN: %s\n", line);
        }
    }
}

void app_main(void) {
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << MOTOR_STEP_PIN) | (1ULL << MOTOR_DIR_PIN) |
                        ((MOTOR_EN_PIN >= 0) ? (1ULL << MOTOR_EN_PIN) : 0ULL),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_conf);
    if (MOTOR_EN_PIN >= 0) gpio_set_level(MOTOR_EN_PIN, 0);

    gptimer_config_t timer_cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000, /* 1 MHz -> 1 us */
    };
    ESP_ERROR_CHECK(gptimer_new_timer(&timer_cfg, &step_timer));
    gptimer_event_callbacks_t cbs = { .on_alarm = on_step_timer };
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(step_timer, &cbs, NULL));
    ESP_ERROR_CHECK(gptimer_enable(step_timer));

    uart_config_t uart_cfg = {
        .baud_rate = CLI_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    uart_driver_install(CLI_UART_NUM, 1024, 0, 0, NULL, 0);
    uart_param_config(CLI_UART_NUM, &uart_cfg);

    ESP_LOGI(TAG, "esp32_motor ready");

    char line[128];
    size_t pos = 0;
    uint8_t ch;
    while (1) {
        int n = uart_read_bytes(CLI_UART_NUM, &ch, 1, pdMS_TO_TICKS(20));
        if (n > 0) {
            if (ch == '\r' || ch == '\n') {
                line[pos] = '\0';
                if (pos > 0) handle_command(line);
                pos = 0;
            } else if (pos + 1 < sizeof(line)) {
                line[pos++] = (char)ch;
            }
        }
    }
}
