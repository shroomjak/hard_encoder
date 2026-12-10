/*
 * Хостовый тест MMA-оценки скорости pc_sync_compensate_udeg() в Q16.16 (UTF-8).
 * Запуск из корня: sh tests/host/run_pc_link_ema_test.sh
 * Собирается настоящий esp32_master/main/pc_link.c с PC_LINK_HOST_MATH_ONLY.
 *
 * Эталон ref_compensate() - та же схема (гейты age/dt, сброс при смене k,
 * кумулятивное среднее первых k интервалов, затем omega += (omega_i - omega)/k)
 * в double без округлений. Проверяется:
 *  1. совпадение с эталоном в пределах ошибки квантования Q16.16 для k = 1..32,
 *     скоростей до +-24000 мкград/мкс (~4000 об/мин), age_us -500..2500,
 *     переходов через 0/360, шума угла, неравномерного dt и разгона;
 *     допуск 0.5 + (0.5 + 0.5*n) * |age| / 2^16 мкград, n = min(интервалов, k);
 *  2. k == 1 - точная формула round(dTheta * age / dt) (допуск 0.5 мкград);
 *  3. постоянная скорость компенсируется точно при любом k;
 *  4. симметрия CW/CCW: зеркальный вход даёт зеркальный выход бит в бит;
 *  5. сбросы: age вне окна, dt вне [500, 100000] и dt <= 0, смена k;
 *  6. экстремумы: 180 град за 500 мкс при age = 2500 мкс (int64 без
 *     переполнения; для контроля UB собирать с CFLAGS=-fsanitize=undefined);
 *  7. запаздывание при разгоне: ошибка относительно истинного угла в t_snap
 *     равна аналитической -(a*dt*(k - 1/2)*age + a*age^2/2);
 *  8. шум: СКО приведённого угла относительно СКО шума сырого угла.
 * Успех - код 0 и строка "pc_link MMA ... OK"; ошибка - assert.
 */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pc_link.h"

#define FULL_TURN 360000000.0
#define HALF_TURN 180000000.0
#define UDEG_PER_ARCSEC (1e6 / 3600.0)

/* ------------------------------------------------------------------------- */
/* Эталон в double. */

typedef struct {
    bool valid;
    double prev_raw, prev_exp;
    double omega_mean;
    unsigned count, k;
} ref_state_t;

static double wrap_half(double d)
{
    if (d > HALF_TURN) d -= FULL_TURN;
    else if (d < -HALF_TURN) d += FULL_TURN;
    return d;
}

static void ref_clear(ref_state_t *st)
{
    st->omega_mean = 0.0;
    st->count = 0U;
}

/* Возвращает приведённый угол (без округления) и признак компенсации. */
static double ref_compensate(ref_state_t *st, uint32_t raw, uint64_t snap_us,
                             int32_t age_us, uint32_t k, bool *compensated)
{
    if (k == 0U) k = 1U;
    if (k > PC_SYNC_MAX_K) k = PC_SYNC_MAX_K;
    if (st->k != k) {
        ref_clear(st);
        st->k = k;
    }
    *compensated = false;
    if (age_us < PC_SYNC_MIN_AGE_US || age_us > PC_SYNC_MAX_AGE_US) {
        ref_clear(st);
        st->valid = false;
        return raw;
    }
    const double exp_us = (double)snap_us - age_us;
    double out = raw;
    if (st->valid) {
        const double dt = exp_us - st->prev_exp;
        if (dt > 0.0 && dt >= PC_SYNC_MIN_DT_US && dt <= PC_SYNC_MAX_DT_US) {
            const double d = wrap_half((double)raw - st->prev_raw);
            const double omega = d / dt;
            if (st->count < k) ++st->count;
            if (st->count == 1U) st->omega_mean = omega;
            else st->omega_mean += (omega - st->omega_mean) / st->count;
            const double corr = (k == 1U) ? d * age_us / dt : st->omega_mean * age_us;
            out = fmod((double)raw + corr, FULL_TURN);
            if (out < 0.0) out += FULL_TURN;
            *compensated = true;
        } else {
            ref_clear(st);
        }
    }
    st->valid = true;
    st->prev_raw = raw;
    st->prev_exp = exp_us;
    return out;
}

