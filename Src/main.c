/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  *
  * ПРОЕКТ: считывающая головка абсолютного оптического датчика угла (энкодера).
  * МК: STM32F722RETx (Cortex-M7, 216 МГц), сборка IAR EWARM (каталог EWARM).
  *
  * ФИЗИКА. На валу стоит кодовый диск. Светодиод (подсветка, PA15) просвечивает
  * диск, тень падает на ЛИНЕЙНЫЙ ФОТОПРИЁМНИК TSL1401CL (128 пикселей, шаг 63.5 мкм).
  * Диск разбит на BIT_TAB_SIZE = 144 секторов (360/144 = 2.5 град на сектор).
  * Каждый сектор несёт: РЕПЕР (узкую светлую метку - "startpixel") и 9-битный
  * код сектора. Два соседних репера видны на линейке одновременно и отстоят
  * примерно на SECTOR_SIZE = 51 пиксель.
  *
  * КОНВЕЙЕР ОБРАБОТКИ (один кадр линейки = одна итерация while(1) в main()):
  *   DMA2_Stream3_IRQHandler() -> buf_x0[128]   (сырой кадр АЦП)
  *   copy_data()        -> buf_x1[128]          (вычет тёмнового уровня)
  *   find_startpixel()  -> startpixel1/2        (корреляционный поиск реперов)
  *   mes_piks() x2      -> s_l1, s_l2           (субпиксельные координаты реперов)
  *   find_datablock()   -> pix[9][2]            (выборка 9 бит кода между реперами)
  *   calc_sector()      -> data_byte, rem_sec   (декодирование номера сектора)
  *   err_corr()         -> sector, errorflag    (контроль и коррекция ошибок)
  *   calc_ang()         -> cur_ang_X            (итоговый угол в градусах; пару
  *                                               реперов вокруг offset выбирает
  *                                               select_angle_pair())
  *   find_avg() -> encoder_calibration_step()   (диспетчер самокалибровки)
  *
  * ТЕРМИНЫ: ADC/АЦП, DAC/ЦАП, I2C, EEPROM, GPIO, DWT расшифрованы в комментариях
  *   этого файла по месту использования. Аппаратные узлы, прерывания и конвейер
  *   кадра - docs/main_c_overview.md; математика угла и калибровок -
  *   docs/angle_math_and_calibration.md.
  ******************************************************************************
  * @attention
  *
  * <h2><center>&copy; Copyright (c) 2019 STMicroelectronics.
  * All rights reserved.</center></h2>
  *
  * This software component is licensed by ST under BSD 3-Clause license,
  * the "License"; You may not use this file except in compliance with the
  * License. You may obtain a copy of the License at:
  *                        opensource.org/licenses/BSD-3-Clause
  *
  ******************************************************************************
  */
/* USER CODE END Header */


/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "mb.h"
#include "modbus_board.h"
#include "snapshot_registers.h"
#include "encoder_protocol.h"
#include "encoder_calibration.h"
#include "math.h"
#include "arm_math.h"
#include  <stdio.h>
#include  <stdarg.h>
#include  <string.h>



/* Private includes ----------------------------------------------------------*/



/* Private typedef -----------------------------------------------------------*/





/* Private define ------------------------------------------------------------*/



#define M_PI ((float)3.141592653589793)
#define ABS(X)	((X) > 0 ? (X) : -(X))  


/* ---- Геометрия кодового диска и рабочие уровни сигнала ------------------ */

/* Целевая "полка" яркости самого светлого пикселя в отсчётах 12-битного АЦП
   (0..4095). Используется в dac_ctrl() как уставка АРУ подсветки.            */
#define MAX_LEVEL_PIX           3700
/* Тёмновой (пьедестальный) уровень АЦП: вычитается из каждого пикселя
   в copy_data(), чтобы нулю сигнала соответствовал ноль кода.                */
#define ADC_OFFSET              600

/* Число секторов кодового диска. 360 град / 144 = 2.5 град номинально.
   Размер таблиц ang_tab[], bit_tab[] и всех калибровочных массивов.          */
#define BIT_TAB_SIZE            144
/* Номинальное расстояние между двумя соседними реперами в ПИКСЕЛЯХ линейки.
   Используется, чтобы по найденному реперу предсказать положение второго.    */
#define SECTOR_SIZE             51
/* На сколько битовых ячеек (включая репер и защитные зоны) разбит сектор.
   pix_size = (s_l2 - s_l1) / BITS_PER_SECTOR - ширина одного бита в пикселях.*/
#define BITS_PER_SECTOR         15

/* ---- Тайминги управления фотолинейкой TSL1401CL ------------------------- */

/* Частота тактирования таймеров шины APB1. SYSCLK=216 МГц, APB1 presc = /4 =>
   54 МГц на периферию, но таймеры APB1 тактируются удвоенной частотой = 108 МГц.
   Это множитель "тик таймера -> микросекунда" для TIM4.                      */
#define APB1_TIMER_CLOCK_HZ             108000000UL
/* tqt (qualification time) по даташиту TSL1401CL: минимальная пауза, на которую
   надо остановить T-CLK перед выдачей импульса SI (старт нового кадра).      */
#define TSL1401_TQT_US                  20UL
#define TSL1401_TQT_TIM_TICKS           (APB1_TIMER_CLOCK_HZ / 1000000UL * TSL1401_TQT_US)

/* ---- Окно корреляционного поиска репера --------------------------------- */

/* find_startpixel() перебирает i от STARTPIXEL_MIN до STARTPIXEL_MAX-1.
   Шаблон читает пиксели buf_x1[i .. i+69], то есть весь поиск использует
   пиксели 6..125 (последний сдвиг 56: 56+69 = 125 < 128).                    */
#define STARTPIXEL_MIN          6
#define STARTPIXEL_MAX          57

/* Рабочий диапазон пикселей линейки для калибровки чувствительности buf_k[]:
   [6..126] (STARTPIXEL_MIN .. STARTPIXEL_MAX + 69). Он с запасом в один пиксель
   охватывает отсчёты 6..125, участвующие в поиске реперов find_startpixel(), и
   окно 7..125 субпиксельной оценки mes_piks() / BR4_C() для обоих реперов пары
   (ядро [max_X0 - 3 .. max_X0 + 3]).
   Прежний интервал [15..119]/[16..119] оставлял рабочие краевые пиксели 6..15 и
   120..126 с коэффициентом 1.0 рядом с откалиброванными соседями, создавая
   ступенчатое искажение профиля репера внутри антисимметричного ядра BR4_C().
   Пиксели 0 и 127 функцией copy_data() не обновляются. */
#define ANGK_CAL_PIX_MIN        STARTPIXEL_MIN
#define ANGK_CAL_PIX_MAX        (STARTPIXEL_MAX + 69)
/* Нижний порог достоверного пика (защита от деления на 0 -> Inf/NaN в EEPROM)
   и физические границы коэффициента выравнивания чувствительности buf_k[]. */
#define ANGK_MIN_VALID_PEAK     50.0f
#define ANGK_GAIN_MIN           0.25f
#define ANGK_GAIN_MAX           4.00f

/* Допустимые значения точки съёма offset - целого номера пикселя линейки.
   Ноль исключён: в прежнем float-образе EEPROM младший байт целого значения
   равен 0, по этому признаку offset_eeprom_unpack() отличает старый формат.  */
#define OFFSET_PIX_MIN          1
#define OFFSET_PIX_MAX          127

/* Пиксель-"водораздел": если найденный репер правее CENTER_PIXEL, он считается
   ПРАВЫМ репером пары, иначе - ЛЕВЫМ. Нужно, чтобы однозначно достроить
   положение второго репера как startpixel +/- SECTOR_SIZE.
   ВНИМАНИЕ: при окне поиска [STARTPIXEL_MIN, STARTPIXEL_MAX) = [6, 57) startpixel
   не превышает 56 < CENTER_PIXEL, так что ветка "правый репер" не срабатывает:
   КОДОВАЯ пара сменяется на краю окна (startpixel1 56 <-> 6, центр левого
   репера s_l1 ~67 <-> ~17). Угол считается не обязательно по ней - пару для
   угла выбирает select_angle_pair() относительно точки съёма offset.         */
#define CENTER_PIXEL            60

/* Соседний (третий) репер для select_angle_pair().
   Максимум ищется в узком окне +-NEIGHBOR_SEARCH_PIX вокруг прогноза центра
   2*s_l1 - s_l2 (или 2*s_l2 - s_l1), ограниченном пикселями [5, 122]: тогда
   BR4_C (+-4 пикс. от максимума) читает только пиксели 1..126, которые заполняет
   copy_data(). Ближайшие светлые биты кода отстоят от репера минимум на 2.5
   битовые ячейки (> 8 пикс.) и в окно не попадают. Сам прогноз должен лежать в
   [NEIGHBOR_CENTER_MIN, NEIGHBOR_CENTER_MAX] = [5, 123]; при offset = 64 нужны
   центры ~13..16.5, а без откатов покрывается любой offset из ~57..71 (окно
   offset_cal() - 56..72). Измеренный центр принимается, если отличается от
   прогноза не более чем на NEIGHBOR_TOLERANCE_PIX (шаг реперов меняется от
   сектора к сектору и по полю линейки на доли пикселя), а уровень максимума не
   ниже половины max_data (защита от загрязнённого/отсутствующего репера).
   Точность у края линейки (buf_k[0..5] не калибруется) почти не важна: вес
   дальнего репера в угле равен |offset - общий репер| / ширина сектора, а
   третий репер используется только в зоне шириной ~3.5 пикс. около смены пары. */
#define NEIGHBOR_CENTER_MIN     5
#define NEIGHBOR_CENTER_MAX     123
#define NEIGHBOR_SEARCH_PIX     2
#define NEIGHBOR_TOLERANCE_PIX  2.5f


#ifndef M_PI_4
#define M_PI_4 (3.1415926535897932384626433832795/4.0)
#endif
/* Коэффициенты полиномиальной аппроксимации arctan(x) на отрезке [-1, 1]
   видa atan(x) ~ ((A*x^2 + B)*x^2 + C)*x, где C выбран так, чтобы atan(1)=pi/4.
   Используются в Fast2ArcTan(). ВНИМАНИЕ: в текущей версии прошивки
   Fast2ArcTan() нигде не вызывается (осталась от альтернативного алгоритма).  */
#define A 0.0776509570923569
#define B -0.287434475393028
#define C (M_PI_4 - A - B)



/*
  * @brief I2C devices settings
  */
/* Timing register value is computed with the STM32CubeMX Tool,
  * Fast Mode @400kHz with I2CCLK = 216 MHz,
  * rise time = 100ns, fall time = 20ns
  * Timing Value = (uint32_t)0x00A01E5D
  */
#define I2C_TIMING               0x00A01E5D

#define EEPROM_DEVICE           0xA0
#define EEPROM_DEVICE_PAGE0     0xA0
#define EEPROM_DEVICE_PAGE1     0xA2
#define EEPROM_DEVICE_PAGE2     0xA4
#define EEPROM_DEVICE_PAGE3     0xA6
#define EEPROM_DEVICE_PAGE4     0xA8
#define EEPROM_DEVICE_PAGE5     0xAA
#define EEPROM_DEVICE_PAGE6     0xAC
#define EEPROM_DEVICE_PAGE7     0xAE







/* ---- Карта энергонезависимой памяти EEPROM (I2C, шина I2C3) -------------
   EEPROM - Electrically Erasable PROM, микросхема памяти, которая сохраняет
   данные при выключении питания. Здесь в ней лежат результаты калибровок.
   Микросхема адресуется "страницами" по 256 байт: EEPROM_DEVICE_PAGEn -
   это разные 7-битные I2C-адреса одного кристалла (A0,A2,A4,... сдвинутые <<1).
   Каждый блок данных сопровождается CRC16 - контрольной суммой, которая
   проверяется в init_vars() при старте; при несовпадении блок игнорируется и
   остаётся значение "по умолчанию", зашитое в код.                           */
#define	eeprom_len		        2048                                    //length of eeprom data


#define	eeprom_ang_tab                  0x00		                        //eeprom address of ang_tab
#define	eeprom_ang_tab_crc	        BIT_TAB_SIZE*4	                        //eeprom address of ang_tab crc16

#define	eeprom_buf_k	                768	                                //eeprom address of buf_k
#define	eeprom_buf_k_crc	        1280	                                //eeprom address of buf_k crc16

#define	eeprom_offset	                1536	                                //eeprom address of offset
#define	eeprom_offset_crc	        1540	                                //eeprom address of offset crc16
#define	eeprom_lasdac	                1544	                                //eeprom address of lasdac
#define	eeprom_lasdac_crc               1546	                                //eeprom address of lasdac crc16







/* ---- DWT: аппаратный счётчик тактов ядра Cortex-M -----------------------
   DWT (Data Watchpoint and Trace) - отладочный блок ядра. Регистр DWT_CYCCNT
   считает такты процессора непрерывно (не сбрасывается) и служит единой шкалой
   времени головки: по нему ставятся метка середины экспозиции кадра
   (DMA2_Stream3_IRQHandler) и метка приёма байта SNAP (USART1_IRQHandler), а
   main() измеряет длительность обработки кадра (cycles, худший случай -
   cycles_max). При 216 МГц 1 такт = 4.63 нс, 216 тактов = 1 мкс; период кадра
   линейки ~103 мкс ~ 22000 тактов.
   Доступ идёт прямой записью по абсолютным адресам регистров.                */
/* DWT (Data Watchpoint and Trace) registers, only exists on ARM Cortex with a DWT unit */
/*!< DWT Control register */
#define KIN1_DWT_CONTROL             (*((volatile uint32_t*)0xE0001000))
/*!< CYCCNTENA bit in DWT_CONTROL register */
#define KIN1_DWT_CYCCNTENA_BIT       (1UL<<0)
/*!< DWT Cycle Counter register */
#define KIN1_DWT_CYCCNT              (*((volatile uint32_t*)0xE0001004))
/*!< DEMCR: Debug Exception and Monitor Control Register */
#define KIN1_DEMCR                   (*((volatile uint32_t*)0xE000EDFC))
/*!< Trace enable bit in DEMCR register */
#define KIN1_TRCENA_BIT              (1UL<<24)
/* На ядре Cortex-M7 (STM32F722) регистры DWT заблокированы при холодном старте
   без подключённого отладчика SWD: необходима разблокировка LAR = 0xC5ACCE55. */
#define KIN1_DWT_LAR                 (*((volatile uint32_t*)0xE0001FB0))
#define KIN1_DWT_LSR                 (*((volatile uint32_t*)0xE0001FB4))
#define KIN1_DWT_LAR_KEY             0xC5ACCE55UL

/*!< TRCENA + CoreSight LAR unlock for Cortex-M7 (only when Software Lock is set) */
#define KIN1_InitCycleCounter() do { \
  KIN1_DEMCR |= KIN1_TRCENA_BIT; \
  if ((KIN1_DWT_LSR & 0x03UL) == 0x03UL) { \
    KIN1_DWT_LAR = KIN1_DWT_LAR_KEY; \
  } \
} while (0)
/*!< Reset cycle counter */
#define KIN1_ResetCycleCounter() \
  KIN1_DWT_CYCCNT = 0
/*!< Enable cycle counter */
#define KIN1_EnableCycleCounter() \
  KIN1_DWT_CONTROL |= KIN1_DWT_CYCCNTENA_BIT
/*!< Disable cycle counter */
#define KIN1_DisableCycleCounter() \
  KIN1_DWT_CONTROL &= ~KIN1_DWT_CYCCNTENA_BIT
/*!< Read cycle counter register */
#define KIN1_GetCycleCounter() \
  KIN1_DWT_CYCCNT


/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

TIM_HandleTypeDef htim3;

DAC_HandleTypeDef hdac;











//CPU cycles measurement
uint32_t cycles; /* number of cycles */

uint32_t cycles_max;


// I2C

I2C_HandleTypeDef I2c3Handle;           // I2C3 handler declaration
uint8_t i2c3_tx_wp=1;
uint8_t i2c3_err;




/* Теневая копия всего содержимого EEPROM в ОЗУ. Читается целиком один раз в
   init_vars(), а при сохранении калибровок обновляется нужный фрагмент и
   записывается обратно по I2C в прерывании (HAL_I2C_Mem_Write_IT).           */
uint8_t eeprom_buf[eeprom_len];                                                 //eeprom buffer

uint16_t eeprom_crc16;                                                          //eeprom temporary crc16
uint16_t eeprom_crc16_ang_tab;                                                  //eeprom ang_tab crc16
uint16_t eeprom_crc16_buf_k;                                                    //eeprom buf_k crc16
uint16_t eeprom_crc16_offset;                                                   //eeprom offset crc16
uint16_t eeprom_crc16_lasdac;                                                   //eeprom lasdac crc16

uint8_t ang_tab_rdy=0;
uint8_t buf_k_rdy=0;
uint8_t offset_rdy=0;
uint8_t lasdac_rdy=0;




/* ---- ADC1: встроенный датчик температуры кристалла ----------------------
   ADC (Analog-to-Digital Converter) - АЦП. ADC1 в непрерывном режиме оцифровывает
   внутренний температурный датчик, результат через DMA кладётся в
   aADCxConvertedData[0]. Пересчёт в градусы - в main(). aligned(32) нужно,
   потому что у Cortex-M7 включён кэш данных (D-Cache), а инвалидация кэша
   работает строками по 32 байта (SCB_InvalidateDCache_by_Addr).              */
//ADC1
__attribute__((aligned(32))) uint16_t aADCxConvertedData[16] = {0};
__attribute__((aligned(4))) float Vsense;
__attribute__((aligned(4))) float V25 = 0.76f;
__attribute__((aligned(4))) float Avg_Slope = 2.5f;
__attribute__((aligned(4))) float Temperature;



/* ---- ADC2: оцифровка видеосигнала фотолинейки ---------------------------
   ADC2 запускается ВНЕШНИМ триггером EXTI line 11 (спад на PB11 - это тактовый
   сигнал линейки T-CLK, заведённый обратно в МК). То есть на каждый такт
   линейки делается ровно одно преобразование - жёсткая синхронизация "такт
   линейки <-> отсчёт АЦП" без участия процессора.
   DMA работает в режиме DOUBLE BUFFER: пока заполняется ADC_VAL, прошлый кадр
   можно читать из ADC_VAL2 и наоборот - кадр не "рвётся" посередине.
   132 = 128 рабочих пикселей + служебные отсчёты в начале (первые 2 отбрасываются,
   см. adc_addr = ADC_VAL + 2).                                               */
//ADC2
#define TAOS_USE_DCACHE 1
enum { OPTICAL_LINE_CLOCKS = 164 };
__attribute__((aligned(32))) uint16_t ADC_VAL[OPTICAL_LINE_CLOCKS] = {0};
__attribute__((aligned(32))) uint16_t ADC_VAL2[OPTICAL_LINE_CLOCKS] = {0};

uint16_t *adc_addr;
volatile uint8_t adc_rdy = 0U;
/* Конвейер меток середины оптической экспозиции TSL1401CL (2 такта SI до DMA буфера, DWT 216 МГц). */
static volatile uint32_t exp_cyccnt_pipe[2] = {0U, 0U};
volatile uint32_t buf_x0_exp_cyccnt = 0U;
volatile uint32_t adc_dropped_frames = 0U;
volatile uint32_t adc_busy_count = 0;
volatile uint32_t adc_frame_sequence = 0;
static volatile uint32_t adc_buffer_sequence = 0;
static volatile uint32_t adc_busy_at_copy = 0;                                                         // ADC frame ready flag (1 = в buf_x0 лежит свежий кадр)

/* ---- Управление яркостью подсветки (АРУ) --------------------------------
   DAC (Digital-to-Analog Converter) - ЦАП. Исторически яркость лазера задавалась
   напряжением с ЦАП (переменная lasdac). В текущей версии ЦАП инициализируется
   нулём и НЕ используется, а экспозиция регулируется ШИРИНОЙ ИМПУЛЬСА подсветки
   на PA15 (backlight_width_ticks, тики TIM4 по 1/108 мкс).
   backlight_width_en = 0 запрещает автоподстройку (нужно на время калибровки
   buf_k, чтобы яркость не "уползала" в процессе измерений).                  */
//DAC
uint8_t backlight_width_en=1;
volatile uint8_t agc_test_disable = 0U;
int max_level = MAX_LEVEL_PIX;
int adc_offset=ADC_OFFSET;
int max_level_pix = MAX_LEVEL_PIX - ADC_OFFSET;
uint16_t lasdac=700;                                                            // Laser DAC setpoint (initial value)
uint32_t lasdac_counter=0;
uint32_t avg_amaxX_summ=0;
uint32_t avg_amaxX_num=10000;
uint32_t avg_max_data;

#define BACKLIGHT_STATE_IDLE   0
#define BACKLIGHT_STATE_DELAY  1
#define BACKLIGHT_STATE_WIDTH  2

#define AGC_LEVEL_LOW   2000U
#define AGC_LEVEL_HIGH  2400U

#define AGC_WIDTH_MIN_TICKS   500U
#define AGC_WIDTH_MAX_TICKS  2000U

volatile uint32_t backlight_overlap_count = 0U;

volatile uint16_t backlight_delay_ticks = 1220;
volatile uint16_t backlight_width_ticks = 2100;
volatile uint8_t backlight_timer_state = BACKLIGHT_STATE_IDLE;















// See surrounding code
/* ---- Буферы изображения линейки -----------------------------------------
   buf_x0 - сырой кадр, скопированный из DMA-буфера (0..4095, с пьедесталом);
   buf_x1 - кадр после вычитания adc_offset (рабочий для поиска репера и битов);
   buf_x2 - кадр, умноженный на попиксельные коэффициенты buf_k (для mes_piks);
   buf_x3 - "пиковый детектор" по каждому пикселю за время калибровки buf_k;
   buf_x4, buf_x5 - не используются в текущей версии.                         */
uint16_t buf_x0[128]={0};	                                                // Line sensor pixel buffer (DMA, merged halves)
uint16_t max_data=0;
uint16_t min_data=0;
uint16_t buf_x1[128] = {0};

int16_t tmp1_copy;
int16_t tmp2_copy;
float tmp3_k;


uint16_t max_data2;
uint16_t buf_x4[128] = {0};





//calc algo
float halfsum;
float leftx[128];
float rightx[128];
int leftfind;
int rightfind;



float filt_a = 1, filt_b =3, filt_c =3;





//Config
uint32_t config_state;



//Code reader





