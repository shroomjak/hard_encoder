/*
 * Harness for tests/pair_handover_test.py, not a standalone translation unit (UTF-8).
 *
 * Синтетическая оптика головки + РЕАЛЬНЫЙ конвейер кадра из Src/main.c:
 *   copy_data -> find_startpixel -> mes_piks x2 -> find_datablock -> calc_sector
 *   -> err_corr -> calc_ang
 * (тела функций и глобальные переменные вставляет генератор на место маркеров).
 *
 * Модель кадра TSL1401CL:
 *   - диск: 144 сектора, репер k в точке ang_tab_true[k], ячейка бита
 *     w_k = (ang_tab_true[k+1] - ang_tab_true[k]) / 15; ячейка 0 - репер (светлый),
 *     1..2 - тёмные, 3..11 - 9 бит кода bit_tab[k] (старший бит первым, 1 = светлый),
 *     12..14 - тёмные (так же, как читают find_startpixel()/find_datablock());
 *   - проекция угла на линейку с дисторсией объектива:
 *       p(dphi) = axis + v + b2*v^2/64 + b3*v^3/64^2,  v = px_per_deg * dphi;
 *   - размытие Гауссом sigma и интегрирование по апертуре пикселя [n-0.5, n+0.5]
 *     вычисляются АНАЛИТИЧЕСКИ (erf), без дискретизации подпикселей;
 *   - виньетирование и детерминированный гауссов шум АЦП (LCG + Box-Muller).
 * Истинный угол - угол диска, проецируемый в пиксель offset; выход прошивки
 * зеркальный: theta = 360 - phi (см. calc_ang()).
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int TIM_HandleTypeDef;
typedef int DAC_HandleTypeDef;
typedef int I2C_HandleTypeDef;
static float arm_sin_f32(float x) { return sinf(x); }
unsigned char encoder_state;

/* EXTRACTED_GLOBALS */

/* EXTRACTED_FUNCTIONS */

/* ------------------------------------------------------------------------- */

typedef struct {
    double px_per_deg;   /* номинальное увеличение, пикс на градус диска     */
    double axis_px;      /* пиксель оптической оси                           */
    double b2, b3;       /* коэффициенты дисторсии                           */
    double sigma_px;     /* СКО размытия (PSF), пикс                         */
    double fid_cells;    /* ширина репера в битовых ячейках                  */
    double bright, dark; /* уровни сигнала над пьедесталом, отсчёты АЦП      */
    double vignette;     /* относительный спад яркости к краям линейки       */
    double noise;        /* СКО шума АЦП, отсчёты                            */
} optics_t;

static float ang_tab_true[BIT_TAB_SIZE];

static double wrap180(double a)
{
    while (a >= 180.0) a -= 360.0;
    while (a < -180.0) a += 360.0;
    return a;
}

static double project_px(const optics_t *o, double dphi)
{
    const double v = o->px_per_deg * dphi;
    return o->axis_px + v + o->b2 * v * v / 64.0 + o->b3 * v * v * v / 4096.0;
}

/* Угол диска (относительно головки), который проецируется в пиксель px. */
static double unproject_px(const optics_t *o, double px)
{
    double d = (px - o->axis_px) / o->px_per_deg;
    for (int it = 0; it < 50; ++it) {
        const double v = o->px_per_deg * d;
        const double f = project_px(o, d) - px;
        const double df = o->px_per_deg *
            (1.0 + 2.0 * o->b2 * v / 64.0 + 3.0 * o->b3 * v * v / 4096.0);
        const double step = f / df;
        d -= step;
        if (fabs(step) < 1e-13) break;
    }
    return d;
}

/* Первообразная Phi(z): F(z) = z*Phi(z) + phi(z). */
static double gauss_cdf_integral(double z)
{
    const double cdf = 0.5 * erfc(-z / sqrt(2.0));
    const double pdf = exp(-0.5 * z * z) / sqrt(2.0 * M_PI_D);
    return z * cdf + pdf;
}