/* ------------------------------------------------------------------------- */

static uint64_t rng = 0x243F6A8885A308D3ULL;
static uint64_t rnd_u64(void)
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 0x2545F4914F6CDD1DULL;
}
static double rnd_unit(void) { return ((double)(rnd_u64() >> 11) + 0.5) / 9007199254740992.0; }
static double rnd_gauss(void)
{
    return sqrt(-2.0 * log(rnd_unit())) * cos(2.0 * 3.14159265358979323846 * rnd_unit());
}
static int32_t rnd_range(int32_t lo, int32_t hi) { return lo + (int32_t)(rnd_u64() % (uint64_t)(hi - lo + 1)); }

static uint32_t to_udeg(double angle)
{
    double a = fmod(floor(angle + 0.5), FULL_TURN);
    if (a < 0.0) a += FULL_TURN;
    return (uint32_t)a;
}

static double circ_diff(double a, double b) { return wrap_half(fmod(a - b, FULL_TURN)); }

/* ------------------------------------------------------------------------- */
/* 1-3. Дифференциальный тест против эталона. */

typedef struct {
    double omega0, accel;    /* мкград/мкс, мкград/мкс^2 */
    double noise;            /* СКО шума угла, мкград */
    int32_t period_lo, period_hi;
    int32_t age_lo, age_hi;
    unsigned glitch_permille; /* вероятность age вне окна / провала dt, промилле */
} profile_t;

static double worst_err;     /* max |err| угла при k >= 2, мкград */
static double worst_k1;      /* max |err| угла при k == 1, мкград */
static double worst_lsb;     /* max |omega_mean_q16 - 2^16 * omega_ref|, LSB Q16.16 */
static double worst_lsb_ratio; /* то же / граница (0.5 + 0.5 * n) LSB */

static void run_differential(const profile_t *p, uint32_t k, unsigned samples)
{
    pc_head_sync_t st;
    ref_state_t ref;
    memset(&st, 0, sizeof st);
    memset(&ref, 0, sizeof ref);
    double t_snap = 1e6 + (double)rnd_range(0, 100000);
    const double theta0 = rnd_unit() * FULL_TURN;
    const double t0 = t_snap;

    for (unsigned i = 0; i < samples; ++i) {
        int32_t age = rnd_range(p->age_lo, p->age_hi);
        double period = rnd_range(p->period_lo, p->period_hi);
        const unsigned g = (unsigned)(rnd_u64() % 1000U);
        if (g < p->glitch_permille) {
            switch (rnd_u64() % 5U) {
            case 0: age = PC_SYNC_MAX_AGE_US + 1 + rnd_range(0, 1000); break;
            case 1: age = PC_SYNC_MIN_AGE_US - 1 - rnd_range(0, 1000); break;
            case 2: period += PC_SYNC_MAX_DT_US + 1; break;   /* потеря отсчётов */
            case 3: period = rnd_range(1, 499); break;        /* dt < 500 мкс */
            default: period = 0; break;                       /* повтор кадра */
            }
        }
        t_snap += period;
        const double t_exp = t_snap - age;
        const double tt = t_exp - t0;
        double theta = theta0 + p->omega0 * tt + 0.5 * p->accel * tt * tt;
        if (p->noise > 0.0) theta += p->noise * rnd_gauss();
        const uint32_t raw = to_udeg(theta);

        bool comp;
        const uint32_t out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t_snap, age, k);
        const double expect = ref_compensate(&ref, raw, (uint64_t)t_snap, age, k, &comp);
        assert(out < (uint32_t)FULL_TURN);
        assert(st.omega_count == ref.count);
        if (!comp) {
            assert(out == raw);
            continue;
        }
        const double err = fabs(circ_diff((double)out, expect));
        const double tol = (k == 1U)
            ? 0.5 + 1e-6
            : 0.5 + (0.5 + 0.5 * st.omega_count) * fabs((double)age) / 65536.0 + 1e-6;
        if (err > tol) {
            fprintf(stderr, "k=%u i=%u age=%d raw=%u out=%u ref=%.3f err=%.3f tol=%.3f\n",
                    k, i, age, raw, out, expect, err, tol);
        }
        assert(err <= tol);
        /* Ошибка самой оценки скорости: накопленное округление MMA в Q16.16.
           e_n = (1 - 1/n) e_(n-1) + (ошибка omega_i)/n + r_n, |r_n|, |ошибка omega_i| <= 0.5
           -> |e_n| <= 0.5 + 0.5 * n LSB (n = min(интервалов, k)). */
        const double lsb = fabs((double)st.omega_mean_q16 - ref.omega_mean * 65536.0);
        const double lsb_bound = 0.5 + 0.5 * st.omega_count + 1e-6;
        assert(lsb <= lsb_bound);
        if (lsb > worst_lsb) worst_lsb = lsb;
        if (lsb / lsb_bound > worst_lsb_ratio) worst_lsb_ratio = lsb / lsb_bound;
        if (k == 1U) {
            if (err > worst_k1) worst_k1 = err;
        } else if (err > worst_err) {
            worst_err = err;
        }
    }
}