/* ---- Кодовая таблица секторов -------------------------------------------
   bit_tab[j] - 9-битный код (0..511), физически нанесённый на сектор с номером j.
   Все 144 значения уникальны, поэтому decode: код -> индекс = номер сектора.
   ВАЖНО: минимальное расстояние Хэмминга по ВСЕЙ таблице равно 1, то есть сам
   код НЕ является помехоустойчивым. Защита от ошибок строится иначе - на
   непрерывности номера сектора во времени (см. err_corr()) и на том, что коды
   СОСЕДНИХ секторов отличаются на 7..9 бит, т.е. одиночный сбой не может
   превратить сектор j в сектор j+-1.                                          */
const uint16_t  bit_tab[BIT_TAB_SIZE] = {                                      //code bit image
197	,
314	,
213	,
298	,
85	,
426	,
84	,
427	,
212	,
299	,
214	,
297	,
210	,
301	,
211	,
300	,
83	,
428	,
82	,
429	,
86	,
425	,
87	,
424	,
215	,
296	,
199	,
312	,
198	,
313	,
206	,
307	,
204	,
51	,
460	,
179	,
332	,
163	,
348	,
167	,
344	,
165	,
346	,
164	,
347	,
180	,
331	,
181	,
330	,
53	,
458	,
52	,
459	,
54	,
457	,
50	,
461	,
178	,
333	,
182	,
329	,
166	,
345	,
230	,
281	,
228	,
283	,
229	,
282	,
101	,
410	,
100	,
411	,
116	,
395	,
117	,
394	,
119	,
408	,
103	,
409	,
102	,
413	,
99	,
412	,
227	,
284	,
231	,
280	,
183	,
328	,
55	,
456	,
311	,
200	,
279	,
232	,
277	,
234	,
405	,
106	,
404	,
107	,
276	,
235	,
278	,
233	,
406	,
105	,
402	,
109	,
403	,
108	,
407	,
104	,
471	,
40	,
467	,
44	,
339	,
172	,
338	,
173	,
466	,
45	,
470	,
41	,
468	,
43	,
469	,
42	,
453	,
58	,
325	,
186	,
341	,
170	,
340	,
171	,
342	,
169	,
326	,
185	,
306	,//327	,
//184	,
//455	,
//56	,
//454	,
};

/* Прямая таблица O(1) декодирования 9-битного кода (0..511) в номер сектора (0..143),
   255 = недопустимый код. Устраняет линейный поиск по bit_tab[144] в calc_sector()
   и bit_err_corr(), делая время обработки кадра постоянным по углу вала. */
const uint8_t sector_by_code[512] = {
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 116, 126, 130, 128, 118, 124, 255, 255,
  255, 255,  55,  33,  51,  49,  53,  91, 255, 255, 132, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255,  18,  16,   6,   4,  20,  22, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255,  83,  71,  69,  81,  79, 114, 108, 100, 102, 112, 110, 255, 255,
  255, 255, 255, 255,  73,  75, 255,  77, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255,  37,  43,  41,  61,  39, 255, 140, 136, 138, 120, 122, 255, 255,
  255, 255,  57,  35,  45,  47,  59,  89, 255, 142, 134, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255,   0,  28,  26,  94, 255, 255, 255,  32, 255,  30, 255,
  255, 255,  12,  14,   8,   2,  10,  24, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255,  85,  65,  67,  63,  87,  96, 106,  98, 104, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 103,  97, 105,  95,  88,  64,  68,  66,  86, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255,  25,  11,   3,   9,  15,  13, 255, 255,
  255, 255, 143,  31, 255, 255, 255,  93,  27,  29,   1, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 133, 141, 255,  90,  60,  48,  46,  36,  58, 255, 255,
  255, 255, 121, 119, 137, 135, 139, 255,  40,  62,  42,  44,  38, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255,  76,  74, 255, 255, 255, 255,
  255, 255, 109, 111, 101,  99, 107, 113,  78,  80,  70,  72,  84,  82, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255,  23,  21,   5,   7,  17,  19, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 131, 255, 255,  92,  54,  50,  52,  34,  56, 255, 255,
  255, 255, 123, 117, 127, 129, 125, 115, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
  255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255
};











uint8_t t_cor;
float nbit;

int32_t scor[128];
int32_t scor2[128];

int32_t scor_max1;
int32_t scor_max2;

//int32_t scor2[128];

int32_t scor_t1;
int32_t scor_t2;


int32_t cur_cor;

int32_t max1_cor;
uint8_t max1_pos;
int32_t max2_cor;
uint8_t max2_pos;


uint16_t data_byte;

/* startpixel  - целочисленный индекс пикселя, где корреляция с шаблоном репера
                  максимальна (грубая оценка положения репера);
   startpixel1 - ЛЕВЫЙ репер пары, startpixel2 - ПРАВЫЙ (отличаются на SECTOR_SIZE).
   Субпиксельные уточнения этих же точек - в s_l1 и s_l2.                     */
uint16_t startpixel=0;
uint16_t startpixel1;
uint16_t startpixel2;

uint16_t test1pixel;
uint16_t test2pixel;
uint16_t bck_pixel;

/* Результат выборки 9 информационных бит кода сектора.
   pix[i][0] = max_sdata - отсчёт  ("насколько бит далёк от белого")
   pix[i][1] = отсчёт - min_sdata  ("насколько бит далёк от чёрного")
   Решение: бит = 1, если pix[i][1] > pix[i][0]. Разность |pix[i][1]-pix[i][0]|
   служит МЕРОЙ ДОВЕРИЯ к биту: чем она меньше, тем бит ближе к середине шкалы
   и тем вероятнее, что ошибся именно он (используется в calc_sector/bit_err_corr).
   Размер массива (9 строк) должен совпадать с границами циклов в
   find_datablock() и calc_sector(); маска разряда в bit_err_corr() -
   (0x100 >> badbit_pos). См. docs/angle_math_and_calibration.md, п.2.3.       */
int16_t pix[9][2];



float k_one=1.0;
float k_zero=1.0;


uint16_t t_data=0;
uint16_t max_sdata=0;
uint16_t min_sdata=0;
uint16_t max_ldata=0;
uint16_t min_ldata=0;

float left_f;
float right_f;

float sec_size;
float pix_size;



/* ---- Счётчики контроля ошибок (только для диагностики через отладчик) --
   serrcnt2 - сколько кадров не прошли первичную проверку в err_corr() (кода
              нет в таблице либо сектор вне окна соседства);
   serrcnt1 - сколько из них не удалось исправить (кадр отбракован);
   sec_cnt, serrcnt, serrcnt3 - не используются (остались от прежних версий);
   errorflag= 1 означает, что угол в этом кадре считать нельзя.               */
//Sector error control
unsigned sec_cnt=0;
unsigned serrcnt=0;
unsigned serrcnt1=0;
unsigned serrcnt2=0;
unsigned serrcnt3=0;
uint8_t errorflag;

int32_t badbit_pos;
int32_t badbit_value;



int16_t lsec=0;
int16_t rsec=0;
int16_t cursec=0;

int16_t sector=0;
int16_t lsector=0;
int16_t rsector=0;

uint8_t rem_sec;




//BR4

float ampl;
float g1, g0;
float delBR4;

int delta;
float delta_cor[200];
float delBR4;

/* Параметры компенсации систематической субпиксельной ошибки алгоритма BR4
   (см. BR4_C): ошибка имеет вид синусоиды с периодом РОВНО 1 пиксель по дробной
   части координаты. k_comp - амплитуда (в пикселях), phase - фазовый сдвиг.  */
float phase=0;//0.785;
float k_comp=0.01f;



float tsl_1;
float tsl_2;
int i_s1;
int i_s2;
float s_l1;
float s_l2;
float s_l3;


float t_l=0;
float t_l1=0;
float t_l2=0;


float m_l1;
float m_l2;
float m_l3;

float df;

float kdf=1;

float buf_x2[128] ={0};
unsigned char max_X0 = 3;                                                       // Index of peak in buf_x2 (sub-pixel search)



unsigned long alg1,alg2;



float buf_x3[128] ={0};

float pix_max;
float pix_min;
float pix_min_max;



float pix_min1_val;
int pix_min1_num;
float pix_min2_val;
int pix_min2_num;
float pix_min3_val;
int pix_min3_num;
float pix_min4_val;
int pix_min4_num;


int16_t buf_k_num;









//Angle calculation

float r_angle;
float l_angle;
float angle_dif;
float pix_dif;
float k_pix;


float r_angle2;
float l_angle2;
float angle_dif2;
float pix_dif2;
float k_pix2;

/* Угловая пара реперов (select_angle_pair()). Может отличаться от кодовой пары
   startpixel1/startpixel2: точка съёма offset всегда лежит МЕЖДУ реперами
   угловой пары, т.е. угол интерполируется и никогда не экстраполируется.
   ang_pair_shift:  0 - кодовая пара (s_l1, s_l2), сектор sector;
                   -1 - пара (s_l0, s_l1), сектор lsector (offset левее s_l1);
                   +1 - пара (s_l2, s_l0), сектор rsector (offset правее s_l2).
   s_l0 - субпиксельная координата соседнего (третьего) репера, если измерялся;
   ang_s_left / ang_s_right - реперы, по которым посчитан угол текущего кадра;
   ang_pair_fallbacks - кадры, где соседний репер измерить не удалось и угол
   по-старому экстраполирован по кодовой паре (счётчик только для отладки).   */
float s_l0;
float ang_s_left;
float ang_s_right;
int8_t ang_pair_shift;
uint32_t ang_pair_fallbacks;



int old_sector=0;
int cur_sector=0;
int cal_sector=0;

float ts_l1;
float ts_l2;
float ts_l3;


float cur_ang_X;

float cur_ang;


float cur_ang_E;
static uint32_t optical_sequence;
typedef struct {
  uint32_t start, peak, base;
  float fraction, compensation, position;
} optical_peak_diag;
typedef struct {
  uint32_t sequence, sector;
  float angle;
  optical_peak_diag edge[2];
} optical_frame_diag;
static optical_peak_diag optical_peak;
static optical_frame_diag optical_current, optical_previous;
static uint32_t rejected_peaks, rejected_sector, rejected_angle;
static volatile uint32_t br4_neighbor_recoveries;
static volatile struct {
  uint32_t sequence, dma_frame, busy, rejected_peaks, rejected_sector, rejected_angle;
  float angle;
} optical_history[64];
static volatile uint32_t optical_history_end;
static volatile struct {
  uint32_t ready;
  optical_frame_diag before, after;
  uint16_t pixels[128];
} optical_jump;
static volatile struct {
  uint32_t ready, dma_frame, previous_sequence;
  uint32_t start[2], peak[2];
  float position[2];
  uint16_t raw[128], pixels[128];
} optical_reject;



/* ======================= ПЕРЕМЕННЫЕ САМОКАЛИБРОВКИ =======================
   Калибровка таблицы углов секторов ang_tab[] (функция angtab_cal()).
   Идея: ширина каждого сектора A_j измеряется в пикселях (pix_dif = s_l2-s_l1),
   затем углы границ получаются нормировкой накопленной суммы на полный оборот:
        ang_tab[j] = 360 * (A_0 + ... + A_{j-1}) / (A_0 + ... + A_143).
   Делается ДВА прохода - при вращении в одну и в другую сторону (new_ang_tab1 и
   new_ang_tab2), результаты усредняются, чтобы снять направленно-зависимые
   (гистерезисные/динамические) ошибки.

   pix_dif_num_avg - сколько измерений ширины усредняется на каждый сектор;
   start_calibrate - команда запуска: 1 = проход "вправо", 2 = проход "влево";
   auto_cal        - текущий активный проход (0 = калибровка не идёт).        */
//Calibration

int pix_dif_num_avg=5;
int start_calibrate=0;
int auto_cal=0;

/* Проход 1. pix_dif_sum1[j] - сумма измерений ширины сектора j (в пикселях),
   pix_dif_num1[j] - число накопленных измерений, pix_dif_tab1[j] - среднее A_j,
   pix_rdy_tab1[j] - флаг "сектор j измерен", pix_rdy_num1 - СКОЛЬКО секторов уже
   готово (именно эту переменную удобно читать как ПРОГРЕСС калибровки: 0..144),
   sum_Ai1 - сумма всех A_j (нормировочный коэффициент "пиксели на оборот").   */
float pix_dif_tab1[BIT_TAB_SIZE];
float pix_dif_sum1[BIT_TAB_SIZE];
int pix_dif_num1[BIT_TAB_SIZE];
int pix_rdy_tab1[BIT_TAB_SIZE];
int pix_rdy_num1;
float sum_Ai1;

/* Проход 2 - то же самое при вращении в противоположную сторону.            */
float pix_dif_tab2[BIT_TAB_SIZE];
float pix_dif_sum2[BIT_TAB_SIZE];
int pix_dif_num2[BIT_TAB_SIZE];
int pix_rdy_tab2[BIT_TAB_SIZE];
int pix_rdy_num2;
float sum_Ai2;

float new_ang_tab1[BIT_TAB_SIZE];
float new_ang_tab2[BIT_TAB_SIZE];



float new_ang_tab[BIT_TAB_SIZE];





/* ---- Скользящее окно для оценки КАЧЕСТВА измерения (find_avg) -----------
   avg_buf - кольцевой (сдвиговый) буфер последних 30 значений угла.
   avg_cur = (среднее по 30) - (значение в центре окна). При равномерном вращении
   истинный угол линеен по времени, поэтому среднее симметричного окна равно
   центральному отсчёту, и avg_cur - это ОСТАТОК, т.е. оценка ошибки измерения.
   min_max = (макс. остаток за оборот) - (мин. остаток за оборот) - скалярная
   ЦЕЛЕВАЯ ФУНКЦИЯ, которую минимизируют offset_cal() и angk_cal().           */
float avg_buf[30];
float sum_avg_buf=0;
float avg_ang_X;
float avg_cur;

float min_buf[20];
float sum_avg_min;

float max_buf[20];
float sum_avg_max;


float cur_min;
float avg_min;
float cur_max;
float avg_max;
int avg_minmax_num;


float min_max=0;


int rev_left_cnt=0;
int rev_right_cnt=0;
int rev_en=0;


/* ---- Калибровка offset: поиск "точки съёма" угла на линейке -------------
   offset - координата (в пикселях) той точки линейки, к которой привязывается
   выдаваемый угол; физически это проекция оптической оси. Калибровка - прямой
   перебор целых значений offset с оценкой min_max на каждом.
   offset_avg_num - сколько оборотов усредняется на одну пробу;
   start_offset_cal - флаг запуска, offset_phase - номер шага конечного автомата;
   offset_start/offset_end - начальное окно перебора (63..65),
   offset_snum - насколько окно расширяется влево/вправо, если минимум на краю. */
int offset_avg_num=3;
int start_offset_cal=0;
int offset_phase=0;
int offset_cur=64;
float offset_min[128];
float offset_max[128];
float offset_minmax[128];
float offset_tmp;
int offset_found;
int offset_start=63;
int offset_end=65;
int offset_snum=7;




/* ---- Калибровка buf_k: попиксельная неравномерность чувствительности -----
   У фотолинейки каждый пиксель имеет свою чувствительность (PRNU), плюс есть
   виньетирование и грязь на оптике. buf_k[i] - корректирующий множитель для
   пикселя i: buf_x2[i] = buf_x1[i] * buf_k[i]. Без него субпиксельный алгоритм
   BR4 даёт смещение, зависящее от того, на какие пиксели попал репер.        */
int start_angk_cal=0;
int anglek_phase=101;
int anglek_cur=0;
float anglek_minmax[4];
float anglek_data[4];
float anglek_tmp;
int anglek_found;
int anglek_start=0;
int anglek_end=2;
int bufk_num_start=40;
int bufk_num_end=100;




long s_l1_tab[128];
long s_l2_tab[128];







/* ---- Код состояния головки --------------------------------------------
   Этапы калибровок (0x00..0x80). Раньше код уходил наружу в каждом кадре
   SPI2; теперь команды принимает encoder_calibration_command() через
   Modbus FC06 holding[1], текущее состояние читается FC04 input[0x100].
   Стартовые состояния задаёт командный обработчик, готовность - алгоритмы. */
unsigned char encoder_state=0;









const unsigned char crc_table[256] = {
0x00,0x5E,0xBC,0xE2,0x61,0x3F,0xDD,0x83,0xC2,0x9C,0x7E,0x20,0xA3,0xFD,0x1F,0x41,
0x9D,0xC3,0x21,0x7F,0xFC,0xA2,0x40,0x1E,0x5F,0x01,0xE3,0xBD,0x3E,0x60,0x82,0xDC,
0x23,0x7D,0x9F,0xC1,0x42,0x1C,0xFE,0xA0,0xE1,0xBF,0x5D,0x03,0x80,0xDE,0x3C,0x62,
0xBE,0xE0,0x02,0x5C,0xDF,0x81,0x63,0x3D,0x7C,0x22,0xC0,0x9E,0x1D,0x43,0xA1,0xFF,
0x46,0x18,0xFA,0xA4,0x27,0x79,0x9B,0xC5,0x84,0xDA,0x38,0x66,0xE5,0xBB,0x59,0x07,
0xDB,0x85,0x67,0x39,0xBA,0xE4,0x06,0x58,0x19,0x47,0xA5,0xFB,0x78,0x26,0xC4,0x9A,
0x65,0x3B,0xD9,0x87,0x04,0x5A,0xB8,0xE6,0xA7,0xF9,0x1B,0x45,0xC6,0x98,0x7A,0x24,
0xF8,0xA6,0x44,0x1A,0x99,0xC7,0x25,0x7B,0x3A,0x64,0x86,0xD8,0x5B,0x05,0xE7,0xB9,
0x8C,0xD2,0x30,0x6E,0xED,0xB3,0x51,0x0F,0x4E,0x10,0xF2,0xAC,0x2F,0x71,0x93,0xCD,
0x11,0x4F,0xAD,0xF3,0x70,0x2E,0xCC,0x92,0xD3,0x8D,0x6F,0x31,0xB2,0xEC,0x0E,0x50,
0xAF,0xF1,0x13,0x4D,0xCE,0x90,0x72,0x2C,0x6D,0x33,0xD1,0x8F,0x0C,0x52,0xB0,0xEE,
0x32,0x6C,0x8E,0xD0,0x53,0x0D,0xEF,0xB1,0xF0,0xAE,0x4C,0x12,0x91,0xCF,0x2D,0x73,
0xCA,0x94,0x76,0x28,0xAB,0xF5,0x17,0x49,0x08,0x56,0xB4,0xEA,0x69,0x37,0xD5,0x8B,
0x57,0x09,0xEB,0xB5,0x36,0x68,0x8A,0xD4,0x95,0xCB,0x29,0x77,0xF4,0xAA,0x48,0x16,
0xE9,0xB7,0x55,0x0B,0x88,0xD6,0x34,0x6A,0x2B,0x75,0x97,0xC9,0x4A,0x14,0xF6,0xA8,
0x74,0x2A,0xC8,0x96,0x15,0x4B,0xA9,0xF7,0xB6,0xE8,0x0A,0x54,0xD7,0x89,0x6B,0x35}
;



/**
  * @brief  Calculate CRC8
  */
//byte - очередной байт, для которого считаем контрольныю сумму
//crc8 - байт самой контрольной суммы
void crc_8_step(unsigned char byte, unsigned char *crc8){
*crc8=crc_table[(*crc8^byte)];
}




static  unsigned int crc_16_table[16]=
  {
    0x0000,0xCC01,0xD801,0x1400,0xF001,0x3C00,0x2800,0xE401,
    0xA001,0x6C00,0x7800,0xB401,0x5000,0x9C01,0x8801,0x4400
  };



/**
  * @brief  Calculate CRC16
  * @param  unsigned char data,  unsigned short crc
  * @retval unsigned short crc
  */
/*-----------------------------------------------------------------------------------*/


unsigned short crc_16_step( unsigned char data, unsigned short crc )
{
  unsigned short r;
    
  // compute checksum of lower four bits of data
  r=crc_16_table[crc&0xF];
  crc=(crc>>4)&0x0FFF;
  crc=crc^r^crc_16_table[data&0xF];
  // now compute checksum of upper four bits of data
  r=crc_16_table[crc&0xF];
  crc=(crc>>4)&0x0FFF;
  crc=crc^r^crc_16_table[(data>>4)&0xF];
    
  return(crc);
}


















/**
  * @brief  Calculate ArcTan
  * @param  unsigned char data,  unsigned short crc
  * @retval unsigned short crc
  */
/*-----------------------------------------------------------------------------------*/

double Fast2ArcTan(double x) {
  double xx = x * x;
  return ((A*xx + B)*xx + C)*x;
}





float buf_x5[128];

int buf_x5_num;













/* Попиксельные корректирующие коэффициенты чувствительности (см. angk_cal()).
   Заводской массив по умолчанию перекрывается содержимым EEPROM в init_vars().
   При калибровке angk_cal() выравнивает весь рабочий диапазон [6..126],
   а неиспользуемые края 0..5 и 127 фиксирует равными 1.0.                     */
float buf_k[128] ={


1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.1211921	,
1.1004225	,
1.08769679	,
1.07526195	,
1.06344223	,
1.05253339	,
1.05057394	,
1.04441702	,
1.04184616	,
1.03801346	,
1.03484106	,
1.02792954	,
1.02699423	,
1.02203441	,
1.01926553	,
1.01529241	,
1.01377249	,
1.01286268	,
1.00984192	,
1.01165223	,
1.00984192	,
1.01104808	,
1.00653982	,
1.00833833	,
1.00713861	,
1.03105974	,
1.00385416	,
1.00147891	,
1.00207162	,
1.00296211	,
1.0	,
1.00177514	,
1.0008868	,
1.00236821	,
1.00118268	,
1.00266504	,
1.00059104	,
1.00594175	,
1.00266504	,
1.00624072	,
1.00474775	,
1.01407611	,
1.00147891	,
1.01437986	,
1.3368864	,
1.03105974	,
1.00385416	,
1.00683916	,
1.02110982	,
1.14481151	,
1.06982624	,
1.01529241	,
1.01498806	,
1.0162065	,
1.01590156	,
1.02357924	,
1.01590156	,
1.0208019	,
1.01407611	,
1.02203441	,
1.0208019	,
1.43394566	,
1.02543914	,
1.01651156	,
1.00803816	,
1.01437986	,
1.07526195	,
1.0122571	,
1.01014316	,
1.02018678	,
1.01590156	,
1.02481842	,
1.01681685	,
1.01681685	,
1.00624072	,
1.0122571	,
1.01559687	,
1.0257498	,
1.03705978	,
1.02357924	,
1.0208019	,
1.0257498	,
1.01987946	,
1.02512872	,
1.0186522	,
1.02419841	,
1.02018678	,
1.03294694	,
1.02296078	,
1.03168797	,
1.02949226	,
1.04088533	,
1.04280877	,
1.06244111	,
1.05746412	,
1.07185817	,
1.07765758	,
1.10509133	,
1.11052799	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,
1.0	,



};




