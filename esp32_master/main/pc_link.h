/*
 * Канал ESP32 (Core 0 -> Core 1 -> ПК, UART0 921600 бод) и математика
 * компенсации возраста экспозиции головок к единому моменту SNAP (UTF-8).
 *
 * Архитектура:
 *  - Core 0 (задача реального времени encoder_bus) выполняет только шинный обмен
 *    RS-485, пересчитывает углы к фронту SNAP целочисленной 64-битной арифметикой
 *    в микроградусах и за < 1 мкс кладёт компактную двоичную запись в 64 КБ
 *    неблокирующий кольцевой буфер RINGBUF_TYPE_NOSPLIT.
 *  - Core 1 (pc_link_task + UART0 921600 бод) форматирует строки DATA и итоговый
 *    отчёт POLL_END / TIMING / POLL_REPORT_DONE, полностью изолируя Core 0 от
 *    прерываний UART0, блокировок VFS и вызовов snprintf/fwrite.
 */
#ifndef PC_LINK_H
#define PC_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../Inc/encoder_protocol.h"

/* Читаем полный блок снимка (11 регистров), включая SNAP_TIME_HI/LO (age_us по DWT). */
#define PC_REG_COUNT           11U
#define PC_ANGLE_INVALID       0xFFFFFFFFU
#define PC_AGE_INVALID         INT32_MIN

/* Битовая маска ошибок цикла опроса (совместима с diagnostics/serial_head_logger.py). */
#define POLL_ERROR_SNAP        1U
#define POLL_ERROR_READ        2U
#define POLL_ERROR_FRAME       4U

/* Допустимое окно компенсации возраста экспозиции:
 *  - головка публикует скользящее среднее последних OUT_AVG_N = 100 кадров
 *    (Src/main.c, out_avg_publish()) с меткой ЦЕНТРА ТЯЖЕСТИ окна, поэтому
 *    age_us ~ (N - 1) / 2 * 103 мкс + 20..230 мкс ~ 5.1..5.4 мс; окно кадров
 *    головки не длиннее 15 мс, а без новых кадров дольше 2 мс снимок
 *    недостоверен. Ограничиваем [-500..20000] мкс для защиты от
 *    устаревших/невалидных меток (при OUT_AVG_N = 1 возраст ~20..230 мкс);
 *  - интервал между соседними валидными экспозициями головки [500..100000] мкс (0.5..100 мс). */
#define PC_SYNC_MIN_AGE_US     (-500)
#define PC_SYNC_MAX_AGE_US     20000
#define PC_SYNC_MIN_DT_US      500LL
#define PC_SYNC_MAX_DT_US      100000LL

/* Оценка скорости для приведения к t_snap - MMA (EMA с alpha = 1/k) по k
 * последним интервалам между экспозициями головки, k = 1..PC_SYNC_MAX_K:
 *   omega_i    = round(dTheta_i * 2^16 / dt_i)   мкград/мкс в Q16.16;
 *   omega_mean = omega_1, затем omega_mean += round((omega_i - omega_mean) / n),
 *                n = min(i, k) (первые k интервалов - обычное среднее, дальше MMA);
 *   поправка   = round(omega_mean * age_us / 2^16) мкград.
 * k == 1 - точный расчёт round(dTheta * age_us / dt) без округления скорости.
 * Запаздывание MMA - (k - 1) интервалов (у SMA того же k - (k - 1) / 2): при
 * разгоне a ошибка приведения ~ a * dt * (k - 1/2) * age_us + a * age_us^2 / 2.
 * С усреднением на головке age_us ~ 5.2 мс: при dt = 10 мс и a = 1 град/с^2 это
 * ~0.14 угл. с при k = 1 и ~1.5 угл. с при k = 8 (растёт пропорционально a). */
#define PC_SYNC_MAX_K          32U

typedef struct {
    bool     valid;            /* prev_* описывают предыдущую экспозицию */
    uint32_t prev_raw_udeg;
    int64_t  prev_exp_us;
    int64_t  omega_mean_q16;   /* Оценка скорости, мкград/мкс * 2^16 */
    uint32_t omega_count;      /* Интервалов в оценке: 0 - скорости нет, 1..k */
    uint32_t omega_k;          /* k, с которым накоплена оценка */
} pc_head_sync_t;

typedef struct {
    uint8_t  id;
    uint32_t angle_udeg;       /* Угол, приведённый к общему моменту SNAP (или PC_ANGLE_INVALID) */
    uint32_t raw_angle_udeg;   /* Сырой угол замороженного кадра головки (или PC_ANGLE_INVALID) */
    int32_t  age_us;           /* Возраст кадра (t_snap_rx - t_exp_mid) в мкс по DWT 216 МГц */
    uint32_t read_us;          /* Длительность адресного чтения FC04 в мкс */
    uint32_t gap_us;           /* Межкадровая пауза после чтения в мкс */
} pc_head_t;

typedef struct {
    uint16_t seq;
    uint16_t error;
    uint32_t count;
    uint64_t t_us;             /* Аппаратная метка стоп-бита SNAP на линии RS-485 (мкс) */
    uint32_t snap_us;          /* Полное время транзакции SNAP + settle (мкс) */
    uint32_t poll_us;          /* Полное время цикла SNAP + чтение всех головок (мкс) */
} pc_poll_t;

/* Чистая целочисленная функция приведения угла головки к единому моменту SNAP:
 * theta_sync = (theta_raw + omega_hat * age_us) mod 360 deg.
 * Доступна напрямую в host unit-тестах без ESP-IDF. */
void pc_sync_reset_all(pc_head_sync_t state[ENCODER_MAX_ID + 1]);
uint32_t pc_sync_compensate_udeg(pc_head_sync_t *st, uint32_t raw_udeg,
                                 uint64_t snap_wire_us, int32_t age_us, uint32_t k);

#ifndef PC_LINK_HOST_MATH_ONLY
/* Запустить буфер (64 КБ) и задачу вывода на Core 1. */
void pc_link_start(void);

/* Сбросить статистику перед стартом нового сеанса poll. */
void pc_link_begin(uint32_t period_us);

/* Неблокирующая отправка результата цикла с Core 0 в очередь Core 1. */
bool pc_link_put(const pc_poll_t *poll, const pc_head_t *heads);

/* Завершить сеанс poll и вывести отчёт POLL_END / TIMING / POLL_REPORT_DONE через Core 1. */
void pc_link_end(uint32_t attempted, uint32_t dropped, uint32_t overruns);
#endif

#endif /* PC_LINK_H */