static void test_differential(void)
{
    static const profile_t profiles[] = {
        /* omega0   accel     noise  period         age           glitch */
        {     0.0,  0.0,       0.0, 10000, 10000,   20,  135,   0},
        {   120.0,  0.0,       0.0,  9900, 10100,   45,  135,   0},
        {  -120.0,  0.0,       0.0,  9900, 10100,   45,  135,   0},
        {     1.0,  0.0,     300.0,  2000, 20000, -500, 2500,  20},
        {  6000.0,  0.0,    2000.0,  9000, 11000,    0,  500,  20},
        {-24000.0,  0.0,    5000.0,   500,  3000, -500, 2500,  20},
        {    50.0,  1.2e-4,  500.0, 10000, 10000,   20,  135,   0},
        {   -50.0, -1.2e-4,  500.0, 10000, 11000,   20,  135,  10},
        {   900.0, -2.0e-3,    0.0,  2000,  5000, -500, 2500,  50},
    };
    for (size_t p = 0; p < sizeof profiles / sizeof profiles[0]; ++p) {
        for (uint32_t k = 0; k <= PC_SYNC_MAX_K + 1U; ++k) {  /* 0 и 33 - зажим k */
            run_differential(&profiles[p], k, 1500U);
        }
    }
}

/* 3. Постоянная целая скорость: Q16.16-скорость точна, поправка = omega*age.
 * Шаг угла за интервал должен быть меньше 180 град: при dt = 10 мс скорость
 * однозначно восстанавливается до 18000 град/с (3000 об/мин). */
static void test_constant_speed_exact(void)
{
    static const int64_t speeds[] = {0, 1, -1, 120, -120, 6000, -17000};
    for (size_t s = 0; s < sizeof speeds / sizeof speeds[0]; ++s) {
        for (uint32_t k = 1; k <= PC_SYNC_MAX_K; k *= 2U) {
            pc_head_sync_t st;
            memset(&st, 0, sizeof st);
            const int64_t base = 359000000LL;
            for (unsigned i = 0; i < 200U; ++i) {
                const int64_t t_snap = 5000000LL + (int64_t)i * 10000LL;
                const int32_t age = 20 + (int32_t)((i * 37U) % 116U);
                int64_t truth = (base + speeds[s] * (t_snap - 5000000LL)) % 360000000LL;
                if (truth < 0) truth += 360000000LL;
                int64_t raw = (truth - speeds[s] * age) % 360000000LL;
                if (raw < 0) raw += 360000000LL;
                const uint32_t out = pc_sync_compensate_udeg(&st, (uint32_t)raw,
                                                             (uint64_t)t_snap, age, k);
                if (i == 0U) {
                    assert(out == (uint32_t)raw);
                } else {
                    assert(out == (uint32_t)truth);
                }
            }
        }
    }
}