/* Точка съёма угла на линейке: целый номер пикселя OFFSET_PIX_MIN..OFFSET_PIX_MAX
   (offset_cal() перебирает её по сетке с шагом 1 пиксель). Значение по умолчанию 64
   перекрывается значением из EEPROM в init_vars(), если сошлась CRC16 и образ
   разобран offset_eeprom_unpack(). Подбирается командой калибровки 0x13.       */
uint8_t offset=64U;

// сейчас обновление через unpack не происходит!  debug mode



/* ---- ГЛАВНАЯ КАЛИБРОВОЧНАЯ ТАБЛИЦА -------------------------------------
   ang_tab[j] - фактический угол (град) начала сектора j, измеренный для
   КОНКРЕТНОГО экземпляра диска. Номинал - j*2.5 град, зашитые здесь значения
   отличаются от номинала в пределах примерно +-0.025 град (+-90 угл.сек) -
   это и есть погрешность нанесения кодовой шкалы, которую снимает калибровка.
   Таблица перезаписывается функцией angtab_cal() и сохраняется в EEPROM.     */
float ang_tab[BIT_TAB_SIZE] = {

0.0	,
2.49463558	,
5.00351524	,
7.5037322	,
1.00117226E+1	,
1.25207882E+1	,
1.50264034E+1	,
1.75337448E+1	,
2.00370369E+1	,
2.25362854E+1	,
2.50418587E+1	,
2.7546318E+1	,
3.00544205E+1	,
3.25529785E+1	,
3.50557861E+1	,
3.75509872E+1	,
4.00589523E+1	,
4.25651398E+1	,
4.50658264E+1	,
4.75716782E+1	,
5.00660477E+1	,
5.25731316E+1	,
5.50650177E+1	,
5.75738869E+1	,
6.00736084E+1	,
6.25698395E+1	,
6.50751953E+1	,
6.75713348E+1	,
7.00786133E+1	,
7.257724E+1	,
7.50781937E+1	,
7.75759277E+1	,
8.00710068E+1	,
8.2572403E+1	,
8.50740204E+1	,
8.75724411E+1	,
9.00669556E+1	,
9.2571846E+1	,
9.5065155E+1	,
9.75699615E+1	,
1.00064926E+2	,
1.02569336E+2	,
1.05065658E+2	,
1.07566025E+2	,
1.10060005E+2	,
1.1256147E+2	,
1.150625E+2	,
1.17557854E+2	,
1.20059105E+2	,
1.22558739E+2	,
1.25061943E+2	,
1.27557922E+2	,
1.3006308E+2	,
1.32553604E+2	,
1.35059952E+2	,
1.37549698E+2	,
1.40052002E+2	,
1.42543472E+2	,
1.45038345E+2	,
1.47533722E+2	,
1.5002951E+2	,
1.52528351E+2	,
1.55022842E+2	,
1.57518585E+2	,
1.60013916E+2	,
1.62512878E+2	,
1.65008789E+2	,
1.67506302E+2	,
1.70005524E+2	,
1.72504791E+2	,
1.75007126E+2	,
1.77500122E+2	,
1.80001862E+2	,
1.8249173E+2	,
1.84998917E+2	,
1.87489838E+2	,
1.89998352E+2	,
1.92492142E+2	,
1.94993896E+2	,
1.97494781E+2	,
1.99995193E+2	,
2.02493713E+2	,
2.04999603E+2	,
2.07492706E+2	,
2.09996002E+2	,
2.12498688E+2	,
2.14991638E+2	,
2.1749797E+2	,
2.19991882E+2	,
2.22495056E+2	,
2.24986328E+2	,
2.27489441E+2	,
2.29989288E+2	,
2.32484985E+2	,
2.34979126E+2	,
2.37476868E+2	,
2.39973419E+2	,
2.42468307E+2	,
2.44963257E+2	,
2.4746637E+2	,
2.49960266E+2	,
2.52463776E+2	,
2.54957123E+2	,
2.57450928E+2	,
2.5995935E+2	,
2.62450684E+2	,
2.64964844E+2	,
2.67470398E+2	,
2.69972168E+2	,
2.7248114E+2	,
2.74980743E+2	,
2.77485779E+2	,
2.79981628E+2	,
2.82487305E+2	,
2.84977417E+2	,
2.87483704E+2	,
2.89969788E+2	,
2.92473083E+2	,
2.94962402E+2	,
2.97461487E+2	,
2.99956116E+2	,
3.02504639E+2	,
3.0499292E+2	,
3.07492493E+2	,
3.09986206E+2	,
3.12487793E+2	,
3.1498291E+2	,
3.17485718E+2	,
3.19977112E+2	,
3.22479736E+2	,
3.24978882E+2	,
3.27485443E+2	,
3.29976624E+2	,
3.32476929E+2	,
3.34975555E+2	,
3.37474396E+2	,
3.39975891E+2	,
3.42479187E+2	,
3.44981079E+2	,
3.47480225E+2	,
3.49985107E+2	,
3.5248584E+2	,
3.54991638E+2	,
3.57492248E+2	,



};















/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_TIM3_Init(void);
static void MX_TIM6_Init(void);
static void init_hardware_si(void);
static void MX_DAC_Init(void);
static void MX_ADC1_Init(void);
static void MX_ADC2_Init(void);
static void MX_I2C3_Init(void);


void copy_data(void);                                                           //copy TAOS data
void find_startpixel(void);                                                     //search for 1-st startpixel
float mes_piks(uint16_t star_pixel);                                            //calculate subpixel coordinates
void find_datablock(void);                                                      //finding data bits
void calc_sector(void);                                                         //calculate sector number
void err_corr(void);                                                            //error control and correction
static int calc_ang(void);                                                      //calculate angle

float INTEGRAL (float *mas, int centor_int);
float KVADRATURA (float *mas, int centor_int);
float CENTR_OF_MASS (float *mas, int centor_int);
float BR4 (float *mas, int centor_int);
float BR6 (float *mas, int centor_int);
float BR8 (float *mas, int centor_int);
float BR4_F (float *mas, int centor_int);
float BR6_F (float *mas, int centor_int);
float BR4_C (float *mas, int centor_int);    
float calc (float *mas, int centor_int);




void init_vars();
void angtab_cal(void);
void offset_cal(void);
void offset_eeprom_pack(uint8_t value, uint8_t *image);                         //offset -> 4-byte EEPROM image
uint8_t offset_eeprom_unpack(const uint8_t *image, uint8_t *value);             //4-byte EEPROM image -> offset
void angk_cal(void);
static void Backlight_StartFromSI(void);
static void Backlight_StartTimer(uint16_t ticks);




/* Private user code ---------------------------------------------------------*/




/**
  * @brief  Шаг 1 конвейера: предобработка кадра фотолинейки.
  *
  * Что делает:
  *   1) вычитает тёмновой уровень adc_offset из пикселей 1..126 buf_x0 -> buf_x1
  *      (отрицательные значения обрезаются в 0); крайние пиксели 0 и 127 не
  *      обрабатываются, buf_x1[0] и buf_x1[127] всегда равны 0;
  *   2) находит max_data и min_data по кадру - они нужны корреляционному
  *      детектору репера в find_startpixel() как опорные уровни "белого"/"чёрного";
  *   3) если идёт калибровка buf_k (anglek_phase < 4), ведёт ПИКОВЫЙ ДЕТЕКТОР
  *      buf_x3[i] = max(buf_x3[i], buf_x1[i]*buf_k[i]) - максимальную яркость,
  *      которую пиксель i увидел за всё время прокрутки диска.
  *
  * config_state (состояние перемычки на PB8) определяет ОРИЕНТАЦИЮ головки:
  * при config_state==1 кадр переписывается в обратном порядке (127-i), то есть
  * вторая головка, стоящая зеркально, выдаёт угол в той же системе отсчёта.
  *
  * Цикл идёт шагом 2 (две операции за итерацию) - ручное развёртывание цикла
  * ради скорости: функция вызывается на каждый кадр, ~9800 раз в секунду
  * (период кадра ~102 мкс).
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void copy_data(void) {
  max_data=0;
  min_data=4095;
  if (config_state==0) {
    for (unsigned char i=1;i<127;i+=2) {                                        //copy buffer in straight order
      tmp1_copy = buf_x0[i] - adc_offset;
      if (tmp1_copy<0) tmp1_copy = 0;
      tmp3_k=tmp1_copy*buf_k[i];
      if ( (tmp3_k>buf_x3[i]) && (anglek_phase<4) ) buf_x3[i] = tmp3_k; 
      buf_x1[i] = tmp1_copy; 
      if (tmp1_copy>max_data)       max_data = tmp1_copy;
      if (tmp1_copy<min_data)       min_data = tmp1_copy;
      tmp2_copy = buf_x0[i+1] - adc_offset;
      if (tmp2_copy<0) tmp2_copy = 0;
      tmp3_k=tmp2_copy*buf_k[i+1];
      if ( (tmp3_k>buf_x3[i+1]) && (anglek_phase<4) ) buf_x3[i+1] = tmp3_k; 
      buf_x1[i+1] = tmp2_copy; 
      if (tmp2_copy>max_data)     max_data = tmp2_copy;
      if (tmp2_copy<min_data)     min_data = tmp2_copy;
    }
  }
  else {
    for (unsigned char i=1;i<127;i+=2) {                                        //copy buffer in reverse order
      tmp1_copy = buf_x0[i] - adc_offset;
      if (tmp1_copy<0) tmp1_copy = 0;
      tmp3_k=tmp1_copy*buf_k[127-i];
      if ( (tmp3_k>buf_x3[127-i]) && (anglek_phase<4) ) buf_x3[127-i] = tmp3_k; 
      buf_x1[127-i] = tmp1_copy; 
      if (tmp1_copy>max_data)       max_data = tmp1_copy;
      if (tmp1_copy<min_data)       min_data = tmp1_copy;
      tmp2_copy = buf_x0[i+1] - adc_offset;
      if (tmp2_copy<0) tmp2_copy = 0;
      tmp3_k=tmp2_copy*buf_k[126-i];
      if ( (tmp3_k>buf_x3[126-i]) && (anglek_phase<4) ) buf_x3[126-i] = tmp3_k; 
      buf_x1[126-i] = tmp2_copy; 
      if (tmp2_copy>max_data)     max_data = tmp2_copy;
      if (tmp2_copy<min_data)     min_data = tmp2_copy;
    }
  }

}






/**
  * @brief  Шаг 2 конвейера: поиск РЕПЕРА (startpixel) корреляционным методом.
  *
  * МАТЕМАТИКА. Для каждого сдвига i строится скалярная мера совпадения кадра с
  * бинарным шаблоном репера:
  *     scor[i] = SUM(max_data - buf_x1[i+k]) по "тёмным" позициям шаблона
  *             + SUM(buf_x1[i+k] - min_data) по "светлым" позициям шаблона.
  * Шаблон = 10 тёмных пикселей, 3 светлых (сам репер), пропуск, 5 тёмных;
  * тот же шаблон продублирован со сдвигом +SECTOR_SIZE (+51), то есть ищется
  * сразу ПАРА реперов - это резко снижает вероятность ложного срабатывания на
  * случайном сочетании битов кода. Максимум scor[] и есть положение репера.
  *
  * Кандидатов два: max1_pos - максимум scor[] и max2_pos - лучшее значение
  * scor[] ЛЕВЕЕ максимума (предыдущий рекорд при проходе слева направо; часто
  * это соседняя точка на склоне того же пика, пики правее максимума не
  * рассматриваются). Из двух выбирается не больший scor, а более "острый" пик:
  * scor_max = 2*scor[p] - scor[p-1] - scor[p+1] + scor[p];
  * настоящий репер даёт узкий пик, ложный - размытый.
  *
  * Затем по правилу CENTER_PIXEL достраивается второй репер пары:
  * startpixel1 (левый) и startpixel2 (правый) всегда отстоят на SECTOR_SIZE.
  * Это КОДОВАЯ пара: между её реперами читаются 9 бит номера сектора. Пара
  * сменяется на краю окна поиска (s_l1 ~67 <-> ~17), т.е. не там, где лежит
  * offset; угловую пару, охватывающую offset, выбирает select_angle_pair().
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void find_startpixel(void) {
  /* Префиксные суммы кадра позволяют вычислить точную двухреперную корреляцию
     за фиксированное время O(1) на сдвиг (10 сложений вместо 36 обращений к ОЗУ). */
  int32_t pref[129];
  pref[0] = 0;
  for (int k = 0; k < 128; k++) {
    pref[k + 1] = pref[k] + (int32_t)buf_x1[k];
  }
  const int32_t base_score = 30 * (int32_t)max_data - 6 * (int32_t)min_data;
  scor[STARTPIXEL_MIN - 1] = 0;
  scor[STARTPIXEL_MAX] = 0;

  max1_cor = 0;
  max2_cor = 0;
  max1_pos = STARTPIXEL_MIN;
  max2_pos = STARTPIXEL_MIN;
  for (unsigned char i = STARTPIXEL_MIN; i < STARTPIXEL_MAX; i++) {
    const int32_t t1 = pref[i] - 2 * pref[i + 10] + pref[i + 13] + pref[i + 14] - pref[i + 19];
    const int32_t t2 = pref[i + 51] - 2 * pref[i + 61] + pref[i + 64] + pref[i + 65] - pref[i + 70];
    const int32_t s = base_score + t1 + t2;
    scor[i] = s;
    if (s > max1_cor) {
      max1_cor = s;
      max2_pos = max1_pos;
      max1_pos = i;
    }
  }

  scor_max1=(scor[max1_pos]-scor[max1_pos-1])+(scor[max1_pos]-scor[max1_pos+1])+scor[max1_pos];
  scor_max2=(scor[max2_pos]-scor[max2_pos-1])+(scor[max2_pos]-scor[max2_pos+1])+scor[max2_pos]; 
  if(scor_max1>scor_max2) {
    startpixel=max1_pos;
  }
  else {
    startpixel=max2_pos;
  }


  //find second startpixel
  if(startpixel>CENTER_PIXEL) {                                                 //if main startpixel on the right
    startpixel2=startpixel;                                                     //main startpixel becomes right startpixel
    startpixel1=startpixel-SECTOR_SIZE;                                         //left startpixel canditate for regular sector
  }
  else {
    startpixel1=startpixel;
    startpixel2=startpixel+SECTOR_SIZE;
  }



}






/**
  * @brief  Шаг 3 конвейера: СУБПИКСЕЛЬНАЯ координата репера.
  *
  * Целочисленного номера пикселя мало: 1 пиксель = 2.5/51 = 0.049 град = 176 угл.сек.
  * Поэтому положение светлого пятна репера уточняется до сотых долей пикселя.
  *
  * Порядок действий:
  *   1) в расширенном окне [star_pixel+1, star_pixel+19) формируется профиль
  *      buf_x2[i] = buf_x1[i] * buf_k[i], полностью покрывающий 6-точечное ядро
  *      BR4_C [max_X0 - 3 .. max_X0 + 3] при любом положении пика внутри окна;
  *   2) в окне репера [star_pixel+4, star_pixel+16) находится индекс максимума max_X0;
  *   3) BR4_C() вычисляет дробную координату центра пятна без обращения к
  *      устаревшим отсчётам прошлых кадров или неоткалиброванным пикселям.
  *
  * @param  star_pixel целочисленная оценка начала репера (startpixel1/startpixel2)
  * @retval субпиксельная координата центра репера в пикселях (тип float)
  */
/******************************************************************************/
float mes_piks(uint16_t start_pixel)
{
  const unsigned first = start_pixel + 4U;
  const unsigned end = start_pixel + 16U;
  unsigned peak_index = first;
  unsigned peak_level = 0;

  optical_peak.start = start_pixel;
  optical_peak.peak = UINT32_MAX;

  if (end + 3U > sizeof(buf_x2) / sizeof(buf_x2[0])) {
    return -1.0f;
  }

  /* BR4 reads three neighbors on either side of the selected peak. */
  for (unsigned i = first - 3U; i < end + 3U; ++i) {
    const float value = buf_x1[i] * buf_k[i];
    if (!(value >= 0.0f && value <= 65535.0f)) {
      return -1.0f;
    }
    buf_x2[i] = value;
    if (i >= first && i < end && (unsigned)value > peak_level) {
      peak_level = (unsigned)value;
      peak_index = i;
    }
  }
  optical_peak.peak = peak_level ? peak_index : UINT32_MAX;
  return peak_level ? BR4_C(buf_x2, peak_index) : -1.0f;
}











/**
  * @brief  Линейная интерполяция яркости в ДРОБНОЙ координате pos.
  *
  * y(pos) = buf_x1[floor(pos)] + (buf_x1[ceil(pos)] - buf_x1[floor(pos)]) * {pos}
  * Нужна find_datablock(): центры битовых ячеек почти никогда не попадают точно
  * на целый пиксель, поэтому яркость в них вычисляется, а не берётся из массива.
  *
  * @param  pos дробная координата пикселя, 0..127
  * @retval интерполированное значение яркости (при выходе за границы возвращает 0xFFFF)
  */
/*-----------------------------------------------------------------------------------*/
unsigned short get_pix(float pos) {
  if ((pos < 0.0f) || (pos > 127.0f)) return (unsigned short)-1;
  int left = (int)pos;
  int right = (left < 127) ? (left + 1) : 127;
  float k = pos - (float)left;
  int dif = (int)((float)((int)buf_x1[right] - (int)buf_x1[left]) * k);
  return (unsigned short)(dif + (int)buf_x1[left]);
}













/**
  * @brief  Шаг 4 конвейера: выборка 9 информационных бит кода сектора.
  *
  * Опорная сетка строится ОТ ИЗМЕРЕННЫХ реперов, а не от номинала, поэтому
  * она автоматически подстраивается под изменение расстояния до диска,
  * температурное расширение и перекос:
  *     sec_size = s_l2 - s_l1                 (ширина сектора в пикселях)
  *     pix_size = sec_size / BITS_PER_SECTOR  (ширина одной битовой ячейки)
  *     центр первого бита = s_l1 + 3*pix_size, далее шаг pix_size
  *
  * Локальные уровни "белого" (max_sdata) и "чёрного" (min_sdata) берутся не по
  * всему кадру, а по области данных [startpixel1+14, startpixel1+51) - это
  * делает порог решения устойчивым к неравномерности подсветки вдоль линейки.
  *
  * Для каждого бита сохраняются ОБА расстояния до уровней (pix[i][0], pix[i][1]),
  * чтобы дальше можно было оценить достоверность бита, а не только его значение.
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void find_datablock(void) {

        float tmp_pos;


        //calc sector size
        sec_size=s_l2-s_l1;
        //calc bit size
        pix_size=sec_size/BITS_PER_SECTOR;


        //find min/max
        max_sdata=0;                                                            //init values
        min_sdata=4095;
        for (int i=14;i<51;i++) {                                               //right side min/max
          t_data=buf_x1[startpixel1+i];
          if (t_data>max_sdata) {
            max_sdata=t_data;
          }
          if (t_data<min_sdata) {
            min_sdata=t_data;
          }
        }

        //get bits
        right_f=s_l1+pix_size*3;                                                //right side bits
        tmp_pos=right_f;
        for (int i=0;i<9;i++) {
          t_data = get_pix(tmp_pos);
          pix[i][0]=max_sdata - t_data;
          pix[i][1]=t_data - min_sdata;
          tmp_pos+=pix_size;
        }  

  
}





/**
  * @brief  Шаг 5 конвейера: декодирование номера сектора.
  *
  * Три действия:
  *   1) ПОИСК САМОГО НЕНАДЁЖНОГО БИТА: минимизируется |pix[i][1] - pix[i][0]|,
  *      то есть ищется отсчёт, ближе всего лежащий к середине между чёрным и
  *      белым. Его индекс -> badbit_pos, запас надёжности -> badbit_value.
  *      Это "мягкое решение" (soft decision), оно используется bit_err_corr().
  *   2) СБОРКА КОДА: бит = 1, если pix[i][1] > pix[i][0]; биты пакуются
  *      старшим вперёд, начиная с маски 0x100 (9 бит) -> data_byte.
  *   3) ДЕКОДИРОВАНИЕ: одно обращение к таблице sector_by_code[512] (обратной
  *      к bit_tab[]); rem_sec = номер сектора 0..143 или 255, если такого кода
  *      на диске нет (это признак ошибки чтения).
  *
  * Действия 1 и 2 выполняются в одном цикле из 9 шагов - по числу информационных
  * бит и размеру массива pix[9][2]. Индексация согласована с bit_err_corr(): биту
  * с индексом badbit_pos соответствует маска (0x100 >> badbit_pos).
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void calc_sector(void) {
        /* Единый проход фиксированной длины (9 бит): одновременно пакуем 9-битное
           слово data_byte и находим наименее достоверный разряд badbit_pos.
           Декодирование в номер сектора выполняется за O(1) обращением к
           таблице sector_by_code[512] без итеративного перебора bit_tab[]. */
        int tmin = 1000000;
        int min_idx = 0;
        uint16_t cur_data = 0U;

        for (int i = 0; i < 9; i++) {
          int diff = (int)pix[i][1] - (int)pix[i][0];
          cur_data = (uint16_t)((cur_data << 1) | (uint16_t)(diff > 0));
          int abs_diff = (diff < 0) ? -diff : diff;
          if (abs_diff < tmin) {
            tmin = abs_diff;
            min_idx = i;
          }
        }

        badbit_pos = min_idx;
        badbit_value = tmin;
        data_byte = cur_data;
        rem_sec = sector_by_code[cur_data & 0x1FFU];
}