/* Доля пикселя n, освещённая полосой [a, b] после размытия Гауссом sigma. */
static double stripe_coverage(double a, double b, int n, double sigma)
{
    const double p0 = n - 0.5, p1 = n + 0.5;
    const double ia = gauss_cdf_integral((p1 - a) / sigma) - gauss_cdf_integral((p0 - a) / sigma);
    const double ib = gauss_cdf_integral((p1 - b) / sigma) - gauss_cdf_integral((p0 - b) / sigma);
    return sigma * (ia - ib);
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static double rng_uniform(void)
{
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return ((double)(rng_state >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}
static double rng_gauss(void)
{
    const double u1 = rng_uniform(), u2 = rng_uniform();
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI_D * u2);
}

/* Добавить в кадр светлую полосу между углами диска [d0, d1] (отн. головки). */
static void add_stripe(const optics_t *o, double *cover, double d0, double d1)
{
    const double a = project_px(o, d0), b = project_px(o, d1);
    const double margin = 6.0 * o->sigma_px + 1.0;
    int n0 = (int)floor(a - margin), n1 = (int)ceil(b + margin);
    if (n1 < 0 || n0 > 127) return;
    if (n0 < 0) n0 = 0;
    if (n1 > 127) n1 = 127;
    for (int n = n0; n <= n1; ++n) {
        cover[n] += stripe_coverage(a, b, n, o->sigma_px);
    }
}

/* Сформировать сырой кадр buf_x0 для угла диска phi_head (на оптической оси). */
static void render_frame(const optics_t *o, double phi_head)
{
    double cover[128] = {0};
    for (int k = 0; k < BIT_TAB_SIZE; ++k) {
        const double dk = wrap180((double)ang_tab_true[k] - phi_head);
        if (fabs(dk) > 6.0) continue;
        double next = (double)ang_tab_true[(k + 1) % BIT_TAB_SIZE];
        double width = next - (double)ang_tab_true[k];
        if (width <= 0.0) width += 360.0;
        const double w = width / 15.0;
        add_stripe(o, cover, dk - 0.5 * o->fid_cells * w, dk + 0.5 * o->fid_cells * w);
        for (int c = 3; c <= 11; ++c) {
            if ((bit_tab[k] >> (8 - (c - 3))) & 1U) {
                add_stripe(o, cover, dk + (c - 0.5) * w, dk + (c + 0.5) * w);
            }
        }
    }
    for (int n = 0; n < 128; ++n) {
        const double r = (n - 63.5) / 63.5;
        const double gain = 1.0 - o->vignette * r * r;
        double v = ADC_OFFSET + gain * (o->dark + (o->bright - o->dark) * cover[n]);
        if (o->noise > 0.0) v += o->noise * rng_gauss();
        long q = lround(v);
        if (q < 0) q = 0;
        if (q > 4095) q = 4095;
        buf_x0[n] = (uint16_t)q;
    }
}

/* Конвейер кадра - та же последовательность вызовов, что в while(1) из main(). */
static int run_pipeline(void)
{
    copy_data();
    find_startpixel();
    s_l1 = mes_piks(startpixel1);
    s_l2 = mes_piks(startpixel2);
    const int valid_edges = s_l1 >= 0.0f && s_l2 > s_l1 && s_l2 <= 127.0f;
    if (valid_edges) {
        find_datablock();
        calc_sector();
        err_corr();
    } else {
        errorflag = 1U;
    }
    if (errorflag == 0U && calc_ang()) {
        return 1;
    }
    if (valid_edges && !errorflag) {
        errorflag = 1U;
        sector_history_valid = 0U;
    }
    return 0;
}

typedef struct {
    unsigned frames, invalid;
    unsigned code_switches;      /* смены кодовой пары (startpixel1 на ~SECTOR_SIZE)  */
    unsigned angle_switches;     /* смены пары, по которой считается угол (cur_sector) */
    unsigned fallbacks;          /* ang_pair_fallbacks: соседний репер не измерен      */
    double max_abs_err, sum_sq_err;
    double max_step;             /* наибольший скачок ошибки между соседними кадрами */
    double max_step_at_switch;   /* то же, но только на кадрах смены пары           */
    double max_step_elsewhere;
    double worst_phi;
} sweep_stats_t;

/* Прогон по углу; ошибка - в угловых секундах. */
static sweep_stats_t sweep(const optics_t *o, double phi0, double phi1, double step, int verbose)
{
    sweep_stats_t st;
    memset(&st, 0, sizeof st);
    sector_history_valid = 0U;
    int have_prev = 0;
    double prev_err = 0.0;
    int prev_sp1 = -1;
    int prev_sector = -1;
    const double dir = (phi1 >= phi0) ? 1.0 : -1.0;
    const unsigned count = (unsigned)floor(fabs(phi1 - phi0) / step + 0.5);
    const double d_true = unproject_px(o, (double)offset);
#ifdef HAVE_ANGLE_PAIR
    const uint32_t fallbacks0 = ang_pair_fallbacks;
#endif

    for (unsigned i = 0; i <= count; ++i) {
        const double phi = phi0 + dir * step * (double)i;
        render_frame(o, phi);
        st.frames++;
        if (!run_pipeline()) {
            st.invalid++;
            have_prev = 0;
            continue;
        }
        double truth = fmod(360.0 - (phi + d_true), 360.0);
        if (truth < 0.0) truth += 360.0;
        const double err = wrap180((double)cur_ang_X - truth) * 3600.0;
        st.sum_sq_err += err * err;
        if (fabs(err) > st.max_abs_err) st.max_abs_err = fabs(err);

        const int code_switch = prev_sp1 >= 0 && abs((int)startpixel1 - prev_sp1) > SECTOR_SIZE / 2;
        const int angle_switch = prev_sector >= 0 && prev_sector != cur_sector;
        const int pair_switch = code_switch || angle_switch;
        if (code_switch) st.code_switches++;
        if (angle_switch) st.angle_switches++;
        if (have_prev) {
            const double jump = fabs(err - prev_err);
            if (jump > st.max_step) { st.max_step = jump; st.worst_phi = phi; }
            if (pair_switch) {
                if (jump > st.max_step_at_switch) st.max_step_at_switch = jump;
            } else if (jump > st.max_step_elsewhere) {
                st.max_step_elsewhere = jump;
            }
            if (verbose && (pair_switch || jump > 1.0)) {
                printf("  phi=%9.5f sp1=%3u s_l1=%7.3f s_l2=%7.3f sec=%3d cur_sec=%3d "
                       "err=%+8.3f\" step=%+7.3f\"%s\n",
                       phi, startpixel1, s_l1, s_l2, sector, cur_sector, err, err - prev_err,
                       code_switch ? "  <- code pair switch" : "  <- angle pair switch");
            }
        }
        prev_err = err;
        have_prev = 1;
        prev_sp1 = startpixel1;
        prev_sector = cur_sector;
    }
#ifdef HAVE_ANGLE_PAIR
    st.fallbacks = ang_pair_fallbacks - fallbacks0;
#endif
    return st;
}

static void print_stats(const char *name, const sweep_stats_t *st)
{
    const unsigned valid = st->frames - st->invalid;
    printf("%-36s invalid=%u switches: code=%u angle=%u fallbacks=%u | max|err|=%5.2f\" rms=%5.2f\" "
           "| max step: at switch=%6.3f\" elsewhere=%6.3f\"\n",
           name, st->invalid, st->code_switches, st->angle_switches, st->fallbacks,
           st->max_abs_err, valid ? sqrt(st->sum_sq_err / valid) : 0.0,
           st->max_step_at_switch, st->max_step_elsewhere);
}

static void setup_encoder(const optics_t *o)
{
    memcpy(ang_tab_true, ang_tab, sizeof ang_tab_true); /* идеальная калибровка */
    for (int n = 0; n < 128; ++n) {
        const double r = (n - 63.5) / 63.5;
        buf_k[n] = (float)(1.0 / (1.0 - o->vignette * r * r)); /* как после angk_cal() */
    }
    config_state = 0U;
    adc_offset = ADC_OFFSET;
    anglek_phase = 101;
}

/*
 * argv[1]: "-v" - печатать кадры смены пары; argv[2]: допустимый скачок при смене
 * пары, угл. с (для кейсов с шумом - не больше максимального шага вне смены);
 * argv[3]: offset для всех кейсов (0 - свой offset кейса).
 */
int main(int argc, char **argv)
{
    const int verbose = argc > 1 && !strcmp(argv[1], "-v");
    const double max_switch_step = argc > 2 ? atof(argv[2]) : 1e9;
    const int offset_override = argc > 3 ? atoi(argv[3]) : 0;

    /*                                             px/deg  axis    b2     b3   sigma fid  bright  dark  vign noise */
    static const struct { const char *name; int offset; optics_t o; } cases[] = {
        {"ideal lens, no noise",          64, {20.4, 64.0,  0.000, 0.000, 0.75, 1.0, 3000.0, 80.0, 0.00, 0.0}},
        {"distortion b2=+0.010",          64, {20.4, 64.0,  0.010, 0.000, 0.75, 1.0, 3000.0, 80.0, 0.00, 0.0}},
        {"distortion b3=+0.020",          64, {20.4, 64.0,  0.000, 0.020, 0.75, 1.0, 3000.0, 80.0, 0.00, 0.0}},
        {"distortion b2/b3 + vignette",   64, {20.4, 64.0, -0.008, 0.015, 0.75, 1.0, 3000.0, 80.0, 0.25, 0.0}},
        {"magnification 50 px/sector",    64, {20.0, 64.0,  0.005, 0.010, 0.75, 1.0, 3000.0, 80.0, 0.10, 0.0}},
        {"b2/b3 + vignette + ADC noise",  64, {20.4, 64.0, -0.008, 0.015, 0.75, 1.0, 3000.0, 80.0, 0.25, 6.0}},
        {"offset=60, distortion b2",      60, {20.4, 64.0,  0.010, 0.000, 0.75, 1.0, 3000.0, 80.0, 0.00, 0.0}},
        {"offset=70, distortion b2",      70, {20.4, 64.0,  0.010, 0.000, 0.75, 1.0, 3000.0, 80.0, 0.00, 0.0}},
    };
    int failed = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; ++c) {
        const optics_t *o = &cases[c].o;
        setup_encoder(o);
        offset = (uint8_t)(offset_override ? offset_override : cases[c].offset);
        if (verbose) printf("[%s, offset=%u]\n", cases[c].name, (unsigned)offset);
        rng_state = 0x9E3779B97F4A7C15ULL + c;
        const sweep_stats_t fwd = sweep(o, 10.2, 20.2, 0.0005, verbose);
        const sweep_stats_t rev = sweep(o, 20.2, 10.2, 0.0005, 0);
        print_stats(cases[c].name, &fwd);
        print_stats("  (reverse sweep)", &rev);
        for (int d = 0; d < 2; ++d) {
            const sweep_stats_t *st = d ? &rev : &fwd;
            const double limit = o->noise > 0.0 ? st->max_step_elsewhere : max_switch_step;
            if (st->invalid || st->fallbacks || st->max_step_at_switch > limit) {
                failed = 1;
            }
        }
    }
    return failed;
}