/* 4. Зеркальный вход -> зеркальный выход (симметричное округление). */
static void test_mirror_symmetry(void)
{
    for (uint32_t k = 1; k <= PC_SYNC_MAX_K; ++k) {
        pc_head_sync_t a, b;
        memset(&a, 0, sizeof a);
        memset(&b, 0, sizeof b);
        double theta = rnd_unit() * FULL_TURN, omega = 300.0;
        uint64_t t_snap = 1000000U;
        for (unsigned i = 0; i < 400U; ++i) {
            const int32_t age = rnd_range(-500, 2500);
            const int32_t period = rnd_range(500, 30000);
            omega += 40.0 * rnd_gauss();
            theta += omega * period + 3000.0 * rnd_gauss();
            t_snap += (uint64_t)period;
            const uint32_t raw = to_udeg(theta);
            const uint32_t mirrored = raw ? (uint32_t)FULL_TURN - raw : 0U;
            const uint32_t out = pc_sync_compensate_udeg(&a, raw, t_snap, age, k);
            const uint32_t out_m = pc_sync_compensate_udeg(&b, mirrored, t_snap, age, k);
            const uint32_t expect_m = out ? (uint32_t)FULL_TURN - out : 0U;
            assert(out_m == expect_m);
            assert(a.omega_mean_q16 == -b.omega_mean_q16);
        }
    }
}

/* 5. Сбросы оценки скорости. */
static void test_resets(void)
{
    pc_head_sync_t st;
    memset(&st, 0, sizeof st);
    const uint32_t k = 8U;
    const int64_t omega = 120;   /* мкград/мкс */
    int64_t t = 1000000;
    uint32_t raw = 1000000U;
    const int32_t age = 100;
#define FEED(dt_snap, age_us) do { \
        t += (dt_snap); \
        raw = (uint32_t)((raw + (uint32_t)(omega * (dt_snap))) % 360000000U); \
        out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t, (age_us), k); \
    } while (0)
    uint32_t out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t, age, k);
    assert(out == raw && st.valid && st.omega_count == 0U);   /* первый отсчёт */
    for (unsigned i = 1; i <= 12U; ++i) {
        FEED(10000, age);
        assert(out == (uint32_t)((raw + (uint32_t)(omega * age)) % 360000000U));
        assert(st.omega_count == (i < k ? i : k));
    }
    assert(st.omega_mean_q16 == omega * 65536);

    /* age вне окна: угол без поправки, оценка и опорная экспозиция сброшены. */
    FEED(10000, PC_SYNC_MAX_AGE_US + 1);
    assert(out == raw && !st.valid && st.omega_count == 0U && st.omega_mean_q16 == 0);
    FEED(10000, age);
    assert(out == raw && st.valid && st.omega_count == 0U);
    FEED(10000, age);
    assert(st.omega_count == 1U);
    FEED(10000, PC_SYNC_MIN_AGE_US - 1);
    assert(out == raw && !st.valid && st.omega_count == 0U);
    FEED(10000, age);
    FEED(10000, age);
    assert(st.omega_count == 1U);

    /* dt вне [500, 100000] и dt <= 0: без поправки, оценка заново. */
    static const int64_t bad_dt[] = {PC_SYNC_MAX_DT_US + 1, PC_SYNC_MIN_DT_US - 1, 0, -10};
    for (size_t i = 0; i < sizeof bad_dt / sizeof bad_dt[0]; ++i) {
        FEED(10000, age);
        FEED(10000, age);
        assert(st.omega_count >= 2U);
        FEED(bad_dt[i], age);
        assert(out == raw && st.valid && st.omega_count == 0U);
        FEED(10000, age);
        assert(st.omega_count == 1U && st.omega_mean_q16 == omega * 65536);
    }
    /* Граничные dt допустимы. */
    FEED(PC_SYNC_MIN_DT_US, age);
    assert(st.omega_count == 2U);
    FEED(PC_SYNC_MAX_DT_US, age);
    assert(st.omega_count == 3U);

    /* Смена k сбрасывает оценку, k запоминается; текущий (валидный) интервал
       начинает оценку заново: count == 1, а не min(count + 1, 4) == 4. */
    FEED(10000, age);
    assert(st.omega_count == 4U);
    t += 10000;
    raw = (uint32_t)((raw + (uint32_t)(omega * 10000)) % 360000000U);
    out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t, age, 4U);
    assert(st.omega_k == 4U && st.omega_count == 1U && st.omega_mean_q16 == omega * 65536);
    assert(out == (uint32_t)((raw + (uint32_t)(omega * age)) % 360000000U));