/**
  * @brief  Фиксация принятого номера сектора и его соседей.
  *
  * cursec = rem_sec, lsec = cursec-1, rsec = cursec+1 (с заворотом по модулю 144).
  * Тройка {lsec, cursec, rsec} - это "окно доверия" для СЛЕДУЮЩЕГО кадра:
  * за один кадр (около 103 мкс) вал физически не может уйти более чем на сектор,
  * поэтому любой номер вне этого окна трактуется как ошибка чтения.
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void save_sector(void) {

  cursec=rem_sec;                                                               //save current sector
  if(rem_sec==0) {                                                              //find left sector
    lsec=BIT_TAB_SIZE-1;
  }
  else {
    lsec=rem_sec-1;
  }
  if(rem_sec==BIT_TAB_SIZE-1) {                                                 //find right sector
    rsec=0;
  }
  else {
    rsec=rem_sec+1;
  }

  errorflag=0;                                                                  //clear error flag

}





/**
  * @brief  Коррекция ошибки ВЫБОРА РЕПЕРА (второй уровень защиты).
  *
  * Обнуляет корреляционный пик вокруг забракованного startpixel и ищет
  * следующий по величине максимум scor[], после чего ПОЛНОСТЬЮ переделывает
  * конвейер от mes_piks() до calc_sector() с новым репером.
  *
  * ВНИМАНИЕ: в текущей версии прошивки эта функция НИГДЕ НЕ ВЫЗЫВАЕТСЯ -
  * err_corr() ограничивается побитовой коррекцией. Код оставлен как заготовка.
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void startpixel_err_corr(void) {

  scor[startpixel]=0;                                                           //
  scor[startpixel-1]=0;
  scor[startpixel+1]=0;

  max1_cor=0;                                                                   //
  for (unsigned char i=STARTPIXEL_MIN;i<STARTPIXEL_MAX;i++) {
    cur_cor=scor[i];
    if(max1_cor<cur_cor) {
      max1_cor=cur_cor;
      max1_pos=i;
    }
  }
  startpixel=max1_pos;


  //find second startpixel
  if(startpixel>CENTER_PIXEL) {                                                 //if main startpixel on the right
    startpixel2=startpixel;                                                     //main startpixel becomes right startpixel
    startpixel1=startpixel-SECTOR_SIZE;                                         //left startpixel canditate for regular sector
  }
  else {
    startpixel1=startpixel;
    startpixel2=startpixel+SECTOR_SIZE;
  }

  s_l1 = mes_piks (startpixel1);                                                // (440 cycles) calculate 1-st subpixel coordinates

  s_l2 = mes_piks (startpixel2);                                                // (308 cycles) calculate 2-nd subpixel coordinates

  find_datablock();                                                             //finding data bits

  calc_sector();                                                                //calculate sector number

}




/**
  * @brief  Коррекция ОДИНОЧНОЙ битовой ошибки в коде сектора.
  *
  * Алгоритм "flip the least reliable bit": если запас надёжности худшего бита
  * badbit_value меньше порога 1000 отсчётов АЦП, считаем, что ошибся именно он,
  * инвертируем соответствующий разряд data_byte и заново берём номер сектора
  * из sector_by_code[512]. Это простейший вариант декодирования по мягкому
  * решению (Chase-1). Попал ли исправленный номер в окно соседства, проверяет
  * вызывающая err_corr(); при badbit_value >= 1000 функция ничего не меняет.
  *
  * Маска разряда: (0x100 >> badbit_pos) - код 9-битный, старший значащий
  * разряд 0x100 соответствует pix[0] (см. упаковку в calc_sector()).
  * Порог 1000 - эмпирический, в отсчётах АЦП (шкала 0..4095), и зависит от
  * амплитуды сигнала. В текущей сборке АРУ подсветки выключена, амплитуду
  * задаёт фиксированная длительность вспышки (см. main()).
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void bit_err_corr(void) {
            /* Побитовая коррекция Chase-1 за строго константное время O(1):
               инвертируем наименее надёжный бит и сразу индексируем sector_by_code[512]
               без линейного сканирования bit_tab[144]. */
            if (badbit_value < 1000) {
              if ((badbit_pos >= 0) && (badbit_pos < 9)) {
                data_byte = (uint16_t)(data_byte ^ (uint16_t)(0x100U >> (uint32_t)badbit_pos));
              }
              rem_sec = sector_by_code[data_byte & 0x1FFU];
            }
}











/**
  * @brief  Шаг 6 конвейера: контроль достоверности и коррекция ошибок.
  *
  * Кадр ПРИНИМАЕТСЯ, если код найден в таблице (rem_sec < 144) и при этом
  *   - истории нет (sector_history_valid == 0: первый кадр после включения
  *     или после отбракованного кадра) - номер принимается без проверки, либо
  *   - номер попал в окно соседства {lsec, cursec, rsec} предыдущего
  *     принятого кадра.
  *
  * Иначе serrcnt2++ и, если история есть, одна попытка bit_err_corr():
  * при badbit_value < 1000 инвертируется наименее надёжный бит; кадр
  * принимается, только если новый номер попал в окно соседства, иначе
  * data_byte и rem_sec возвращаются к исходным.
  *
  * Если кадр так и не принят: serrcnt1++, errorflag = 1, история сбрасывается
  * (sector_history_valid = 0). sector / lsector / rsector и окно соседства
  * остаются от последнего принятого кадра, угол в этом кадре НЕ пересчитывается
  * (см. main()), а следующий кадр с допустимым кодом принимается без проверки
  * соседства - так головка не "залипает" после реального проскока.
  *
  * Если кадр принят: save_sector() обновляет окно соседства, errorflag = 0;
  * sector / lsector / rsector - то, чем пользуется calc_ang().
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/

/* История пригодна только после принятого кадра. Сбрасывается здесь при
   отбраковке кадра и в main(), если вычисленный угол вышел из [0, 360). */
static uint8_t sector_history_valid = 0U;

void err_corr(void)
{
    const uint8_t raw_sec = rem_sec;
    uint8_t accepted = 0U;

    errorflag = 1U;

    /* Обычный кадр либо первое измерение после разрыва. */
    if (raw_sec < BIT_TAB_SIZE) {
        if ((!sector_history_valid) ||
            (raw_sec == cursec) ||
            (raw_sec == lsec) ||
            (raw_sec == rsec)) {
            accepted = 1U;
        }
    }

    if (!accepted) {
        serrcnt2++;

        /* Корректировать можно только относительно действительной истории.
           Вызываем O(1) bit_err_corr(); при непопадании в окно откатываем data_byte. */
        if (sector_history_valid) {
            const uint16_t saved_code = data_byte;
            bit_err_corr();
            if ((rem_sec == cursec) || (rem_sec == lsec) || (rem_sec == rsec)) {
                accepted = 1U;
            } else {
                data_byte = saved_code;
                rem_sec = raw_sec;
            }
        }
    }

    if (!accepted) {
        serrcnt1++;
        sector_history_valid = 0U;

        /* cursec/lsec/rsec и sector/lsector/rsector
           остаются от последнего принятого измерения. */
        return;
    }

    /* Сюда попадают только номера 0..BIT_TAB_SIZE-1. */
    save_sector();

    sector  = cursec;
    lsector = lsec;
    rsector = rsec;
  
    sector_history_valid = 1U;
    errorflag = 0U;
}



/**
  * @brief  Субпиксельная координата СОСЕДНЕГО (третьего) репера.
  *
  * Нужна select_angle_pair(), когда точка съёма offset вышла за пределы кодовой
  * пары. Центр соседнего репера прогнозируется по локальному шагу пары
  * (expected = 2*s_l1 - s_l2 слева или 2*s_l2 - s_l1 справа) и уточняется тем же
  * субпиксельным ядром BR4_C(), что и s_l1, s_l2 в mes_piks(). Отличие от
  * mes_piks() только в окне поиска целого максимума: +-NEIGHBOR_SEARCH_PIX вокруг
  * прогноза вместо [start+4, start+16), чтобы у края линейки в окно не попадали
  * биты кода. buf_x2 заполняется так же: buf_x1[i] * buf_k[i].
  *
  * @param  expected прогноз центра репера, пикс.
  * @param  position куда записать измеренный центр (только при успехе)
  * @retval 1 - репер измерен и лежит не дальше NEIGHBOR_TOLERANCE_PIX от прогноза;
  *         0 - прогноз вне [NEIGHBOR_CENTER_MIN, NEIGHBOR_CENTER_MAX], репер
  *             слишком тёмный или не найден
  */
/*-----------------------------------------------------------------------------------*/
static int measure_neighbor_fiducial(float expected, float *position)
{
  if (!(expected >= (float)NEIGHBOR_CENTER_MIN && expected <= (float)NEIGHBOR_CENTER_MAX)) {
    return 0;
  }
  const int center = (int)(expected + 0.5f);
  const int first = (center - NEIGHBOR_SEARCH_PIX < 5) ? 5 : (center - NEIGHBOR_SEARCH_PIX);
  const int last = (center + NEIGHBOR_SEARCH_PIX > 122) ? 122 : (center + NEIGHBOR_SEARCH_PIX);
  int peak = first;
  float peak_level = 0.0f;

  /* BR4_C читает +-3 пикселя вокруг максимума (+-4 во внешних попытках - их
     он заполняет сам из buf_x1 * buf_k). */
  for (int i = first - 3; i <= last + 3; ++i) {
    const float value = buf_x1[i] * buf_k[i];
    if (!(value >= 0.0f && value <= 65535.0f)) {
      return 0;
    }
    buf_x2[i] = value;
    if (i >= first && i <= last && value > peak_level) {
      peak_level = value;
      peak = i;
    }
  }
  if (!(peak_level >= 0.5f * (float)max_data) || !(peak_level > 0.0f)) {
    return 0;
  }
  const float measured = BR4_C(buf_x2, peak);
  if (!(measured >= 0.0f) || fabsf(measured - expected) > NEIGHBOR_TOLERANCE_PIX) {
    return 0;
  }
  *position = measured;
  return 1;
}




/**
  * @brief  Выбор пары реперов для угла: непрерывность при смене пары.
  *
  * ПРОБЛЕМА. Кодовая пара (s_l1, s_l2) сменяется на краю окна find_startpixel(),
  * когда центр левого репера s_l1 ~67, т.е. на ~3 пикс. ПРАВЕЕ offset (64).
  * В последних кадрах перед сменой точка съёма лежит левее s_l1, и угол
  * ЭКСТРАПОЛИРУЕТСЯ за пределы сектора с масштабом k_pix этой пары; после смены
  * тот же угол ИНТЕРПОЛИРУЕТСЯ по соседней паре. Расхождение пропорционально
  * s_l1 - offset и складывается из дисторсии объектива, ошибок дальних реперов
  * (у края линейки) и разной ширины соседних секторов: выходной угол скачет на
  * единицы угловых секунд при каждой смене пары, а при дребезге выбора пары на
  * краю окна - несколько раз подряд.
  *
  * РЕШЕНИЕ. Угол всегда считается по паре, ОХВАТЫВАЮЩЕЙ offset:
  *   s_l1 <= offset <= s_l2 -> кодовая пара (s_l1, s_l2), сектор sector;
  *   offset < s_l1          -> пара (s_l0, s_l1), сектор lsector, s_l0 слева;
  *   offset > s_l2          -> пара (s_l2, s_l0), сектор rsector, s_l0 справа.
  * Угловая пара сменяется ровно тогда, когда общий репер A проходит через
  * offset, и в этой точке обе формулы calc_ang() дают одно и то же значение:
  *   пара (A, B): ang_tab[k]   + (offset - s_A) * k_pix(A, B)               = ang_tab[k],
  *   пара (C, A): ang_tab[k-1] + (offset - s_C) * dAng(k-1) / (s_A - s_C)   = ang_tab[k],
  * а чувствительность к координатам дальних реперов B и C там равна нулю.
  * Рядом с точкой смены пары расходятся лишь на (offset - s_A) * (разность их
  * k_pix): при шуме s_A в сотые доли пикселя это сотые доли угловой секунды,
  * поэтому дребезг выбора угловой пары на угол не влияет. Смена кодовой пары
  * на краю окна тоже больше не видна: в этой зоне обе кодовые пары дают одну
  * и ту же угловую пару (C, A) с сектором k-1.
  *
  * Третий репер измеряется только при s_l1 > offset или s_l2 < offset (при
  * offset = 64 - около 3.5 пикс. хода из 51, т.е. ~7% кадров): ~11 умножений и
  * один вызов BR4_C(), порядка 1 мкс на 216 МГц. Если его измерить не удалось
  * (offset у края окна offset_cal(), загрязнение репера), угол считается по
  * кодовой паре, как раньше, и увеличивается ang_pair_fallbacks.
  *
  * @param  pair_sector сектор угловой пары (индекс её левого репера в ang_tab)
  * @param  left        субпиксельная координата левого репера угловой пары
  * @param  right       субпиксельная координата правого репера угловой пары
  * @retval ang_pair_shift: 0 - кодовая пара, -1 - сдвиг влево, +1 - вправо
  */
/*-----------------------------------------------------------------------------------*/
static int select_angle_pair(int16_t *pair_sector, float *left, float *right)
{
  const float point = (float)offset;
  float neighbor;

  *pair_sector = sector;
  *left = s_l1;
  *right = s_l2;
  ang_pair_shift = 0;

  if (s_l1 > point) {
    if (measure_neighbor_fiducial(2.0f * s_l1 - s_l2, &neighbor)) {
      s_l0 = neighbor;
      *pair_sector = lsector;
      *left = neighbor;
      *right = s_l1;
      ang_pair_shift = -1;
    } else {
      ++ang_pair_fallbacks;
    }
  } else if (s_l2 < point) {
    if (measure_neighbor_fiducial(2.0f * s_l2 - s_l1, &neighbor)) {
      s_l0 = neighbor;
      *pair_sector = rsector;
      *left = s_l2;
      *right = neighbor;
      ang_pair_shift = 1;
    } else {
      ++ang_pair_fallbacks;
    }
  }
  return ang_pair_shift;
}




/**
  * @brief  Шаг 7 конвейера: ВЫЧИСЛЕНИЕ УГЛА.
  *
  * Дано: номер сектора sector и его соседи lsector/rsector (после err_corr()),
  * субпиксельные координаты реперов кодовой пары s_l1 (левый) и s_l2 (правый),
  * точка съёма offset, калибровочная таблица ang_tab.
  *
  * Сначала select_angle_pair() выбирает УГЛОВУЮ пару (left, right) с сектором
  * pair_sector так, чтобы offset лежал между её реперами (обычно это та же
  * кодовая пара; у края сектора - пара с соседним репером s_l0).
  *
  * Расчёт (линейная интерполяция внутри сектора угловой пары):
  *     ts_l2    = offset - left            смещение точки съёма от левого репера, пикс.
  *     ts_l1    = offset - right           то же от правого репера, пикс.
  *     pix_dif  = ts_l2 - ts_l1 = right - left     ширина сектора, пикс.
  *     angle_dif= ang_tab[pair_sector+1] - ang_tab[pair_sector]  (+360 через 0)
  *     k_pix    = angle_dif / pix_dif      МАСШТАБ, град/пиксель (свой для сектора!)
  *     t_l1     = ang_tab[pair_sector] + ts_l2 * k_pix
  *     t_l      = 360 - t_l1               разворот направления отсчёта
  *     cur_ang  = t_l, приведённое к [0, 360)
  *
  * Ключевой момент: k_pix берётся НЕ из номинала 2.5/51, а из реальной ширины
  * конкретного сектора и реальных углов его границ. Поэтому ошибки нанесения
  * шкалы (до +-90 угл.сек) уходят в ang_tab и компенсируются.
  *
  * cur_sector и pix_dif относятся к угловой паре. В стробе angtab_cal()
  * (s_l1 ~ offset - 25.5) offset лежит внутри кодовой пары, поэтому там угловая
  * пара совпадает с кодовой и калибровка ang_tab измеряет прежнюю величину
  * s_l2 - s_l1.
  *
  * Результат: cur_ang_X - "сырой" угол текущего кадра. Наружу отдаётся cur_ang_E,
  * который обновляется из cur_ang_X в main() только при errorflag == 0.
  *
  * @param  none
  * @retval 1 - угол вычислен, 0 - кадр отбракован
  */
/*-----------------------------------------------------------------------------------*/
static int calc_ang(void) {

  int16_t pair_sector;
  float pair_left;
  float pair_right;

  if ((unsigned)sector >= BIT_TAB_SIZE || (unsigned)lsector >= BIT_TAB_SIZE ||
      (unsigned)rsector >= BIT_TAB_SIZE) {
    return 0;
  }
  (void)select_angle_pair(&pair_sector, &pair_left, &pair_right);
  const int16_t pair_rsector = (pair_sector == BIT_TAB_SIZE - 1) ? 0 : (int16_t)(pair_sector + 1);
  cur_sector=pair_sector;
  ang_s_left=pair_left;
  ang_s_right=pair_right;


    ts_l2=-(pair_left-offset);
    ts_l1=-(pair_right-offset);
    pix_dif=ts_l2-ts_l1;
    /* Reject coincident optical edges before interpolation. */
    if (!isfinite(pix_dif) || fabsf(pix_dif) < 0.25f) {
      return 0;
    }
    r_angle=ang_tab[pair_rsector];
    l_angle=ang_tab[pair_sector];
    angle_dif=r_angle-l_angle;
    if (angle_dif<0) angle_dif+=360;
    k_pix=angle_dif/pix_dif;

    t_l1=l_angle+ts_l2*k_pix;


    t_l=360-t_l1;


//    0-360
    if (t_l < 0.0f) {
      t_l += 360.0f;
    } else if (t_l >= 360.0f) {
      t_l -= 360.0f;
    }

    if (!(t_l >= 0.0f && t_l < 360.0f)) {
      return 0;
    }
    cur_ang = t_l;
    cur_ang_X = t_l;
    return 1;

}
















/**
  * @brief  BR4 - субпиксельная оценка центра пятна по 4 отсчётам (базовый вариант).
  *
  * Метод: строятся две АНТИСИММЕТРИЧНЫЕ свёртки сигнала с ядром (+1,+1,-1,-1),
  * сдвинутые друг относительно друга на 1 пиксель:
  *     g0 = x[c-2]+x[c-1]-x[c+1]-x[c+2]
  *     g1 = x[c-1]+x[c] - x[c+2]-x[c+3]
  * Для симметричного пятна такая свёртка равна нулю ровно в его центре и почти
  * линейна рядом с ним. Поэтому ноль ищется линейной интерполяцией между g0 и g1:
  *     центр = c + g0 / (g0 - g1)
  * Преимущество перед центром масс: результат не зависит ни от постоянного
  * пьедестала, ни от общей амплитуды сигнала (обе величины сокращаются).
  * Ветвление по условию x[c+1] >= x[c-1] выбирает, с какой стороны от c лежит
  * истинный центр, чтобы интерполяция всегда шла по возрастающему интервалу.
  *
  * В текущей прошивке НЕ вызывается - используется вариант BR4_C.
  *
  * @param  mas        массив отсчётов
  * @param  centor_int индекс максимума
  * @retval дробная координата центра
  */
/*-----------------------------------------------------------------------------------*/
float BR4 (float *mas, int centor_int)
{
  
  if (mas[centor_int+1] >= mas[centor_int-1]) {
    g0 = mas[centor_int-2] + mas[centor_int-1] - mas[centor_int+1] - mas[centor_int+2] ;
    g1 = mas[centor_int-1] + mas[centor_int] - mas[centor_int+2] - mas[centor_int+3];
  }
  else {
    g0 = mas[centor_int-3] + mas[centor_int-2] - mas[centor_int] - mas[centor_int+1];
    g1 = mas[centor_int-2] + mas[centor_int-1] - mas[centor_int+1] - mas[centor_int+2];
    centor_int = centor_int - 1;
  }    
  if (g0 == g1) 
    g0++;
 
  delBR4=g0/(g0-g1);
  return centor_int+delBR4;
}




/**
  * @brief  BR4_C - РАБОЧИЙ субпиксельный алгоритм (BR4 + компенсация S-образной ошибки).
  *
  * Любая 4-точечная оценка центра даёт систематическую ошибку, периодическую по
  * дробной части координаты с периодом ровно 1 пиксель (т.н. S-curve / pixel
  * locking - следствие дискретизации непрерывного пятна конечным числом отсчётов).
  * Здесь она моделируется первой гармоникой:
  *     delta = 100 * g0/(g0-g1) + 100      (delta = 0..200 <-> дробная часть -1..+1)
  *     ampl  = k_comp * sin( (delta-100)*pi/50 + phase ) = k_comp * sin(2*pi*frac)
  *     результат = c + g0/(g0-g1) - ampl
  * k_comp = 0.01 пикселя - амплитуда поправки, phase - её фаза.
  * Вызывается через mes_piks(); arm_sin_f32 - быстрый синус из CMSIS-DSP.
  *
  * @param  mas        массив отсчётов (обычно buf_x2 - с учётом buf_k)
  * @param  centor_int индекс максимума
  * @retval дробная координата центра репера
  */
/*-----------------------------------------------------------------------------------*/
float BR4_C (float *mas, int peak)
{
  int use_right = mas[peak+1] >= mas[peak-1];
  for (unsigned attempt = 0; attempt < 4U; ++attempt, use_right = !use_right) {
    const int outer = attempt >= 2U;
    const int base = use_right ? peak + outer : peak - 1 - outer;
    if (outer) {
      const int edge = use_right ? peak + 4 : peak - 4;
      if (edge < 0 || edge >= (int)(sizeof buf_x1 / sizeof buf_x1[0])) {
        continue;
      }
      const float value = buf_x1[edge] * buf_k[edge];
      if (!(value >= 0.0f && value <= 65535.0f)) {
        continue;
      }
      mas[edge] = value;
    }

    g0 = mas[base-2] + mas[base-1] - mas[base+1] - mas[base+2];
    g1 = mas[base-1] + mas[base] - mas[base+2] - mas[base+3];
    const float denominator = g0 - g1;
    if (fabsf(denominator) < 1.0f || (outer && !(g0 <= 0.0f && g1 >= 0.0f))) {
      continue;
    }
    const float fraction = g0 / denominator;
    if (!(fraction >= 0.0f && fraction <= 1.0f)) {
      continue;
    }

    /* The compensation repeats every pixel, including the outer intervals. */
    delta = use_right ? 0 : -100;
    delta += 100 * fraction + 100;
    if (delta >= 1 && delta < 200) {
      ampl = k_comp * arm_sin_f32((delta-100)*M_PI/50.+phase);
    } else {
      ampl = 0;
    }

    optical_peak.base = base;
    optical_peak.fraction = fraction;
    optical_peak.compensation = ampl;
    optical_peak.position = base + fraction - ampl;
    if (attempt != 0U) {
      ++br4_neighbor_recoveries;
    }
    return optical_peak.position;
  }
  return -1.0f;
}


/*-----------------------------------------------------------------------------------*/