#undef FEED
}

/* 6. Экстремумы: 180 град за 500 мкс, age = +2500 / -500 мкс. */
static void test_extremes(void)
{
    static const int32_t ages[] = {PC_SYNC_MAX_AGE_US, PC_SYNC_MIN_AGE_US};
    static const int64_t steps[] = {179999999LL, -179999999LL, 180000000LL};
    for (size_t a = 0; a < 2U; ++a) {
        for (size_t s = 0; s < 3U; ++s) {
            for (uint32_t k = 1; k <= PC_SYNC_MAX_K; k += 31U) {
                pc_head_sync_t st;
                ref_state_t ref;
                memset(&st, 0, sizeof st);
                memset(&ref, 0, sizeof ref);
                int64_t raw = 0;
                uint64_t t = 1000000U;
                for (unsigned i = 0; i < 70U; ++i) {
                    bool comp;
                    const uint32_t out = pc_sync_compensate_udeg(&st, (uint32_t)raw, t, ages[a], k);
                    const double expect = ref_compensate(&ref, (uint32_t)raw, t, ages[a], k, &comp);
                    assert(out < (uint32_t)FULL_TURN);
                    const double tol = 0.5 + (0.5 + 0.5 * k) * fabs((double)ages[a]) / 65536.0 + 1e-6;
                    assert(fabs(circ_diff((double)out, expect)) <= tol);
                    raw = ((raw + steps[s]) % 360000000LL + 360000000LL) % 360000000LL;
                    t += (uint64_t)PC_SYNC_MIN_DT_US;
                }
            }
        }
    }
    /* Невалидный угол и NULL. */
    pc_head_sync_t st;
    memset(&st, 0, sizeof st);
    assert(pc_sync_compensate_udeg(&st, 360000000U, 1000U, 100, 8U) == PC_ANGLE_INVALID);
    assert(pc_sync_compensate_udeg(NULL, 0U, 1000U, 100, 8U) == PC_ANGLE_INVALID);
}

/* 7. Запаздывание при постоянном ускорении: численно и аналитически. */
static void test_acceleration_lag(void)
{
    const double a = 120.0 * 1e6 / 1e12;   /* 120 град/с^2 в мкград/мкс^2 */
    const double dt = 10000.0;
    const int32_t age = 130;
    static const uint32_t ks[] = {1, 2, 4, 8, 16, 32};
    printf("Lag at a = 120 deg/s^2, dt = 10 ms, age = 130 us (sync error vs true angle at t_snap):\n");
    printf("   k   measured, udeg   analytic, udeg   arcsec\n");
    for (size_t i = 0; i < sizeof ks / sizeof ks[0]; ++i) {
        pc_head_sync_t st;
        memset(&st, 0, sizeof st);
        double err = 0.0;
        for (unsigned n = 0; n < 600U; ++n) {
            const double t_snap = 1e6 + n * dt;
            const double tt = t_snap - age - 1e6;
            const uint32_t raw = to_udeg(0.5 * a * tt * tt);
            const uint32_t out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t_snap, age, ks[i]);
            const double t_true = t_snap - 1e6;
            err = circ_diff((double)out, 0.5 * a * t_true * t_true);
        }
        const double analytic = -(a * dt * (ks[i] - 0.5) * age + 0.5 * a * age * age);
        printf("  %2u   %14.1f   %14.1f   %6.2f\n", ks[i], err, analytic, err / UDEG_PER_ARCSEC);
        assert(fabs(err - analytic) <= 2.0);
    }
}