/**
  * @brief  Оценка качества измерения: остаток относительно сглаженной траектории.
  *
  * ЗАЧЕМ. Абсолютной эталонной шкалы в системе нет, поэтому критерием качества
  * служит ГЛАДКОСТЬ выдаваемого угла при равномерном вращении вала.
  *
  * КАК. avg_buf - сдвиговый буфер 30 последних углов (avg_buf[0] - свежайший).
  *   avg_ang_X = (1/30) * SUM avg_buf[i]        - среднее по окну
  *   avg_cur   = avg_ang_X - avg_buf[15]        - остаток в центре окна
  * При постоянной скорости истинный угол линеен по времени, среднее линейной
  * функции по симметричному окну равно её значению в центре, значит avg_cur -
  * это ОШИБКА измерения, очищенная от самого движения (ФВЧ-фильтр).
  *
  * За оборот накапливаются экстремумы cur_min / cur_max. Переход через 0/360
  * детектируется по условию "свежий < 0.5 и старый > 359.5" (или наоборот) -
  * это же даёт счётчики оборотов rev_right_cnt / rev_left_cnt и инкремент
  * avg_minmax_num ("прошёл ещё один оборот").
  * Экстремумы усредняются по offset_avg_num оборотам, и получается
  *     min_max = avg_max - avg_min
  * - размах ошибки, ЦЕЛЕВАЯ ФУНКЦИЯ для offset_cal() и angk_cal().
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void find_avg() {        
    avg_buf[29]=avg_buf[28];
    avg_buf[28]=avg_buf[27];
    avg_buf[27]=avg_buf[26];
    avg_buf[26]=avg_buf[25];
    avg_buf[25]=avg_buf[24];
    avg_buf[24]=avg_buf[23];
    avg_buf[23]=avg_buf[22];
    avg_buf[22]=avg_buf[21];
    avg_buf[21]=avg_buf[20];
    avg_buf[20]=avg_buf[19];
    avg_buf[19]=avg_buf[18];
    avg_buf[18]=avg_buf[17];
    avg_buf[17]=avg_buf[16];
    avg_buf[16]=avg_buf[15];
    avg_buf[15]=avg_buf[14];
    avg_buf[14]=avg_buf[13];
    avg_buf[13]=avg_buf[12];
    avg_buf[12]=avg_buf[11];
    avg_buf[11]=avg_buf[10];
    avg_buf[10]=avg_buf[9];
    avg_buf[9]=avg_buf[8];
    avg_buf[8]=avg_buf[7];
    avg_buf[7]=avg_buf[6];
    avg_buf[6]=avg_buf[5];
    avg_buf[5]=avg_buf[4];
    avg_buf[4]=avg_buf[3];
    avg_buf[3]=avg_buf[2];
    avg_buf[2]=avg_buf[1];
    avg_buf[1]=avg_buf[0];
    avg_buf[0]=cur_ang_X;

    
    float s_buf = 0.0f;
    for (int i = 0; i < 30; i++) {
      s_buf += avg_buf[i];
    }
    sum_avg_buf = s_buf;

    if ((cur_ang_X > 0.5f) && (cur_ang_X < 359.5f)) {
      rev_en = 1;
      avg_ang_X = s_buf * (1.0f / 30.0f);
      avg_cur = avg_ang_X - avg_buf[15];

      if ((cur_min > avg_cur) && (avg_cur > 0.0f)) {
        cur_min = avg_cur;
      }
      if ((cur_max < avg_cur) && (avg_cur < 0.1f)) {
        cur_max = avg_cur;
      }
    }
    else if ((avg_buf[0] < 0.5f) && (avg_buf[29] > 359.5f) && (rev_en == 1)) {
      
      rev_en=0;
      
      rev_right_cnt++;


      
      avg_minmax_num++;
      
      
      sum_avg_min = 0;
      for (int i=offset_avg_num-1;i>0;i--) {
        min_buf[i]=min_buf[i-1];
        sum_avg_min+=min_buf[i];
      }
      min_buf[0]=cur_min;
      sum_avg_min+=min_buf[0];
      avg_min=sum_avg_min/offset_avg_num;
      
      cur_min=avg_cur;
      
      
      sum_avg_max = 0;
      for (int i=offset_avg_num-1;i>0;i--) {
        max_buf[i]=max_buf[i-1];
        sum_avg_max+=max_buf[i];
      }
      max_buf[0]=cur_max;
      sum_avg_max+=max_buf[0];
      avg_max=sum_avg_max/offset_avg_num;

      cur_max=avg_cur;
      

      min_max=avg_max-avg_min;
      
      

      
    }
    

    else if ((avg_buf[29] < 0.5f) && (avg_buf[0] > 359.5f) && (rev_en == 1)) {
      
      rev_en=0;
      
      rev_left_cnt++;

      

      avg_minmax_num++;
      
      
      sum_avg_min = 0;
      for (int i=offset_avg_num-1;i>0;i--) {
        min_buf[i]=min_buf[i-1];
        sum_avg_min+=min_buf[i];
      }
      min_buf[0]=cur_min;
      sum_avg_min+=min_buf[0];
      avg_min=sum_avg_min/offset_avg_num;
      
      cur_min=avg_cur;
      
      
      sum_avg_max = 0;
      for (int i=offset_avg_num-1;i>0;i--) {
        max_buf[i]=max_buf[i-1];
        sum_avg_max+=max_buf[i];
      }
      max_buf[0]=cur_max;
      sum_avg_max+=max_buf[0];
      avg_max=sum_avg_max/offset_avg_num;

      cur_max=avg_cur;
      

      min_max=avg_max-avg_min;
      
      
      
    }

}




/**
  * @brief  СКОЛЬЗЯЩЕЕ СРЕДНЕЕ ВЫДАВАЕМОГО УГЛА (снимок SNAP для мастера).
  *
  * ЗАЧЕМ. Угол считается на каждом кадре (~9.7 кГц), а мастер опрашивает головку
  * с частотой ~100 Гц: мгновенный угол одного кадра несёт весь шум кадра, а
  * остальные ~99 кадров между опросами пропадают. Поэтому в снимок публикуется
  * среднее по последним OUT_AVG_N принятым кадрам (идея та же, что в find_avg()):
  * шум независимых кадров падает в sqrt(OUT_AVG_N) раз (в 10 раз при N = 100).
  *
  * МЕТКА ВРЕМЕНИ. При равномерном вращении среднее угла по окну равно углу в
  * момент ЦЕНТРА ТЯЖЕСТИ окна, а не в момент последнего кадра: при N = 100 это на
  * (N - 1) / 2 кадра ~ 5.1 мс раньше. Поэтому вместе со средним публикуется среднее
  * меток середины экспозиции кадров окна - от него головка считает age_us при SNAP
  * (~5.1..5.4 мс вместо ~0.02..0.23 мс), и мастер (pc_sync_compensate_udeg)
  * приводит угол к моменту SNAP. С меткой последнего кадра угол отставал бы на
  * omega * 5.1 мс (0.6 град при 120 град/с).
  *
  * ТОЧНОСТЬ. Сумма 100 углов во float, как в find_avg(), теряет единицы угловых
  * секунд (шаг float около 36000 - 0.004 град) и ломается на переходе 0/360.
  * Здесь углы кадров хранятся в мкград (uint32), а суммы - точные целые суммы
  * смещений от самого старого кадра окна (out_avg_wrap() учитывает переход
  * 0/360); при сдвиге окна опора переносится за O(1), ошибка не накапливается.
  *
  * ЗАЩИТА.
  *   - разрыв: между принятыми кадрами (или после последнего из них) прошло
  *     больше OUT_AVG_MAX_GAP_US - окно сбрасывается, без новых кадров снимок
  *     недостоверен (error = 1);
  *   - кадры старше OUT_AVG_MAX_SPAN_US от свежего и размах окна больше
  *     OUT_AVG_MAX_ANGLE_SPAN_UDEG (очень высокая скорость) выбрасываются;
  *   - грубый выброс: неверно прочитанный сектор даёт ошибку 2.5 град, а среднее
  *     размазало бы её на всё окно (0.025 град = 90 угл. с на 10 мс). Поэтому кадр,
  *     отклонившийся от прогноза по средней скорости окна больше чем на
  *     OUT_AVG_OUTLIER_UDEG (при одном кадре в окне - шаг больше
  *     OUT_AVG_FIRST_STEP_UDEG), в окно не берётся; OUT_AVG_MAX_OUTLIERS таких подряд -
  *     это реальный скачок угла, и окно начинается заново.
  * Отбракованный кадр (errorflag) окно не портит: снимок остаётся средним уже
  * принятых кадров со своей меткой времени.
  * OUT_AVG_N = 1 - выдача угла каждого кадра, как раньше (но без потерь float).
  */
/*-----------------------------------------------------------------------------------*/
#define OUT_AVG_N                    100U        /* кадров в окне, ~10.3 мс */
#define OUT_AVG_MAX_GAP_US           2000U       /* ~20 кадров без принятого угла */
#define OUT_AVG_MAX_SPAN_US          15000U      /* окно не длиннее 15 мс */
#define OUT_AVG_MAX_ANGLE_SPAN_UDEG  90000000    /* развёртка 0/360 однозначна */
#define OUT_AVG_OUTLIER_UDEG         250000      /* 0.25 град от прогноза */
#define OUT_AVG_FIRST_STEP_UDEG      2000000     /* 2 град: сектор 2.5 град отсекается */
#define OUT_AVG_MAX_OUTLIERS         3U
#define OUT_AVG_FULL_TURN_UDEG       360000000
#define OUT_AVG_HALF_TURN_UDEG       180000000

#if (OUT_AVG_N < 1U)
#error "OUT_AVG_N must be >= 1"
#endif

typedef struct {
  uint32_t angle_udeg[OUT_AVG_N];    /* угол кадра, мкград [0, 360e6) */
  uint32_t exp_cyccnt[OUT_AVG_N];    /* середина экспозиции кадра, такты DWT */
  int64_t  sum_angle;                /* SUM wrap(angle_i - angle[oldest]), мкград */
  uint64_t sum_time;                 /* SUM (exp_i - exp[oldest]), такты DWT */
  uint32_t oldest;                   /* индекс самого старого кадра = опора сумм */
  uint32_t count;                    /* кадров в окне, 0..OUT_AVG_N */
  uint32_t outliers;                 /* подряд отброшенных выбросов */
} out_avg_window_t;

static out_avg_window_t out_avg;
uint32_t out_avg_angle_udeg;         /* последнее опубликованное среднее, мкград */
uint32_t out_avg_exp_cyccnt;         /* его метка: центр тяжести меток экспозиции */
uint32_t out_avg_resets;             /* отладка: сбросы непустого окна */
uint32_t out_avg_rejected;           /* отладка: отброшенные выбросы */

/* Разность углов a - b в мкград, приведённая к (-180, 180] град. */
static int32_t out_avg_wrap(uint32_t a, uint32_t b)
{
  int32_t d = (int32_t)a - (int32_t)b;                                          // a, b < 360e6 < 2^31
  if (d > OUT_AVG_HALF_TURN_UDEG) {
    d -= OUT_AVG_FULL_TURN_UDEG;
  } else if (d <= -OUT_AVG_HALF_TURN_UDEG) {
    d += OUT_AVG_FULL_TURN_UDEG;
  }
  return d;
}

/* Деление с округлением к ближайшему (половина - от нуля), den > 0. */
static int64_t out_avg_div_round(int64_t num, int64_t den)
{
  return (num >= 0) ? (num + den / 2) / den : (num - den / 2) / den;
}

static void out_avg_reset(void)
{
  if (out_avg.count != 0U) {
    ++out_avg_resets;
  }
  out_avg.count = 0U;
  out_avg.outliers = 0U;
  out_avg.sum_angle = 0;
  out_avg.sum_time = 0U;
}

/* Убрать самый старый кадр; опорой сумм становится следующий за ним. */
static void out_avg_pop(void)
{
  out_avg_window_t *w = &out_avg;
  const uint32_t prev = w->oldest;

  w->oldest = (prev + 1U == OUT_AVG_N) ? 0U : (prev + 1U);
  if (--w->count == 0U) {
    w->sum_angle = 0;
    w->sum_time = 0U;
    return;
  }
  /* Вклад опорного кадра в суммы нулевой. При переносе опоры на следующий кадр
     смещения всех оставшихся count кадров уменьшаются на одну и ту же величину. */
  const int32_t d_angle = out_avg_wrap(w->angle_udeg[w->oldest], w->angle_udeg[prev]);
  const uint32_t d_time = w->exp_cyccnt[w->oldest] - w->exp_cyccnt[prev];
  w->sum_angle -= (int64_t)d_angle * (int64_t)w->count;
  w->sum_time -= (uint64_t)d_time * (uint64_t)w->count;
}

/**
  * @brief  Добавить в окно угол принятого кадра.
  * @param  angle_udeg угол кадра, мкград [0, 360e6)
  * @param  exp_cyccnt метка середины экспозиции кадра (DWT)
  */
static void out_avg_push(uint32_t angle_udeg, uint32_t exp_cyccnt)
{
  out_avg_window_t *w = &out_avg;

  if (w->count != 0U) {
    const uint32_t newest = (w->oldest + w->count - 1U) % OUT_AVG_N;
    const uint32_t gap = exp_cyccnt - w->exp_cyccnt[newest];

    if ((gap == 0U) || (gap > OUT_AVG_MAX_GAP_US * ENCODER_DWT_TICKS_PER_US)) {
      out_avg_reset();                                                          // разрыв или метка не новее последней
    } else {
      const int32_t step = out_avg_wrap(angle_udeg, w->angle_udeg[newest]);
      int64_t residual = step;
      int64_t limit = OUT_AVG_FIRST_STEP_UDEG;
      if (w->count >= 2U) {
        /* Прогноз шага по средней скорости окна: (newest - oldest) * gap / span. */
        const int32_t span_angle = out_avg_wrap(w->angle_udeg[newest], w->angle_udeg[w->oldest]);
        const uint32_t span_time = w->exp_cyccnt[newest] - w->exp_cyccnt[w->oldest];   // > 0
        residual -= out_avg_div_round((int64_t)span_angle * (int64_t)gap, (int64_t)span_time);
        limit = OUT_AVG_OUTLIER_UDEG;
      }
      if ((residual > limit) || (residual < -limit)) {
        ++out_avg_rejected;
        if (++w->outliers < OUT_AVG_MAX_OUTLIERS) {
          return;                                                               // одиночный выброс: кадр не берём
        }
        out_avg_reset();                                                        // серия: реальный скачок угла
      } else {
        w->outliers = 0U;
      }
    }
  }

  /* Освободить место и выбросить устаревшие кадры (опора переносится за O(1)). */
  while ((w->count != 0U) &&
         ((w->count == OUT_AVG_N) ||
          ((exp_cyccnt - w->exp_cyccnt[w->oldest]) > OUT_AVG_MAX_SPAN_US * ENCODER_DWT_TICKS_PER_US) ||
          (out_avg_wrap(angle_udeg, w->angle_udeg[w->oldest]) > OUT_AVG_MAX_ANGLE_SPAN_UDEG) ||
          (out_avg_wrap(angle_udeg, w->angle_udeg[w->oldest]) < -OUT_AVG_MAX_ANGLE_SPAN_UDEG))) {
    out_avg_pop();
  }

  const uint32_t slot = (w->oldest + w->count) % OUT_AVG_N;
  w->angle_udeg[slot] = angle_udeg;
  w->exp_cyccnt[slot] = exp_cyccnt;
  if (w->count != 0U) {
    w->sum_angle += out_avg_wrap(angle_udeg, w->angle_udeg[w->oldest]);
    w->sum_time += exp_cyccnt - w->exp_cyccnt[w->oldest];
  }
  ++w->count;
}

/**
  * @brief  Опубликовать снимок текущего кадра: среднее окна с меткой его центра
  *         тяжести или, если окно пусто/устарело, недостоверный кадр.
  * @param  frame_exp_cyccnt метка середины экспозиции текущего кадра (DWT)
  */
static void out_avg_publish(uint32_t frame_exp_cyccnt)
{
  out_avg_window_t *w = &out_avg;

  if (w->count != 0U) {
    const uint32_t newest = (w->oldest + w->count - 1U) % OUT_AVG_N;
    if ((frame_exp_cyccnt - w->exp_cyccnt[newest]) > OUT_AVG_MAX_GAP_US * ENCODER_DWT_TICKS_PER_US) {
      out_avg_reset();                                                          // нет новых кадров: угол устарел
    }
  }
  if (w->count == 0U) {
    snapshot_publish_timed(cur_ang_E, (uint16_t)sector, 1U, encoder_state, frame_exp_cyccnt);
    return;
  }

  const int64_t n = (int64_t)w->count;
  int64_t angle = (int64_t)w->angle_udeg[w->oldest] + out_avg_div_round(w->sum_angle, n);
  if (angle < 0) {
    angle += OUT_AVG_FULL_TURN_UDEG;
  } else if (angle >= OUT_AVG_FULL_TURN_UDEG) {
    angle -= OUT_AVG_FULL_TURN_UDEG;
  }
  out_avg_angle_udeg = (uint32_t)angle;
  out_avg_exp_cyccnt = w->exp_cyccnt[w->oldest] +
                       (uint32_t)((w->sum_time + (uint64_t)(w->count / 2U)) / (uint64_t)w->count);
  snapshot_publish_udeg_timed(out_avg_angle_udeg, (uint16_t)sector, 0U, encoder_state,
                              out_avg_exp_cyccnt);
}
    











/**
  * @brief  САМОКАЛИБРОВКА ТАБЛИЦЫ УГЛОВ СЕКТОРОВ ang_tab[] (метод замыкания оборота).
  *
  * На каждом из двух встречных проходов (0x11 -> state 0x20, 0x12 -> state 0x40)
  * накапливается по pix_dif_num_avg = 5 независимых измерений межреперного расстояния
  * pix_dif = s_l2 - s_l1 в симметричном однопиксельном стробе [offset-26..offset-25] /
  * [offset+25..offset+26] (51/2 = 25.5 пикс.).
  *
  * Направление вращения определяется автоматически на проходе 1 (cal_pass1_dir)
  * и проверяется как строго противоположное (-cal_pass1_dir) на проходе 2.
  * Защёлка old_sector = cur_sector гарантирует не более одного отсчёта на сектор
  * за один оборот вала.
  */
/*-----------------------------------------------------------------------------------*/
void angtab_cal(void) {

  static int16_t cal_prev_sector = -1;
  static int8_t cal_dir = 0;
  static int8_t cal_pass1_dir = 0;
  uint16_t crc16;

  if (start_calibrate > 0) {
    auto_cal = start_calibrate;
    start_calibrate = 0;
    old_sector = -1;
    cal_prev_sector = -1;
    cal_dir = 0;

    if (auto_cal == 1) {
      cal_pass1_dir = 0;
      pix_rdy_num1 = 0;
      for (unsigned char j = 0; j < BIT_TAB_SIZE; j++) {
        pix_rdy_tab1[j] = 0;
        pix_dif_sum1[j] = 0.0f;
        pix_dif_num1[j] = 0;
        new_ang_tab1[j] = 0.0f;
      }
    } else if (auto_cal == 2) {
      if (cal_pass1_dir == 0) {
        cal_pass1_dir = 1;
      }
      pix_rdy_num2 = 0;
      for (unsigned char j = 0; j < BIT_TAB_SIZE; j++) {
        pix_rdy_tab2[j] = 0;
        pix_dif_sum2[j] = 0.0f;
        pix_dif_num2[j] = 0;
        new_ang_tab2[j] = 0.0f;
      }
    }
  }

  if ((auto_cal == 1) || (auto_cal == 2)) {
    if ((cal_prev_sector >= 0) && (cur_sector != cal_prev_sector)) {
      int diff = (cur_sector - (int)cal_prev_sector + BIT_TAB_SIZE) % BIT_TAB_SIZE;
      if ((diff >= 1) && (diff <= 8)) {
        cal_dir = -1; /* индекс сектора растёт -> выходной угол убывает */
      } else if ((diff >= (BIT_TAB_SIZE - 8)) && (diff < BIT_TAB_SIZE)) {
        cal_dir = 1;  /* индекс сектора убывает -> выходной угол растёт */
      }
    }
    cal_prev_sector = (int16_t)cur_sector;

    if ((old_sector >= 0) && (cur_sector != old_sector)) {
      old_sector = -1;
    }
  }

  const uint8_t in_strobe =
      (((s_l1 >= (offset - 26)) && (s_l1 <= (offset - 25))) ||
       ((s_l2 >= (offset + 25)) && (s_l2 <= (offset + 26)))) ? 1U : 0U;

  if (auto_cal == 1) {
    if ((cal_dir != 0) && (cal_pass1_dir == 0)) {
      cal_pass1_dir = cal_dir;
    }

    if ((cal_dir != 0) && (cal_dir == cal_pass1_dir) &&
        (cur_sector != old_sector) && in_strobe) {
      old_sector = cur_sector;
      cal_sector = cur_sector;

      if (pix_rdy_tab1[cal_sector] == 0) {
        pix_dif_sum1[cal_sector] += pix_dif;
        pix_dif_num1[cal_sector]++;

        if (pix_dif_num1[cal_sector] >= pix_dif_num_avg) {
          pix_dif_tab1[cal_sector] = pix_dif_sum1[cal_sector] / (float)pix_dif_num1[cal_sector];
          pix_rdy_tab1[cal_sector] = 1;
          pix_rdy_num1++;

          if (pix_rdy_num1 >= BIT_TAB_SIZE) {
            float tmp_sum = 0.0f;
            for (unsigned char j = 0; j < BIT_TAB_SIZE; j++) {
              tmp_sum += pix_dif_tab1[j];
            }
            sum_Ai1 = tmp_sum;
            new_ang_tab1[0] = 0.0f;
            for (unsigned char j = 1; j < BIT_TAB_SIZE; j++) {
              new_ang_tab1[j] = new_ang_tab1[j - 1] + (pix_dif_tab1[j - 1] / sum_Ai1) * 360.0f;
            }
            auto_cal = 0;
            encoder_state = 0x20;
          }
        }
      }
    }
  } else if (auto_cal == 2) {
    if ((cal_dir != 0) && (cal_dir == -cal_pass1_dir) &&
        (cur_sector != old_sector) && in_strobe) {
      old_sector = cur_sector;
      cal_sector = cur_sector;

      if (pix_rdy_tab2[cal_sector] == 0) {
        pix_dif_sum2[cal_sector] += pix_dif;
        pix_dif_num2[cal_sector]++;

        if (pix_dif_num2[cal_sector] >= pix_dif_num_avg) {
          pix_dif_tab2[cal_sector] = pix_dif_sum2[cal_sector] / (float)pix_dif_num2[cal_sector];
          pix_rdy_tab2[cal_sector] = 1;
          pix_rdy_num2++;

          if (pix_rdy_num2 >= BIT_TAB_SIZE) {
            float tmp_sum = 0.0f;
            for (unsigned char j = 0; j < BIT_TAB_SIZE; j++) {
              tmp_sum += pix_dif_tab2[j];
            }
            sum_Ai2 = tmp_sum;
            new_ang_tab2[0] = 0.0f;
            for (unsigned char j = 1; j < BIT_TAB_SIZE; j++) {
              new_ang_tab2[j] = new_ang_tab2[j - 1] + (pix_dif_tab2[j - 1] / sum_Ai2) * 360.0f;
            }

            for (unsigned char j = 0; j < BIT_TAB_SIZE; j++) {
              new_ang_tab[j] = (new_ang_tab1[j] + new_ang_tab2[j]) * 0.5f;
            }

            memcpy(ang_tab, new_ang_tab, BIT_TAB_SIZE * 4);
            memcpy(&eeprom_buf[eeprom_ang_tab], &ang_tab, BIT_TAB_SIZE * 4);
            crc16 = 0xFFFFU;
            for (int i = eeprom_ang_tab; i < eeprom_ang_tab + BIT_TAB_SIZE * 4; i++) {
              crc16 = crc_16_step(eeprom_buf[i], crc16);
            }
            eeprom_buf[eeprom_ang_tab_crc + 0] = (uint8_t)(crc16 & 0xFFU);
            eeprom_buf[eeprom_ang_tab_crc + 1] = (uint8_t)(crc16 >> 8);
            i2c3_tx_wp = 0;
            LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_9);
            HAL_I2C_Mem_Write_IT(&I2c3Handle, EEPROM_DEVICE_PAGE0, eeprom_ang_tab & 0xFF,
                                 I2C_MEMADD_SIZE_8BIT, &eeprom_buf[eeprom_ang_tab], BIT_TAB_SIZE * 4 + 2);

            encoder_state = 0x40;
            auto_cal = 0;
          }
        }
      }
    }
  }
}

/**
  * @brief  Образ offset в EEPROM: 4 байта (стр. 6, адрес 1536), за ними CRC16.
  *
  * Байт 0 - offset (uint8_t, номер пикселя), байты 1..3 - нули. Размер блока
  * оставлен прежним (4 + 2 байта), карта EEPROM не меняется.
  *
  * @param  value точка съёма OFFSET_PIX_MIN..OFFSET_PIX_MAX
  * @param  image буфер образа, 4 байта
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void offset_eeprom_pack(uint8_t value, uint8_t *image) {

  image[0] = value;
  image[1] = 0U;
  image[2] = 0U;
  image[3] = 0U;
}

/**
  * @brief  Разбор 4-байтного образа offset из EEPROM (CRC16 проверяет init_vars()).
  *
  * Принимаются оба формата, встречающиеся в уже откалиброванных головках:
  *   - байт 0 = offset (uint8_t). Байты 1..3 не анализируются: промежуточная
  *     версия прошивки записывала в них содержимое соседних переменных ОЗУ;
  *   - все 4 байта = float с целым значением (исходный формат). У таких чисел
  *     младший байт равен 0, поэтому с первым форматом они не пересекаются.
  *
  * @param  image буфер образа, 4 байта
  * @param  value куда записать принятое значение (при отказе не изменяется)
  * @retval 1 - значение принято, 0 - образ отвергнут (остаётся offset по умолчанию)
  */
/*-----------------------------------------------------------------------------------*/
uint8_t offset_eeprom_unpack(const uint8_t *image, uint8_t *value) {

  float legacy;

  if ((image[0] >= OFFSET_PIX_MIN) && (image[0] <= OFFSET_PIX_MAX)) {
    *value = image[0];
    return 1U;
  }

  memcpy(&legacy, image, sizeof(legacy));
  if ((legacy >= (float)OFFSET_PIX_MIN) && (legacy <= (float)OFFSET_PIX_MAX)) {
    const uint8_t pixel = (uint8_t)legacy;
    if ((float)pixel == legacy) {
      *value = pixel;
      return 1U;
    }
  }
  return 0U;
}

/**
  * @brief  САМОКАЛИБРОВКА offset - поиск точки съёма угла на линейке.
  *
  * Задача одномерной минимизации: найти целое offset, при котором размах
  * остаточной ошибки min_max (см. find_avg) минимален.
  *
  * Реализована конечным автоматом по offset_phase; на каждую пробу нужно
  * offset_avg_num + 1 = 4 прохода через 0/360 (около 4 оборотов вала):
  *   0   - применить offset = offset_cur;
  *   1   - дождаться avg_minmax_num > 3, записать min_max в offset_minmax[],
  *         сдвинуться к следующему значению до offset_end; затем найти минимум
  *         в окне [offset_start, offset_end] = [63, 65];
  *         если минимум на ЛЕВОМ краю (<64) - расширять окно влево (фазы 2/3)
  *         до offset_start-offset_snum = 56;
  *         если на ПРАВОМ (>64) - вправо (фазы 4/5) до offset_end+offset_snum = 72;
  *         если ровно 64 - сразу на фазу 100;
  *   2/3, 4/5 - те же "применить и измерить" при расширении окна;
  *   100 - offset = offset_found, запись образа offset_eeprom_pack() (4 байта)
  *         + CRC16 в EEPROM (стр. 6, адрес 1536), encoder_state = 0x60,
  *         start_offset_cal = 0, переход на 101;
  *   101 - калибровка завершена, ничего не делать.
  *
  * Запуск - установка флагов (обнуляются offset_phase, avg_minmax_num,
  * массив offset_minmax[] = 1.0f, encoder_state = 0x50; команда 0x13
  * через encoder_calibration_command(), без SPI).
  * Время работы: примерно (число проб) * 4 оборота, то есть вал надо вращать
  * равномерно всё это время.
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void offset_cal(void) {

  uint16_t crc16;
  const int left_limit = (offset_start - offset_snum > OFFSET_PIX_MIN) ? (offset_start - offset_snum) : OFFSET_PIX_MIN;
  const int right_limit = (offset_end + offset_snum < OFFSET_PIX_MAX) ? (offset_end + offset_snum) : OFFSET_PIX_MAX;

  if (start_offset_cal > 0) {

    switch (offset_phase) {

    case 0:
      offset = (uint8_t)offset_cur;
      offset_phase = 1;
      break;

    case 1:
      if (avg_minmax_num > offset_avg_num) {
        if ((offset_cur >= offset_start) && (offset_cur <= offset_end)) {
          offset_min[offset_cur] = avg_min;
          offset_max[offset_cur] = avg_max;
          offset_minmax[offset_cur] = min_max;
        }
        avg_minmax_num = 0;

        if (offset_cur < offset_end) {
          offset_cur++;
          offset_phase = 0;
        } else {
          offset_tmp = 1.0f;
          offset_found = offset_start;
          for (int i = offset_start; i <= offset_end; i++) {
            if (offset_minmax[i] < offset_tmp) {
              offset_found = i;
              offset_tmp = offset_minmax[i];
            }
          }

          /* Если минимум попал на левый или правый край базового окна
             [offset_start, offset_end], расширяем поиск на offset_snum шагов
             наружу от соответствующей границы без повторного прогона уже
             измеренных точек. */
          if ((offset_found <= offset_start) && (offset_start > left_limit)) {
            offset_cur = offset_start - 1;
            offset_phase = 2;
          } else if ((offset_found >= offset_end) && (offset_end < right_limit)) {
            offset_cur = offset_end + 1;
            offset_phase = 4;
          } else {
            offset_phase = 100;
          }
        }
      }
      break;

    case 2:
      offset = (uint8_t)offset_cur;
      offset_phase = 3;
      break;

    case 3:
      if (avg_minmax_num > offset_avg_num) {
        offset_min[offset_cur] = avg_min;
        offset_max[offset_cur] = avg_max;
        offset_minmax[offset_cur] = min_max;
        avg_minmax_num = 0;

        if (offset_cur > left_limit) {
          offset_cur--;
          offset_phase = 2;
        } else {
          offset_tmp = 1.0f;
          offset_found = left_limit;
          for (int i = left_limit; i <= offset_end; i++) {
            if (offset_minmax[i] < offset_tmp) {
              offset_found = i;
              offset_tmp = offset_minmax[i];
            }
          }
          offset_phase = 100;
        }
      }
      break;

    case 4:
      offset = (uint8_t)offset_cur;
      offset_phase = 5;
      break;

    case 5:
      if (avg_minmax_num > offset_avg_num) {
        offset_min[offset_cur] = avg_min;
        offset_max[offset_cur] = avg_max;
        offset_minmax[offset_cur] = min_max;
        avg_minmax_num = 0;

        if (offset_cur < right_limit) {
          offset_cur++;
          offset_phase = 4;
        } else {
          offset_tmp = 1.0f;
          offset_found = offset_start;
          for (int i = offset_start; i <= right_limit; i++) {
            if (offset_minmax[i] < offset_tmp) {
              offset_found = i;
              offset_tmp = offset_minmax[i];
            }
          }
          offset_phase = 100;
        }
      }
      break;

    case 100:
      offset = (uint8_t)offset_found;                                           // use found offset

      offset_eeprom_pack(offset, &eeprom_buf[eeprom_offset]);                   // offset + 3 zero bytes to write buffer
      crc16 = 0xFFFFU;                                                          // CRC16 calc
      for (int i = eeprom_offset; i < eeprom_offset + 4; i++) {
        crc16 = crc_16_step(eeprom_buf[i], crc16);
      }
      eeprom_buf[eeprom_offset_crc + 0] = (uint8_t)(crc16 & 0xFFU);
      eeprom_buf[eeprom_offset_crc + 1] = (uint8_t)(crc16 >> 8);
      i2c3_tx_wp = 0;                                                           // tx_wp flag reset
      LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_9);                             // WP disable
      HAL_I2C_Mem_Write_IT(&I2c3Handle, EEPROM_DEVICE_PAGE6, eeprom_offset & 0xFF, I2C_MEMADD_SIZE_8BIT, &eeprom_buf[eeprom_offset], 6);

      encoder_state = 0x60;                                                     // set "offset calibration ready" status
      offset_phase = 101;
      start_offset_cal = 0;                                                     // reset offset calibration flag
      break;

    case 101:
    default:
      break;
    }
  }
}

/**
  * @brief  САМОКАЛИБРОВКА buf_k[] - прямое однопроходное выравнивание чувствительности.
  *
  * Так как масштабирование buf_x2[i] = buf_x1[i] * buf_k[i] строго линейно по buf_k[i],
  * для выравнивания амплитудного отклика фотодиодов достаточно одного цикла накопления
  * огибающей максимумов buf_x3[i] при единичных коэффициентах buf_k[] = 1.0f без
  * итеративных подгонок по порогу pix_min_max < 100 и искусственного перебора множителей.
  *
  * Фазы (anglek_phase), запуск через encoder_calibration_command(0x14), state = 0x70:
  *   0   - сбросить buf_k[0..127] = 1.0f и buf_x3[0..127] = 0.0f, запустить накопление
  *         максимумов в copy_data();
  *   1   - после (offset_avg_num + 1) полных оборотов вычислить прямые коэффициенты
  *         buf_k[i] = clamp(pix_max / buf_x3[i], ANGK_GAIN_MIN, ANGK_GAIN_MAX) на всём
  *         рабочем диапазоне [ANGK_CAL_PIX_MIN..ANGK_CAL_PIX_MAX] = [6..126] (неиспользуемые
  *         края 0..5 и 127 остаются равными 1.0f) и сразу перейти к сохранению (фаза 100);
  *   100 - записать buf_k (512 байт) + CRC16 в EEPROM (стр. 3, адрес 768),
  *         выставить encoder_state = 0x80, backlight_width_en = 1, start_angk_cal = 0;
  *   101 - завершено.
  */
/*-----------------------------------------------------------------------------------*/
void angk_cal(void) {

  uint16_t crc16;

  if (start_angk_cal > 0) {

    switch (anglek_phase) {

    case 0:
      for (int i = 0; i < 128; i++) {
        buf_k[i] = 1.0f;
        buf_x3[i] = 0.0f;
      }
      avg_minmax_num = 0;
      anglek_phase = 1;
      break;

    case 1:
      if (avg_minmax_num > offset_avg_num) {
        pix_max = 0.0f;
        pix_min = 4095.0f;
        for (int i = ANGK_CAL_PIX_MIN; i <= ANGK_CAL_PIX_MAX; i++) {
          if (buf_x3[i] >= ANGK_MIN_VALID_PEAK) {
            if (buf_x3[i] > pix_max) pix_max = buf_x3[i];
            if (buf_x3[i] < pix_min) pix_min = buf_x3[i];
          }
        }
        if (pix_max < ANGK_MIN_VALID_PEAK) {
          pix_min = pix_max;
        }
        pix_min_max = pix_max - pix_min;

        for (int i = ANGK_CAL_PIX_MIN; i <= ANGK_CAL_PIX_MAX; i++) {
          if ((pix_max >= ANGK_MIN_VALID_PEAK) && (buf_x3[i] >= ANGK_MIN_VALID_PEAK)) {
            float gain = pix_max / buf_x3[i];
            if (gain < ANGK_GAIN_MIN) gain = ANGK_GAIN_MIN;
            if (gain > ANGK_GAIN_MAX) gain = ANGK_GAIN_MAX;
            buf_k[i] = gain;
          } else {
            buf_k[i] = 1.0f;
          }
        }

        avg_minmax_num = 0;
        anglek_phase = 100;
      }
      break;

    case 100:
      memcpy(&eeprom_buf[eeprom_buf_k], &buf_k, 512);
      crc16 = 0xFFFFU;
      for (int i = eeprom_buf_k; i < eeprom_buf_k + 512; i++) {
        crc16 = crc_16_step(eeprom_buf[i], crc16);
      }
      eeprom_buf[eeprom_buf_k_crc + 0] = (uint8_t)(crc16 & 0xFFU);
      eeprom_buf[eeprom_buf_k_crc + 1] = (uint8_t)(crc16 >> 8);
      i2c3_tx_wp = 0;
      LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_9);
      HAL_I2C_Mem_Write_IT(&I2c3Handle, EEPROM_DEVICE_PAGE3, eeprom_buf_k & 0xFF,
                           I2C_MEMADD_SIZE_8BIT, &eeprom_buf[eeprom_buf_k], 514);

      encoder_state = 0x80;
      backlight_width_en = 1;
      anglek_phase = 101;
      start_angk_cal = 0;
      break;

    case 101:
    default:
      break;
    }
  }
}


/**
  * @brief  АРУ подсветки: удержание амплитуды сигнала в рабочем диапазоне АЦП.
  *
  * Медленный интегральный регулятор (+-1 тик за avg_amaxX_num = 10000 кадров,
  * около 1 раза в секунду), управляемая величина - ДЛИТЕЛЬНОСТЬ импульса
  * светодиода backlight_width_ticks (тики TIM4, 1 тик = 1/108 мкс), то есть экспозиция:
  *     avg_max_data = среднее max_data за avg_amaxX_num кадров
  *     avg_max_data < AGC_LEVEL_LOW  (2000) -> ширина++  (темно)
  *     avg_max_data > AGC_LEVEL_HIGH (2400) -> ширина--  (светло)
  * Ограничения AGC_WIDTH_MIN_TICKS..AGC_WIDTH_MAX_TICKS (500..2000 тиков, 4.6..18.5 мкс).
  * Заодно подстраивается тёмновой уровень: adc_offset = avg_max_data / 5.
  * В текущей сборке регулятор выключен: main() ставит agc_test_disable = 1 и
  * фиксирует backlight_width_ticks = 2000 (18.5 мкс).
  * Медленность регулятора намеренная: он не должен реагировать на смену сектора,
  * только на загрязнение оптики, старение светодиода и температуру.
  *
  * @param  none
  * @retval none
  */
/*-----------------------------------------------------------------------------------*/
void dac_ctrl(void)
{  
    if (agc_test_disable) {
        return;
    }
    adc_offset = avg_max_data / 5; 
    /* adc_offset задаётся независимо и здесь не изменяется. */
    max_level_pix = max_level - adc_offset;

    lasdac_counter++;
    avg_amaxX_summ += max_data;

    if (lasdac_counter < avg_amaxX_num) {
        return;
    }

    avg_max_data = avg_amaxX_summ / lasdac_counter;

    lasdac_counter = 0U;
    avg_amaxX_summ = 0U;

    if (!backlight_width_en) {
        return;
    }

    if (avg_max_data < AGC_LEVEL_LOW) {
        if (backlight_width_ticks < AGC_WIDTH_MAX_TICKS) {
            backlight_width_ticks++;
        }
    }
    else if (avg_max_data > AGC_LEVEL_HIGH) {
        if (backlight_width_ticks > AGC_WIDTH_MIN_TICKS) {
            backlight_width_ticks--;
        }
    }
}























/**
  * @brief  Блокирующая задержка на заданное число тиков TIM4 (1 тик = 1/108 мкс).
  *
  * Используется только в прерывании DMA2_Stream3_IRQHandler для выдержки tqt
  * перед импульсом SI фотолинейки. Прерывание по UPDATE на время задержки
  * запрещается, чтобы не сработал обработчик подсветки, и восстанавливается в конце.
  * Ожидание активным опросом флага (polling) - 20 мкс, заводить планировщик дороже.
  *
  * @param  ticks длительность задержки в тиках TIM4
  * @retval None
  */

static void Backlight_StartTimer(uint16_t ticks)
{
  if (ticks == 0) ticks = 1;

  LL_TIM_DisableCounter(TIM6);
  LL_TIM_SetAutoReload(TIM6, (uint32_t)(ticks - 1U));
  LL_TIM_SetCounter(TIM6, 0);
  LL_TIM_ClearFlag_UPDATE(TIM6);
  LL_TIM_EnableCounter(TIM6);
}

/**
  * @brief  Запуск одновибратора подсветки, привязанного к началу кадра (импульсу SI).
  *
  * Формирует на PA15 импульс: сначала пауза backlight_delay_ticks, затем вспышка
  * длительностью backlight_width_ticks. Обе выдержки отсчитывает TIM4 в режиме
  * вычитающего счёта с прерыванием по UPDATE (см. TIM4_IRQHandler и автомат
  * backlight_timer_state: IDLE -> DELAY -> WIDTH -> IDLE).
  * Привязка вспышки к SI делает экспозицию одинаковой для всех пикселей кадра.
  */
static void Backlight_StartFromSI(void)
{
  LL_TIM_DisableCounter(TIM6);
  LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_15);

  if (backlight_width_ticks == 0) {
    backlight_timer_state = BACKLIGHT_STATE_IDLE;
    return;
  }

  if (backlight_delay_ticks == 0) {
    LL_GPIO_SetOutputPin(GPIOA, LL_GPIO_PIN_15);
    backlight_timer_state = BACKLIGHT_STATE_WIDTH;
    Backlight_StartTimer(backlight_width_ticks);
  } else {
    backlight_timer_state = BACKLIGHT_STATE_DELAY;
    Backlight_StartTimer(backlight_delay_ticks);
  }
}
/**
  * @brief  Загрузка калибровок из EEPROM и начальная инициализация переменных.
  *
 * Порядок:
 *   1) ОДНО блокирующее чтение всей EEPROM (2048 байт) в eeprom_buf[];
 *   2) для каждого из четырёх блоков (ang_tab, buf_k, offset, lasdac)
 *      пересчитывается CRC16 и сравнивается с хранимой рядом контрольной суммой.
 *      Совпала - блок копируется в рабочую переменную и ставится флаг *_rdy = 1.
 *      Не совпала - блок молча игнорируется и остаётся значение по умолчанию,
 *      зашитое в код. Это защита от чтения "мусора" после сбоя записи;
 *   3) чтение перемычки конфигурации PB8 -> config_state (ориентация головки);
 *   4) заполнение таблицы delta_cor[] - табулированной синусоиды компенсации
 *      субпиксельной ошибки (используется неиспользуемыми вариантами BR6/BR8).
  *
  * @retval None
  */
void init_vars() {



  //EEPROM vars init
  HAL_I2C_Mem_Read(&I2c3Handle, EEPROM_DEVICE_PAGE0, 0, I2C_MEMADD_SIZE_8BIT, &eeprom_buf[0], eeprom_len, 1000);

  //Init ang_tab
  eeprom_crc16=0xFFFF;                                                          //CRC16 calc
  for (int i=eeprom_ang_tab;i<eeprom_ang_tab+BIT_TAB_SIZE*4;i++) {
    eeprom_crc16 = crc_16_step (eeprom_buf[i],eeprom_crc16);
  }
  eeprom_crc16_ang_tab=eeprom_buf[eeprom_ang_tab_crc] | (eeprom_buf[eeprom_ang_tab_crc+1]<<8);
  if (eeprom_crc16==eeprom_crc16_ang_tab) {
    memcpy(&ang_tab,&eeprom_buf[eeprom_ang_tab],BIT_TAB_SIZE*4);
    ang_tab_rdy=1;
  }

  //Init buf_k
  eeprom_crc16=0xFFFF;                                                          //CRC16 calc
  for (int i=eeprom_buf_k;i<eeprom_buf_k+512;i++) {
    eeprom_crc16 = crc_16_step (eeprom_buf[i],eeprom_crc16);
  }
  eeprom_crc16_buf_k=eeprom_buf[eeprom_buf_k_crc] | (eeprom_buf[eeprom_buf_k_crc+1]<<8);
  if (eeprom_crc16==eeprom_crc16_buf_k) {
    memcpy(&buf_k,&eeprom_buf[eeprom_buf_k],512);
    buf_k_rdy=1;
  }

  //Init offset
  eeprom_crc16=0xFFFF;                                                          //CRC16 calc
  for (int i=eeprom_offset;i<eeprom_offset+4;i++) {
    eeprom_crc16 = crc_16_step (eeprom_buf[i],eeprom_crc16);
  }
  eeprom_crc16_offset=eeprom_buf[eeprom_offset_crc] | (eeprom_buf[eeprom_offset_crc+1]<<8);
  if (eeprom_crc16==eeprom_crc16_offset) {
    offset_rdy=offset_eeprom_unpack(&eeprom_buf[eeprom_offset],&offset);
  }

  //Init lasdac
  eeprom_crc16=0xFFFF;                                                          //CRC16 calc
  for (int i=eeprom_lasdac;i<eeprom_lasdac+2;i++) {
    eeprom_crc16 = crc_16_step (eeprom_buf[i],eeprom_crc16);
  }
  eeprom_crc16_lasdac=eeprom_buf[eeprom_lasdac_crc] | (eeprom_buf[eeprom_lasdac_crc+1]<<8);
  if (eeprom_crc16==eeprom_crc16_lasdac) {
    memcpy(&lasdac,&eeprom_buf[eeprom_lasdac],2);
    lasdac_rdy=1;
  }

  //read config
  if (LL_GPIO_IsInputPinSet(GPIOB, LL_GPIO_PIN_8)) {
    config_state=1;
  }
  else {
    config_state=0;
  }


  //compensation BR4
  phase=0;
  for (unsigned char j=0;j<200;j++) {
   delta_cor[j]=0.01f*arm_sin_f32((float)((j-100)*3.1415926f/50.0f+phase));
  }


}

  