/* 8. Шум: СКО ошибки приведённого угла / СКО шума сырого угла. */
static double noise_gain(uint32_t k, int32_t age)
{
    pc_head_sync_t st;
    memset(&st, 0, sizeof st);
    const double sigma = 2000.0, omega = 120.0, dt = 10000.0;
    double sum = 0.0, sum2 = 0.0;
    unsigned count = 0;
    for (unsigned n = 0; n < 40000U; ++n) {
        const double t_snap = 1e6 + n * dt;
        const uint32_t raw = to_udeg(omega * (t_snap - age) + sigma * rnd_gauss());
        const uint32_t out = pc_sync_compensate_udeg(&st, raw, (uint64_t)t_snap, age, k);
        if (n >= 400U) {
            const double e = circ_diff((double)out, omega * t_snap);
            sum += e;
            sum2 += e * e;
            ++count;
        }
    }
    const double mean = sum / count;
    return sqrt(sum2 / count - mean * mean) / sigma;
}

static double noise_gain_theory(uint32_t k, int32_t age)
{
    const double alpha = 1.0 / k, beta = 1.0 - alpha, r = age / 10000.0;
    /* Коэффициенты при шуме: 1 + alpha*r (текущий), -alpha^2*beta^(j-1)*r (прошлые). */
    return sqrt((1.0 + alpha * r) * (1.0 + alpha * r) +
                (k == 1U ? r * r : alpha * alpha * alpha * alpha * r * r / (1.0 - beta * beta)));
}

static void test_noise(void)
{
    static const uint32_t ks[] = {1, 2, 4, 8, 16, 32};
    printf("Noise gain sigma(sync) / sigma(raw), dt = 10 ms:\n");
    printf("   k   age=130us (theory)   age=2500us (theory)\n");
    for (size_t i = 0; i < sizeof ks / sizeof ks[0]; ++i) {
        const double g1 = noise_gain(ks[i], 130), g2 = noise_gain(ks[i], 2500);
        const double t1 = noise_gain_theory(ks[i], 130), t2 = noise_gain_theory(ks[i], 2500);
        printf("  %2u   %.4f (%.4f)      %.4f (%.4f)\n", ks[i], g1, t1, g2, t2);
        assert(fabs(g1 - t1) < 0.02 * t1 && fabs(g2 - t2) < 0.02 * t2);
    }
}

int main(void)
{
    test_differential();
    test_constant_speed_exact();
    test_mirror_symmetry();
    test_resets();
    test_extremes();
    test_acceleration_lag();
    test_noise();
    printf("Differential vs double reference: angle k=1 worst |err| = %.3f udeg, k=2..32 worst |err| = %.3f udeg;\n"
           "  omega_mean_q16 worst |err| = %.2f LSB (%.0f%% of 0.5+0.5n bound) = %.2e udeg/us"
           " -> %.4f udeg at age 2500 us\n",
           worst_k1, worst_err, worst_lsb, 100.0 * worst_lsb_ratio, worst_lsb / 65536.0,
           worst_lsb / 65536.0 * 2500.0);
    printf("pc_link MMA (Q16.16): reference match k=1..32, exact constant speed, CW/CCW symmetry, "
           "resets, extremes, lag & noise vs theory OK\n");
    return 0;
}