/**
  * @brief  Точка входа. Инициализация и бесконечный рабочий цикл.
  *
  * Архитектура программы - СУПЕРЦИКЛ без ОС:
  *   - прерывания выполняют только жёсткое реальное время (тактирование линейки,
  *     перекладывание кадра из DMA);
  *   - вся арифметика идёт в while(1) по флагу adc_rdy, выставленному из
  *     DMA2_Stream3_IRQHandler. Один проход цикла = один кадр линейки (~103 мкс).
  *
  * Порядок инициализации важен:
  *   HAL_Init -> SystemClock_Config (216 МГц от HSE 25 МГц через PLL) ->
  *   включение кэшей I-Cache/D-Cache (ускорение Cortex-M7; из-за D-Cache дальше
  *   в коде встречаются SCB_InvalidateDCache_by_Addr / SCB_CleanDCache_by_Addr -
  *   DMA пишет в ОЗУ мимо кэша, и кэш надо синхронизировать вручную) ->
  *   MX_*_Init (периферия) -> init_vars (калибровки из EEPROM) ->
  *   включение счётчика тактов DWT -> __enable_irq().
  *
  * Угол обновляется в cur_ang_E только если errorflag == 0. В снимок SNAP
  * публикуется скользящее среднее принятых кадров (out_avg_publish()).
  *
  * @retval int (не возвращается)
  */
int main(void)
{

  // MCU Configuration--------------------------------------------------------

  // Reset of all peripherals, Initializes the Flash interface and the Systick.
  HAL_Init();

  // Configure the system clock
  SystemClock_Config();
  HAL_NVIC_SetPriority(SysTick_IRQn, 4, 0);
  HAL_ResumeTick();
    
  // Enable I-Cache
  SCB_EnableICache();
  SCB_EnableDCache();

  // Initialize all configured peripherals
  MX_GPIO_Init();
  MX_DAC_Init();
  MX_ADC1_Init();
  MX_ADC2_Init();
  MX_TIM3_Init();
  MX_TIM6_Init();
  MX_I2C3_Init();

  init_vars();                                                                  // init variables

  /* Инициализировать Modbus RTU slave: индивидуальный адрес головки, USART1,
     230400/8E1; библиотека подключит IRQ USART1 и таймер паузы TIM2 (t3.5 = 200 мкс). */
  if (eMBInit(MB_RTU, MB_SLAVE_ADDRESS, 1, MB_BAUD, MB_PAR_EVEN, 1) != MB_ENOERR ||
      eMBEnable() != MB_ENOERR) Error_Handler();

  KIN1_InitCycleCounter();                                                      // enable DWT hardware
  KIN1_EnableCycleCounter();

  __enable_irq();                                                               // enable interrupts
  cycles_max=0;
  
  agc_test_disable = 1U;
  backlight_width_ticks = 1500;
  // Infinite loop
  while (1)
  {

    /* Флаг выставляется из DMA2_Stream3_IRQHandler: в buf_x0 лежит свежий
       кадр линейки. Весь расчёт ниже должен уложиться в период кадра (~103 мкс),
       контроль - по счётчику тактов DWT (cycles / cycles_max).              */
    if (adc_rdy == 1U) {                                                         // ADC frame ready flag
      const uint32_t proc_start_cyccnt = KIN1_GetCycleCounter();
      const uint32_t frame_exp_cyccnt = buf_x0_exp_cyccnt;
      copy_data();                                                              // copy TAOS data
      __DMB();
      adc_rdy = 0U;

      find_startpixel();                                                        // (??? cycles) find 1-st startpixel

      s_l1 = mes_piks (startpixel1);                                            // (440 cycles) calculate 1-st subpixel coordinates
      optical_current.edge[0] = optical_peak;

      s_l2 = mes_piks (startpixel2);                                            // (308 cycles) calculate 2-nd subpixel coordinates
      optical_current.edge[1] = optical_peak;

      const int valid_edges = s_l1 >= 0.0f && s_l2 > s_l1 && s_l2 <= 127.0f;
      if (valid_edges) {
        find_datablock();                                                       // (??? cycles) finding data bits
        calc_sector();                                                          // (??? cycles) calculate sector number
        err_corr();                                                             // (??? cycles) error control and correction
      } else {
        errorflag = 1U;
      }

      if (errorflag == 0U && calc_ang()) {
        find_avg();
        encoder_calibration_step();
        cur_ang_E = cur_ang_X;
        out_avg_push(snapshot_angle_deg_to_udeg(cur_ang_X), frame_exp_cyccnt);

        if (++optical_sequence == 0U) {
          optical_sequence = 1U;
        }
        if (!optical_history_end) {
          optical_history[optical_sequence & 63U].sequence = optical_sequence;
          optical_history[optical_sequence & 63U].dma_frame = adc_buffer_sequence;
          optical_history[optical_sequence & 63U].busy = adc_busy_at_copy;
          optical_history[optical_sequence & 63U].rejected_peaks = rejected_peaks;
          optical_history[optical_sequence & 63U].rejected_sector = rejected_sector;
          optical_history[optical_sequence & 63U].rejected_angle = rejected_angle;
          optical_history[optical_sequence & 63U].angle = cur_ang_E;
          if (optical_jump.ready && optical_sequence - optical_jump.after.sequence >= 16U) {
            __DMB();
            optical_history_end = optical_sequence;
          }
        }
        if (!optical_jump.ready) {
          optical_current.sequence = optical_sequence;
          optical_current.sector = (uint32_t)sector;
          optical_current.angle = cur_ang_E;
          const float step = fabsf(optical_current.angle - optical_previous.angle);
          if (optical_previous.sequence >= 64U && step >= 0.035f && step <= 0.065f) {
            optical_jump.before = optical_previous;
            optical_jump.after = optical_current;
            for (unsigned i = 0; i < 128U; ++i) {
              optical_jump.pixels[i] = buf_x1[i];
            }
            __DMB();
            optical_jump.ready = 1U;
          }
          optical_previous = optical_current;
        }
      } else if (!valid_edges) {
        ++rejected_peaks;
        if (!optical_reject.ready && optical_sequence >= 64U) {
          optical_reject.dma_frame = adc_buffer_sequence;
          optical_reject.previous_sequence = optical_sequence;
          optical_reject.start[0] = startpixel1;
          optical_reject.start[1] = startpixel2;
          optical_reject.peak[0] = optical_current.edge[0].peak;
          optical_reject.peak[1] = optical_current.edge[1].peak;
          optical_reject.position[0] = s_l1;
          optical_reject.position[1] = s_l2;
          for (unsigned i = 0; i < 128U; ++i) {
            optical_reject.raw[i] = buf_x0[i];
            optical_reject.pixels[i] = buf_x1[i];
          }
          __DMB();
          optical_reject.ready = 1U;
        }
      } else if (errorflag) {
        ++rejected_sector;
      } else {
        ++rejected_angle;
        errorflag = 1U;
        sector_history_valid = 0U;
      }


      /* Публикуем скользящее среднее OUT_AVG_N принятых кадров с меткой центра
         тяжести их середин экспозиции DWT (216 МГц), см. out_avg_push(). Пока окно
         свежее, отбракованный текущий кадр снимок не портит; без принятых кадров
         дольше OUT_AVG_MAX_GAP_US снимок недостоверен. */
      out_avg_publish(frame_exp_cyccnt);
      dac_ctrl();                                                               // DAC ctrl

      SCB_InvalidateDCache_by_Addr((uint32_t *)aADCxConvertedData,((2+31)/32)*32);
      Vsense = (aADCxConvertedData[0] * 3.3f) / 4095.0f;
      Temperature = ((Vsense - V25) * 1000.0f / Avg_Slope) + 25.0f;

      /* DWT->CYCCNT работает непрерывно (free-running), обеспечивая единую шкалу
         времени 4.63 нс между экспозицией линейки и приёмом байтов SNAP в USART1. */
      cycles = KIN1_GetCycleCounter() - proc_start_cyccnt;
      if (cycles > cycles_max) cycles_max = cycles;

    }

    /* Разбор адресных запросов Modbus в суперцикле (вещательный SNAP уже
       зафиксирован в TIM2_IRQHandler): FC06 holding[1] вызывает
       encoder_calibration_command(), а encoder_calibration_step() выше продвигает
       единственный активный автомат по достоверным кадрам. */
        /*
     * Обычно первый вызов разбирает EV_FRAME_RECEIVED,
     * второй — поставленный им EV_EXECUTE.
     * Ограничение оставляет время обработке энкодера.
     */
    for (unsigned mb_step = 0; mb_step < 2U; ++mb_step) {
        eMBErrorCode mb_status = eMBPoll();

        /*
         * Повреждённый RTU-кадр — ошибка обмена, не причина
         * останавливать измерения или считать периферию неисправной.
         */
        if (mb_status != MB_ENOERR && mb_status != MB_EIO)
            Error_Handler();
    }
  }

}

/**
  * @brief  Конфигурация тактирования: 216 МГц - максимум для STM32F722.
  *
  * HSE (внешний кварц) 25 МГц -> PLL: /M=25 -> 1 МГц, *N=432 -> 432 МГц,
  * /P=2 -> SYSCLK = 216 МГц. AHB /1 = 216 МГц, APB1 /4 = 54 МГц (таймеры 108 МГц),
  * APB2 /2 = 108 МГц (таймеры 216 МГц).
  * На такой частоте обязательны 7 тактов задержки Flash (LATENCY_7), режим
  * питания Scale 1 и Over-drive - иначе ядро не запустится стабильно.
  * @retval None
  */
void SystemClock_Config(void)
{
  LL_FLASH_SetLatency(LL_FLASH_LATENCY_7);

  if(LL_FLASH_GetLatency() != LL_FLASH_LATENCY_7)
  {
  Error_Handler();  
  }
  LL_PWR_SetRegulVoltageScaling(LL_PWR_REGU_VOLTAGE_SCALE1);
  LL_PWR_EnableOverDriveMode();
  LL_RCC_HSE_Enable();

   /* Wait till HSE is ready */
  while(LL_RCC_HSE_IsReady() != 1)
  {
    
  }
  LL_RCC_PLL_ConfigDomain_SYS(LL_RCC_PLLSOURCE_HSE, LL_RCC_PLLM_DIV_25, 432, LL_RCC_PLLP_DIV_2);
  LL_RCC_PLL_Enable();

   /* Wait till PLL is ready */
  while(LL_RCC_PLL_IsReady() != 1)
  {
    
  }
  LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);
  LL_RCC_SetAPB1Prescaler(LL_RCC_APB1_DIV_4);
  LL_RCC_SetAPB2Prescaler(LL_RCC_APB2_DIV_2);
  LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_PLL);

   /* Wait till System clock is ready */
  while(LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_PLL)
  {
  
  }
  LL_Init1msTick(216000000);
  LL_SYSTICK_SetClkSource(LL_SYSTICK_CLKSOURCE_HCLK);
  LL_SetSystemCoreClock(216000000);
}








/**
  * @brief  ADC1 + DMA2_Stream0: непрерывное измерение температуры кристалла.
  *
  * Канал LL_ADC_CHANNEL_TEMPSENSOR - внутренний термодатчик МК. Разрешение 12 бит,
  * время выборки 480 тактов (у внутренних каналов большое выходное сопротивление).
  * Запуск программный + ContinuousMode, DMA в кольцевом режиме бесконечно
  * обновляет aADCxConvertedData[0] - процессор просто читает актуальное значение.
  * Температура нужна как служебный параметр для телеметрии (внешний интерфейс
 * в разработке) и как
  * косвенный признак теплового дрейфа геометрии.
  * @param None
  * @retval None
  */
static void MX_ADC1_Init(void)
{
//## Configuration of DMA ##################################################
  // Enable the peripheral clock of DMA 
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_DMA2);
  // Configure the DMA transfer
  LL_DMA_SetChannelSelection(DMA2, LL_DMA_STREAM_0, LL_DMA_CHANNEL_0);
  LL_DMA_ConfigTransfer(DMA2,
                        LL_DMA_STREAM_0,
                        LL_DMA_DIRECTION_PERIPH_TO_MEMORY |
                        LL_DMA_MODE_CIRCULAR              |                     //  - DMA transfer in circular mode to match with ADC configuration:
                        LL_DMA_PERIPH_NOINCREMENT         |                     //  - DMA transfer from ADC without address increment.
                        LL_DMA_MEMORY_INCREMENT           |                     //  - DMA transfer to memory with address increment.
                        LL_DMA_PDATAALIGN_HALFWORD        |                     //  - DMA transfer from ADC by half-word to match with ADC configuration
                        LL_DMA_MDATAALIGN_HALFWORD        |                     //  - DMA transfer to memory by half-word to match with ADC conversion data
                        LL_DMA_PRIORITY_LOW               );
  // Set DMA transfer addresses of source and destination
  LL_DMA_ConfigAddresses(DMA2,
                        LL_DMA_STREAM_0,
                         LL_ADC_DMA_GetRegAddr(ADC1, LL_ADC_DMA_REG_REGULAR_DATA),
                         (uint32_t)&aADCxConvertedData[0],
                         LL_DMA_DIRECTION_PERIPH_TO_MEMORY);
  // Set DMA transfer size
  LL_DMA_SetDataLength(DMA2, LL_DMA_STREAM_0, 1);
  //## Activation of DMA #####################################################
  // Enable the DMA transfer
  LL_DMA_EnableStream(DMA2,LL_DMA_STREAM_0);
  
  /*## Configuration of ADC1 ##################################################*/
  /* Enable ADC clock (core clock) */
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_ADC1);
  /* Note: Call of the functions below are commented because they are       */
  /*       useless in this example:                                         */
  /*       setting corresponding to default configuration from reset state. */
    
  /* Set ADC clock (conversion clock) common to several ADC instances */
  LL_ADC_SetCommonClock(__LL_ADC_COMMON_INSTANCE(ADC1), LL_ADC_CLOCK_SYNC_PCLK_DIV2);
  /*## Configuration of ADC hierarchical scope: multimode ####################*/
  /* Set ADC measurement path to internal channels */
  LL_ADC_SetCommonPathInternalCh(__LL_ADC_COMMON_INSTANCE(ADC1), LL_ADC_PATH_INTERNAL_TEMPSENSOR);  
  /*## Configuration of ADC hierarchical scope: ADC instance #################*/
  /* Set ADC data resolution */
  LL_ADC_SetResolution(ADC1, LL_ADC_RESOLUTION_12B);
  /* Set ADC conversion data alignment */
  LL_ADC_SetResolution(ADC1, LL_ADC_DATA_ALIGN_RIGHT);
  /* Set Set ADC sequencers scan mode, for all ADC groups                   */
  /* (group regular, group injected).                                       */
  LL_ADC_SetSequencersScanMode(ADC1, LL_ADC_SEQ_SCAN_DISABLE);
  // Set ADC group regular trigger source
  LL_ADC_REG_SetTriggerSource(ADC1, LL_ADC_REG_TRIG_SOFTWARE);
  // Set ADC group regular continuous mode
  LL_ADC_REG_SetContinuousMode(ADC1, LL_ADC_REG_CONV_CONTINUOUS);
  // Set ADC group regular conversion data transfer
  LL_ADC_REG_SetDMATransfer(ADC1, LL_ADC_REG_DMA_TRANSFER_UNLIMITED);
  // Set ADC group regular sequencer length and scan direction
  LL_ADC_REG_SetSequencerLength(ADC1, LL_ADC_REG_SEQ_SCAN_DISABLE);
  // Set ADC group regular sequence: channel on the selected sequence rank.
  LL_ADC_REG_SetSequencerRanks(ADC1, LL_ADC_REG_RANK_1, LL_ADC_CHANNEL_TEMPSENSOR);
  /*## Configuration of ADC hierarchical scope: channels #####################*/
  /* Set ADC channels sampling time */
  /* Note: Considering interruption occurring after each ADC group          */
  /*       regular sequence conversions                                     */
  /*       (IT from DMA transfer complete),                                 */
  /*       select sampling time and ADC clock with sufficient               */
  /*       duration to not create an overhead situation in IRQHandler.      */

  /* Note: Set long sampling time due to internal channels (VrefInt,        */
  /*       temperature sensor) constraints.                                 */
  /*       Refer to description of function                                 */
  /*       "LL_ADC_SetChannelSamplingTime()".                               */
  LL_ADC_SetChannelSamplingTime(ADC1, LL_ADC_CHANNEL_TEMPSENSOR, LL_ADC_SAMPLINGTIME_480CYCLES);
  // Enable the ADC1 instance.
  LL_ADC_Enable(ADC1);
  LL_ADC_REG_StartConversionSWStart(ADC1);
 }





/**
  * @brief  ADC2 + DMA2_Stream3: оцифровка видеосигнала фотолинейки TSL1401CL.
  *
  * Вход: PA2 = ADC2_IN2 (аналоговый выход AO линейки).
  * Триггер: LL_ADC_REG_TRIG_EXT_EXTI_LINE11 по СПАДУ - линия EXTI11 заведена на
  * PB11, куда подан тактовый сигнал линейки T-CLK. Каждый такт линейки = ровно
  * одно преобразование, джиттер определяется только аппаратурой.
  * Время выборки всего 3 такта АЦП - источник низкоомный, а темп высокий.
  * DMA: кольцевой режим + DOUBLE BUFFER (ADC_VAL / ADC_VAL2), 132 полуслова на
  * кадр, высший приоритет потока, прерывание по Transfer Complete с приоритетом
  * NVIC 0 (самый высокий) - обработчик должен успеть выдать SI до следующего кадра.
  * @param None
  * @retval None
  */
static void MX_ADC2_Init(void)
{
  /* (1) Enable the clock of DMA2 */
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_DMA2);

  /* (2) Configure the DMA functionnal parameters */
  LL_DMA_EnableDoubleBufferMode(DMA2, LL_DMA_STREAM_3);
  LL_DMA_SetMemory1Address(DMA2, LL_DMA_STREAM_3, (uint32_t)&ADC_VAL2[0]);
  LL_DMA_SetCurrentTargetMem(DMA2, LL_DMA_STREAM_3, LL_DMA_CURRENTTARGETMEM0);
  LL_DMA_SetChannelSelection(DMA2, LL_DMA_STREAM_3, LL_DMA_CHANNEL_1);
  LL_DMA_SetDataTransferDirection(DMA2, LL_DMA_STREAM_3, LL_DMA_DIRECTION_PERIPH_TO_MEMORY);
  LL_DMA_SetStreamPriorityLevel(DMA2, LL_DMA_STREAM_3, LL_DMA_PRIORITY_VERYHIGH);
  LL_DMA_SetMode(DMA2, LL_DMA_STREAM_3, LL_DMA_MODE_CIRCULAR);
  LL_DMA_SetPeriphIncMode(DMA2, LL_DMA_STREAM_3, LL_DMA_PERIPH_NOINCREMENT);
  LL_DMA_SetMemoryIncMode(DMA2, LL_DMA_STREAM_3, LL_DMA_MEMORY_INCREMENT);
  LL_DMA_SetPeriphSize(DMA2, LL_DMA_STREAM_3, LL_DMA_PDATAALIGN_HALFWORD);
  LL_DMA_SetMemorySize(DMA2, LL_DMA_STREAM_3, LL_DMA_PDATAALIGN_HALFWORD);
  LL_DMA_SetDataLength(DMA2, LL_DMA_STREAM_3, OPTICAL_LINE_CLOCKS);
  LL_DMA_SetMemoryAddress(DMA2, LL_DMA_STREAM_3, (uint32_t)&ADC_VAL[0]);
  LL_DMA_SetPeriphAddress(DMA2, LL_DMA_STREAM_3, (uint32_t) &ADC2->DR);
  LL_DMA_DisableFifoMode(DMA2, LL_DMA_STREAM_3);
  LL_DMA_SetMemoryBurstxfer(DMA2, LL_DMA_STREAM_3, LL_DMA_MBURST_SINGLE);
  LL_DMA_SetPeriphBurstxfer(DMA2, LL_DMA_STREAM_3, LL_DMA_PBURST_SINGLE);

  /* (3) Configure NVIC for DMA transfer complete/error interrupts */
  LL_DMA_EnableIT_TC(DMA2, LL_DMA_STREAM_3);
  NVIC_SetPriority(DMA2_Stream3_IRQn, 0);
  NVIC_EnableIRQ(DMA2_Stream3_IRQn);

  /* Start the DMA transfer */
  LL_DMA_EnableStream(DMA2, LL_DMA_STREAM_3);
 

  LL_ADC_InitTypeDef ADC_InitStruct = {0};
  LL_ADC_REG_InitTypeDef ADC_REG_InitStruct = {0};
  LL_ADC_CommonInitTypeDef ADC_CommonInitStruct = {0};

  LL_GPIO_InitTypeDef GPIO_InitStruct = {0};

  /* Peripheral clock enable */
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_ADC2);
  
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOA);
  /**ADC2 GPIO Configuration  
  PA2   ------> ADC2_IN2 
  */
  GPIO_InitStruct.Pin = LL_GPIO_PIN_2;
  GPIO_InitStruct.Mode = LL_GPIO_MODE_ANALOG;
  GPIO_InitStruct.Pull = LL_GPIO_PULL_NO;
  LL_GPIO_Init(GPIOA, &GPIO_InitStruct);

  // Common config 
  ADC_InitStruct.Resolution = LL_ADC_RESOLUTION_12B;
  ADC_InitStruct.DataAlignment = LL_ADC_DATA_ALIGN_RIGHT;
  ADC_InitStruct.SequencersScanMode = LL_ADC_SEQ_SCAN_DISABLE;
  LL_ADC_Init(ADC2, &ADC_InitStruct);
  ADC_REG_InitStruct.TriggerSource = LL_ADC_REG_TRIG_EXT_EXTI_LINE11;
  ADC_REG_InitStruct.SequencerLength = LL_ADC_REG_SEQ_SCAN_DISABLE;
  ADC_REG_InitStruct.SequencerDiscont = LL_ADC_REG_SEQ_DISCONT_DISABLE;
  ADC_REG_InitStruct.ContinuousMode = LL_ADC_REG_CONV_SINGLE;
  ADC_REG_InitStruct.DMATransfer = LL_ADC_REG_DMA_TRANSFER_UNLIMITED;
  LL_ADC_REG_Init(ADC2, &ADC_REG_InitStruct);
  LL_ADC_REG_SetFlagEndOfConversion(ADC2, LL_ADC_REG_FLAG_EOC_UNITARY_CONV);
  LL_ADC_DisableIT_EOCS(ADC2);
  ADC_CommonInitStruct.CommonClock = LL_ADC_CLOCK_SYNC_PCLK_DIV2;
  ADC_CommonInitStruct.Multimode = LL_ADC_MULTI_INDEPENDENT;
  LL_ADC_CommonInit(__LL_ADC_COMMON_INSTANCE(ADC2), &ADC_CommonInitStruct);
  LL_ADC_REG_StartConversionExtTrig(ADC2, LL_ADC_REG_TRIG_EXT_FALLING);

  // Configure Regular Channel 
  LL_ADC_REG_SetSequencerRanks(ADC2, LL_ADC_REG_RANK_1, LL_ADC_CHANNEL_2);
  LL_ADC_SetChannelSamplingTime(ADC2, LL_ADC_CHANNEL_2, LL_ADC_SAMPLINGTIME_3CYCLES);


  LL_ADC_Enable(ADC2);
}






/**
  * @brief  TIM3 CH1 (PC6): генератор тактового сигнала T-CLK для фотолинейки.
  *
  * Period = 32, предделитель 0, тактирование таймеров APB1 = 108 МГц:
  *   частота обновления = 108 МГц / 33 = 3.27 МГц,
  *   режим OCMODE_TOGGLE переключает вывод раз за период =>
  *   T-CLK = 1.64 МГц (предел TSL1401CL - 8 МГц).
  * Считывание кадра (132 такта T-CLK) занимает 80.7 мкс; вместе с паузой tqt = 20 мкс
  * и перезапуском в DMA2_Stream3_IRQHandler период кадра ~103 мкс (~9.7 тыс. кадров/с).
  * Тот же сигнал заведён на PB11 и служит триггером ADC2, а в обработчике кадра
  * состояние PC6 опрашивается напрямую для привязки импульса SI к фронту такта.
  * @param None
  * @retval None
  */

static void init_hardware_si(void)
{
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_TIM4);
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_TIM8);

  TIM4->PSC = 0;
  TIM4->ARR = 2U * OPTICAL_LINE_CLOCKS - 1U;
  TIM4->EGR = TIM_EGR_UG;
  TIM4->CNT = TIM4->ARR - 3U; /* Even phase: first start four TIM3 updates after clock start. */
  LL_TIM_SetTriggerInput(TIM4, LL_TIM_TS_ITR2);
  LL_TIM_SetClockSource(TIM4, LL_TIM_CLOCKSOURCE_EXT_MODE1);
  LL_TIM_SetTriggerOutput(TIM4, LL_TIM_TRGO_UPDATE);

  TIM8->PSC = 0;
  TIM8->ARR = 95;
  TIM8->CCR2 = 24; /* At 216 MHz: nominal 111 ns delay, 333 ns high. */
  TIM8->EGR = TIM_EGR_UG;
  LL_TIM_OC_SetMode(TIM8, LL_TIM_CHANNEL_CH2, LL_TIM_OCMODE_PWM2);
  LL_TIM_SetOnePulseMode(TIM8, LL_TIM_ONEPULSEMODE_SINGLE);
  LL_TIM_SetTriggerInput(TIM8, LL_TIM_TS_ITR2);
  LL_TIM_SetSlaveMode(TIM8, LL_TIM_SLAVEMODE_TRIGGER);
  LL_TIM_CC_EnableChannel(TIM8, LL_TIM_CHANNEL_CH2);
  LL_TIM_EnableAllOutputs(TIM8);
  LL_GPIO_SetAFPin_0_7(GPIOC, LL_GPIO_PIN_7, LL_GPIO_AF_3);
  LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_7, LL_GPIO_MODE_ALTERNATE);
  LL_TIM_EnableCounter(TIM4);
}

static void MX_TIM3_Init(void)
{


  TIM_ClockConfigTypeDef sClockSourceConfig = {0};
  TIM_SlaveConfigTypeDef sSlaveConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};
  TIM_OC_InitTypeDef sConfigOC = {0};

  htim3.Instance = TIM3;
  htim3.Init.Prescaler = 0;
  htim3.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim3.Init.Period = 32;
  htim3.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim3.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;

  HAL_TIM_Base_Init(&htim3);

  sClockSourceConfig.ClockSource = TIM_CLOCKSOURCE_INTERNAL;
  HAL_TIM_ConfigClockSource(&htim3, &sClockSourceConfig);


  HAL_TIM_OC_Init(&htim3);


  sSlaveConfig.SlaveMode = TIM_SLAVEMODE_DISABLE;
  sSlaveConfig.InputTrigger = TIM_TS_ITR0;

  HAL_TIM_SlaveConfigSynchro(&htim3, &sSlaveConfig);

  sMasterConfig.MasterOutputTrigger = TIM_TRGO_UPDATE;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;

  HAL_TIMEx_MasterConfigSynchronization(&htim3, &sMasterConfig);

  sConfigOC.OCMode = TIM_OCMODE_TOGGLE;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;

  HAL_TIM_OC_ConfigChannel(&htim3, &sConfigOC, TIM_CHANNEL_1);



  GPIO_InitTypeDef GPIO_InitStruct = {0};
  
  __HAL_RCC_GPIOC_CLK_ENABLE();
  //TIM3 GPIO Configuration    
  //PC6     ------> TIM3_CH1 
  GPIO_InitStruct.Pin = GPIO_PIN_6;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF2_TIM3;
  HAL_GPIO_Init(GPIOC, &GPIO_InitStruct);


  init_hardware_si();
  LL_TIM_CC_EnableChannel(TIM3, LL_TIM_CHANNEL_CH1);
  LL_TIM_EnableCounter(TIM3);



}






/**
  * @brief  TIM4: одновибратор для задержки и длительности вспышки подсветки (PA15).
  *
  * Вычитающий счёт, предделитель 0 (1 тик = 1/108 мкс = 9.26 нс), автоперезагрузка
  * 0xFFFF. Счётчик заряжается нужным числом тиков и по достижении нуля выдаёт
  * прерывание UPDATE -> TIM4_IRQHandler. Приоритет NVIC 1 - ниже кадра линейки.
  * Этот же таймер используется для блокирующей выдержки tqt (DelayTim4Ticks).
  * @param None
  * @retval None
  */
static void MX_TIM6_Init(void)
{
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_TIM6);

  LL_TIM_DisableCounter(TIM6);
  LL_TIM_SetPrescaler(TIM6, 0);
  LL_TIM_SetAutoReload(TIM6, 0xFFFF);
  LL_TIM_SetCounter(TIM6, 0);
  LL_TIM_ClearFlag_UPDATE(TIM6);
  LL_TIM_EnableIT_UPDATE(TIM6);

  NVIC_SetPriority(TIM6_DAC_IRQn, 1);
  NVIC_EnableIRQ(TIM6_DAC_IRQn);
}
/**
  * @brief  DAC (ЦАП) канал 1 -> PA4: аналоговая уставка тока лазера/подсветки.
  *
  * Инициализируется нулём и в текущей версии прошивки НЕ перестраивается:
  * регулировка экспозиции делается шириной импульса подсветки (см. dac_ctrl).
  * Переменная lasdac читается из EEPROM, но в управление не заведена.
  * @param None
  * @retval None
  */
static void MX_DAC_Init(void)
{

  DAC_ChannelConfTypeDef sConfig = {0};

  /** DAC Initialization 
  */
  hdac.Instance = DAC;
  if (HAL_DAC_Init(&hdac) != HAL_OK)
  {
    Error_Handler();
  }
  /** DAC channel OUT1 config 
  */
  sConfig.DAC_Trigger = DAC_TRIGGER_NONE;
  sConfig.DAC_OutputBuffer = DAC_OUTPUTBUFFER_ENABLE;
  if (HAL_DAC_ConfigChannel(&hdac, &sConfig, DAC_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }

  HAL_DAC_Start(&hdac,DAC_CHANNEL_1);

  HAL_DAC_SetValue(&hdac,DAC_CHANNEL_1,DAC_ALIGN_12B_R,0);

}










/**
  * @brief  I2C3: шина к микросхеме EEPROM с калибровками.
  *
  * I2C (Inter-Integrated Circuit) - двухпроводная шина (SCL - такт, SDA - данные)
  * с адресацией устройств. Здесь STM32 - мастер, EEPROM - ведомый.
  * I2C_TIMING = 0x00A01E5D - предрассчитанные в STM32CubeMX тайминги для Fast Mode
  * 400 кГц при I2CCLK = 216 МГц; дополнительно включается Fast Mode Plus (до 1 МГц).
  * Запись калибровок идёт в НЕБЛОКИРУЮЩЕМ режиме (HAL_I2C_Mem_Write_IT), чтобы не
  * сорвать реальное время кадра; о завершении сообщает HAL_I2C_MemTxCpltCallback.
  * Вывод PA9 - сигнал WP (Write Protect) микросхемы: аппаратная защита от случайной
  * записи, снимается только на время сохранения и сразу возвращается.
  * @param None
  * @retval None
  */
static void MX_I2C3_Init(void)
{

  //##-1- Configure the I2C3 peripheral ######################################
  I2c3Handle.Instance             = I2C3;
  I2c3Handle.Init.Timing          = I2C_TIMING;
  I2c3Handle.Init.OwnAddress1     = 0x00;
  I2c3Handle.Init.AddressingMode  = I2C_ADDRESSINGMODE_7BIT;
  I2c3Handle.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
  I2c3Handle.Init.OwnAddress2     = 0x00;
  I2c3Handle.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
  I2c3Handle.Init.NoStretchMode   = I2C_NOSTRETCH_DISABLE;
  i2c3_err=HAL_I2C_Init(&I2c3Handle);
  // Enable Fast Mode Plus FM+ on I2C3
  HAL_I2CEx_EnableFastModePlus(I2C_FASTMODEPLUS_I2C3);

}













/**
  * @brief  Настройка выводов общего назначения (GPIO) и внешнего прерывания EXTI.
  *
  * GPIO - General Purpose Input/Output. Карта используемых ног:
  *   PB11 - вход, EXTI line 11 по спаду: аппаратный триггер запуска ADC2
  *          (сюда заведён тактовый сигнал фотолинейки T-CLK);
  *   PC7  - выход T-SI: импульс начала кадра фотолинейки;
  *   PA15 - выход "подсветка": импульс светодиода, длительность = экспозиция;
  *   PB8  - вход "конфигурация": перемычка, задающая номер/ориентацию головки
  *          (читается в init_vars -> config_state);
  *   PA9  - выход WP (Write Protect) микросхемы EEPROM, по умолчанию 1 (защита
  *          включена), сбрасывается только на время записи калибровок.
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  LL_EXTI_InitTypeDef EXTI_InitStruct = {0};

  // GPIO Ports Clock Enable
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOH);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOA);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOB);
  LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_GPIOC);


  //PORTB11 - EXTI
  LL_SYSCFG_SetEXTISource(LL_SYSCFG_EXTI_PORTB, LL_SYSCFG_EXTI_LINE11);
  EXTI_InitStruct.Line_0_31 = LL_EXTI_LINE_11;
  EXTI_InitStruct.LineCommand = ENABLE;
  EXTI_InitStruct.Mode = LL_EXTI_MODE_IT;
  EXTI_InitStruct.Trigger = LL_EXTI_TRIGGER_FALLING;
  LL_EXTI_Init(&EXTI_InitStruct);
  LL_GPIO_SetPinPull(GPIOB, LL_GPIO_PIN_11, LL_GPIO_PULL_NO);
  LL_GPIO_SetPinMode(GPIOB, LL_GPIO_PIN_11, LL_GPIO_MODE_INPUT);


  //PORTC7 - T-SI
  LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_7, LL_GPIO_MODE_OUTPUT);
  LL_GPIO_SetPinOutputType(GPIOC, LL_GPIO_PIN_7, LL_GPIO_OUTPUT_PUSHPULL);
  LL_GPIO_SetPinSpeed(GPIOC, LL_GPIO_PIN_7, LL_GPIO_SPEED_FREQ_VERY_HIGH);
  LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_7, LL_GPIO_PULL_NO);
  LL_GPIO_ResetOutputPin(GPIOC, LL_GPIO_PIN_7);

  //PORTA15 - TSL1401CL backlight enable
  LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_15, LL_GPIO_MODE_OUTPUT);
  LL_GPIO_SetPinOutputType(GPIOA, LL_GPIO_PIN_15, LL_GPIO_OUTPUT_PUSHPULL);
  LL_GPIO_SetPinSpeed(GPIOA, LL_GPIO_PIN_15, LL_GPIO_SPEED_FREQ_VERY_HIGH);
  LL_GPIO_SetPinPull(GPIOA, LL_GPIO_PIN_15, LL_GPIO_PULL_NO);
  LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_15);

  //PORTB8 - config
  LL_GPIO_SetPinMode(GPIOB, LL_GPIO_PIN_8, LL_GPIO_MODE_INPUT);
  LL_GPIO_SetPinPull(GPIOB, LL_GPIO_PIN_8, LL_GPIO_PULL_NO);



  //PORTA9 - EEPROM WP
  LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_9, LL_GPIO_MODE_OUTPUT);
  LL_GPIO_SetPinOutputType(GPIOA, LL_GPIO_PIN_9, LL_GPIO_OUTPUT_PUSHPULL);
  LL_GPIO_SetPinSpeed(GPIOA, LL_GPIO_PIN_9, LL_GPIO_SPEED_FREQ_VERY_HIGH);
  LL_GPIO_SetPinPull(GPIOA, LL_GPIO_PIN_9, LL_GPIO_PULL_NO);
  LL_GPIO_SetOutputPin(GPIOA, LL_GPIO_PIN_9);


}






/**
  * @brief  СЕРДЦЕ СИСТЕМЫ: обработчик завершения кадра фотолинейки.
  *
  * Вызывается, когда DMA закончил перекладывать 132 отсчёта АЦП. Делает:
  *   1) счётчик тактов DWT здесь НЕ сбрасывается: он идёт непрерывно и даёт
  *      единую шкалу времени (метка экспозиции кадра, метки байтов USART1).
  *      modbus_poll_rx_cyccnt() трижды за обработчик опрашивает флаг RXNE и
  *      запоминает момент прихода байта, попавшего на запрещённые прерывания;
  *   2) __disable_irq() - дальше идёт критичная по времени последовательность
  *      формирования кадра, прерывать её нельзя;
  *   3) инвалидирует кэш данных для ADC_VAL/ADC_VAL2 - DMA писал в ОЗУ напрямую,
  *      и без инвалидации ядро Cortex-M7 прочитало бы устаревшие данные из D-Cache;
  *   4) по опросу PC6 (выход T-CLK) ловит нужный фронт такта, останавливает TIM3,
  *      выдерживает паузу tqt = 20 мкс (требование даташита TSL1401CL),
  *      поднимает SI (PC7), запускает одновибратор подсветки, снова пускает TIM3
  *      и снимает SI через один такт - это и есть штатный старт нового кадра;
  *   5) выбирает тот буфер двойной буферизации, который СЕЙЧАС не заполняется,
  *      и копирует из него 128 пикселей (256 байт) в buf_x0, пропустив 2 служебных
  *      отсчёта; выставляет adc_rdy = 1 - сигнал для while(1) в main().
  *      Если предыдущий кадр ещё не обработан (adc_rdy == 1), новый просто
  *      отбрасывается - система не копит задержку.
  */
void DMA2_Stream3_IRQHandler(void)
{
  if (LL_DMA_IsActiveFlag_TC3(DMA2) == 1) {
    LL_DMA_ClearFlag_TC3(DMA2);
    modbus_poll_rx_cyccnt();

    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    const uint32_t si_cyccnt = KIN1_GetCycleCounter();
    Backlight_StartFromSI();

    const uint32_t new_exp_cyccnt =
        si_cyccnt +
        (uint32_t)backlight_delay_ticks * 2U +
        (uint32_t)backlight_width_ticks;
    const uint32_t frame_exp_cyccnt = exp_cyccnt_pipe[0];
    exp_cyccnt_pipe[0] = exp_cyccnt_pipe[1];
    exp_cyccnt_pipe[1] = new_exp_cyccnt;

    if (LL_DMA_GetCurrentTargetMem(DMA2, LL_DMA_STREAM_3) == LL_DMA_CURRENTTARGETMEM1) {
      adc_addr = &ADC_VAL[0];
    } else {
      adc_addr = &ADC_VAL2[0];
    }
#if TAOS_USE_DCACHE
    SCB_InvalidateDCache_by_Addr((uint32_t *)adc_addr, (int32_t)sizeof(ADC_VAL));
#endif
    ++adc_frame_sequence;
    if (adc_rdy == 0U) {
      memcpy(&buf_x0[0], &adc_addr[2], 256);
      buf_x0_exp_cyccnt = frame_exp_cyccnt;
      adc_buffer_sequence = adc_frame_sequence;
      adc_busy_at_copy = adc_busy_count;
      adc_rdy = 1U;
    } else {
      ++adc_busy_count;
      ++adc_dropped_frames;
    }
    __set_PRIMASK(primask);
  }
}







/**
  * @brief  Автомат одновибратора подсветки (вывод PA15).
  *
  * Состояние DELAY: истекла пауза от SI -> включить светодиод и перезапустить
  * TIM4 на backlight_width_ticks (состояние WIDTH).
  * Состояние WIDTH: истекла длительность вспышки -> выключить светодиод, IDLE.
  */
void TIM6_DAC_IRQHandler(void)
{
  if (LL_TIM_IsActiveFlag_UPDATE(TIM6) == 1) {
    LL_TIM_ClearFlag_UPDATE(TIM6);
    LL_TIM_DisableCounter(TIM6);

    if (backlight_timer_state == BACKLIGHT_STATE_DELAY) {
      LL_GPIO_SetOutputPin(GPIOA, LL_GPIO_PIN_15);
      backlight_timer_state = BACKLIGHT_STATE_WIDTH;
      Backlight_StartTimer(backlight_width_ticks);
    } else {
      LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_15);
      backlight_timer_state = BACKLIGHT_STATE_IDLE;
    }
  }
}
/**
  * @brief I2C MSP Initialization 
  *        This function configures the hardware resources used in this example: 
  *           - Peripheral's clock enable
  *           - Peripheral's GPIO Configuration  
  *           - DMA configuration for transmission request by peripheral 
  *           - NVIC configuration for DMA interrupt request enable
  * @param hi2c: I2C handle pointer
  * @retval None
  */
void HAL_I2C_MspInit(I2C_HandleTypeDef *hi2c)
{
  GPIO_InitTypeDef  GPIO_InitStruct;

 if (hi2c==&I2c3Handle) {

    //##-1- Enable peripherals and GPIO Clocks #################################
    // Enable GPIO TX/RX clock
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    // Enable I2C3 clock
    __HAL_RCC_I2C3_CLK_ENABLE(); 

    //##-2- Configure peripheral GPIO ##########################################  
    // I2C SDA GPIO pin configuration 
    GPIO_InitStruct.Pin       = GPIO_PIN_9;
    GPIO_InitStruct.Mode      = GPIO_MODE_AF_OD;
    GPIO_InitStruct.Pull      = GPIO_NOPULL;
    GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF4_I2C3;
    HAL_GPIO_Init(GPIOC, &GPIO_InitStruct);
    
    // I2C SCL GPIO pin configuration 
    GPIO_InitStruct.Pin       = GPIO_PIN_8;
    GPIO_InitStruct.Alternate = GPIO_AF4_I2C3;
    HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);
    
    //##-3- Configure the NVIC for I2C ########################################
    // NVIC for I2Cx
    HAL_NVIC_SetPriority(I2C3_ER_IRQn, 5, 0);
    HAL_NVIC_EnableIRQ(I2C3_ER_IRQn);
    HAL_NVIC_SetPriority(I2C3_EV_IRQn, 5, 0);
    HAL_NVIC_EnableIRQ(I2C3_EV_IRQn);


  }

}

/**
  * @brief I2C MSP De-Initialization 
  *        This function frees the hardware resources used in this example:
  *          - Disable the Peripheral's clock
  *          - Revert GPIO, DMA and NVIC configuration to their default state
  * @param hi2c: I2C handle pointer
  * @retval None
  */
void HAL_I2C_MspDeInit(I2C_HandleTypeDef *hi2c)
{

  if (hi2c==&I2c3Handle) {

    //##-1- Reset peripherals ##################################################
    __HAL_RCC_I2C3_FORCE_RESET();
    __HAL_RCC_I2C3_RELEASE_RESET();

    //##-2- Disable peripherals and GPIO Clocks #################################
    // Configure I2C SDA as alternate function
    HAL_GPIO_DeInit(GPIOC, GPIO_PIN_9);
    // Configure I2C SCL as alternate function
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_8);
  
    //##-3- Disable the NVIC for I2C ##########################################
    HAL_NVIC_DisableIRQ(I2C3_ER_IRQn);
    HAL_NVIC_DisableIRQ(I2C3_EV_IRQn);


  }


}





/**
  * @brief  Колбэк завершения фоновой записи в EEPROM.
  *
  * Вызывается из прерывания I2C, когда HAL_I2C_Mem_Write_IT закончил передачу.
  * Возвращает аппаратную защиту записи: WP (PA9) = 1, и поднимает флаг
  * i2c3_tx_wp = 1 ("запись завершена, EEPROM снова защищена").
  */
void HAL_I2C_MemTxCpltCallback(I2C_HandleTypeDef *I2cHandle)
{

  if (I2cHandle==&I2c3Handle) {
    i2c3_tx_wp=1;
    LL_GPIO_SetOutputPin(GPIOA, LL_GPIO_PIN_9);                                 //WP enable
  }


}


void HAL_I2C_MasterRxCpltCallback(I2C_HandleTypeDef *I2cHandle)
{

  if (I2cHandle==&I2c3Handle) {




  }


}



/**
  * @brief  I2C error callbacks.
  * @param  I2cHandle: I2C handle
  * @note   This example shows a simple way to report transfer error, and you can
  *         add your own implementation.
  * @retval None
  */
void HAL_I2C_ErrorCallback(I2C_HandleTypeDef *I2cHandle)
{
  /* При сбое шины I2C возвращаем аппаратную защиту записи WP (PA9 = 1);
     флаг i2c3_tx_wp остаётся 0, чтобы LIVE[0x101] не сообщил ложную готовность EEPROM. */
  if (I2cHandle == &I2c3Handle)
  {
    i2c3_err = 1U;
    LL_GPIO_SetOutputPin(GPIOA, LL_GPIO_PIN_9);
  }
}



/**
  * @brief  This function handles I2C event interrupt request.
  * @param  None
  * @retval None
  * @Note   This function is redefined in "main.h" and related to I2C data transmission
  */
void I2C3_EV_IRQHandler(void)
{
  HAL_I2C_EV_IRQHandler(&I2c3Handle);
}

/**
  * @brief  This function handles I2C error interrupt request.
  * @param  None
  * @retval None
  * @Note   This function is redefined in "main.h" and related to I2C error
  */
void I2C3_ER_IRQHandler(void)
{
  HAL_I2C_ER_IRQHandler(&I2c3Handle);
}










/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */

  /* USER CODE END Error_Handler_Debug */
}

#ifdef  USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{ 
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     tex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */

/************************ (C) COPYRIGHT STMicroelectronics *****END OF FILE****/
