#include "power.h"

#include <float.h>
#include "bsp/m5stack_tab5.h"
#include "esp_check.h"
#include "esp_io_expander.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "power";

// Power path (schematic p5): on USB the system runs from USB_5VIN through the
// U34 ideal diode, so the pack carries no load; the pack feeds the system only
// through the SY8113 buck. The IP2326 boost charger takes USB_5VIN via D17
// and charges SYS_BAT_2S, and the INA226 shunt R39 (5 mOhm) sits between the
// pack (SYS_BAT_PRE) and SYS_BAT_2S, so it sees charge and discharge current.

// Expander 0x44 (schematic U7). The driver (esp_io_expander_pi4ioe5v6408
// 1.0.1) resets it to direction 0xFF with every output high-Z and pulled down;
// a pin drives only after esp_io_expander_set_output_mode(PUSH_PULL). Until
// 2026-12-07 this code set only direction and level, so CHG_EN stayed low
// (R59 and the pull-down) and the IP2326 never charged, on any build.
//  P5 nCHG_QC_EN: gate of Q1, which switches R68 across R66 on the IP2326 NTC
//     pin (20 uA source). Low = 49.9k = 1.0 V = "normal" band, full rate;
//     high/floating (R69 pull-up) = 24.95k = 0.5 V = "hot", half rate. There
//     is no thermistor. The factory firmware drives it low at boot.
//  P6 CHG_STAT: IP2326 LED pin through R37 5.1k (input).
//  P7 CHG_EN: IP2326 EN, 10k pull-down (R59). High = charging allowed.
// IP2326 (datasheet V1.6; R60 1K, R64 91K, TIME_SET and VSET open): 2S,
// 50 mA below 3.7 V, 100 mA to 6 V, then 1.0 A to 8.4 V CV; stops 30 s after
// the CV current falls under 200 mA, and with input still present restarts
// only below 8.0 V. Input loop holds VIN (after D17) at 4.25 V by cutting the
// charge current; 24 h timeout. BAT_STAT (low in trickle) and LED (on while
// charging, 0.83 Hz on a fault) are tied together into CHG_STAT.
#define PIN_nCHG_QC_EN IO_EXPANDER_PIN_NUM_5
#define PIN_CHG_EN IO_EXPANDER_PIN_NUM_7
#define CHG_STAT_BIT (1u << 6)

// Raw access to expander 0x44 registers the esp_io_expander API does not
// cover (pull config). The driver only writes these at init, so no clash.
#define IO44_ADDR 0x44
#define PI4IO_REG_DIR 0x03 // 1 = output
#define PI4IO_REG_OUT 0x05
#define PI4IO_REG_HIGHZ 0x07 // 1 = output high-Z
#define PI4IO_REG_PULL_EN 0x0B
#define PI4IO_REG_PULL_SEL 0x0D
#define PI4IO_REG_INPUT 0x0F

#define INA226_ADDR 0x41
#define INA226_REG_CONFIG 0x00
#define INA226_REG_SHUNT 0x01 // signed, 2.5 uV/LSB
#define INA226_REG_BUS 0x02   // 1.25 mV/LSB
#define INA226_REG_MFG_ID 0xFE
#define INA226_MFG_TI 0x5449
// AVG 16, VBUSCT 1.1 ms, VSHCT 1.1 ms, shunt+bus continuous.
#define INA226_CONFIG 0x4527
#define SHUNT_OHMS 0.005f

#define SAMPLE_PERIOD_MS 1000

static i2c_master_dev_handle_t s_ina;
static i2c_master_dev_handle_t s_io44_raw;

// Min/max since the last power_log(), filled by the sampler task.
static SemaphoreHandle_t s_stats_lock;
static struct {
    int n;
    float a_min, a_max, v_min;
} s_stats;
// Since boot, never reset: survives log lines lost while USB is unplugged.
static float s_boot_a_min = FLT_MAX, s_boot_a_max = -FLT_MAX;
// Latest sample and CHG_STAT level, for power_get().
static bool s_have_last;
static float s_last_v, s_last_a;
static char s_last_stat = '?';

static void stats_reset(void)
{
    s_stats.n = 0;
    s_stats.a_min = FLT_MAX;
    s_stats.a_max = -FLT_MAX;
    s_stats.v_min = FLT_MAX;
}

static esp_err_t ina_read(uint8_t reg, uint16_t *val)
{
    uint8_t buf[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_ina, &reg, 1, buf, 2, 100), TAG, "ina226 read 0x%02x", reg);
    *val = (uint16_t)buf[0] << 8 | buf[1];
    return ESP_OK;
}

static esp_err_t ina_write(uint8_t reg, uint16_t val)
{
    uint8_t buf[3] = {reg, val >> 8, val & 0xff};
    return i2c_master_transmit(s_ina, buf, sizeof(buf), 100);
}

esp_err_t power_read(float *volts, float *amps)
{
    ESP_RETURN_ON_FALSE(s_ina, ESP_ERR_INVALID_STATE, TAG, "INA226 not initialised");
    uint16_t bus, shunt;
    ESP_RETURN_ON_ERROR(ina_read(INA226_REG_BUS, &bus), TAG, "bus");
    ESP_RETURN_ON_ERROR(ina_read(INA226_REG_SHUNT, &shunt), TAG, "shunt");
    *volts = bus * 1.25e-3f;
    *amps = (int16_t)shunt * 2.5e-6f / SHUNT_OHMS;
    return ESP_OK;
}

static esp_err_t io44_read(uint8_t reg, uint8_t *v)
{
    return i2c_master_transmit_receive(s_io44_raw, &reg, 1, v, 1, 100);
}

static esp_err_t io44_write(uint8_t reg, uint8_t v)
{
    uint8_t buf[2] = {reg, v};
    return i2c_master_transmit(s_io44_raw, buf, 2, 100);
}

// 'H'/'L' if the IP2326 drives CHG_STAT, 'Z' if it only follows the pull.
static char chg_stat_probe(void)
{
    uint8_t en, sel, in_up = 0, in_down = 0;
    if (!s_io44_raw || io44_read(PI4IO_REG_PULL_EN, &en) != ESP_OK || io44_read(PI4IO_REG_PULL_SEL, &sel) != ESP_OK) {
        return '?';
    }
    io44_write(PI4IO_REG_PULL_SEL, sel | CHG_STAT_BIT);
    io44_write(PI4IO_REG_PULL_EN, en | CHG_STAT_BIT);
    vTaskDelay(pdMS_TO_TICKS(5));
    io44_read(PI4IO_REG_INPUT, &in_up);
    io44_write(PI4IO_REG_PULL_SEL, sel & ~CHG_STAT_BIT);
    vTaskDelay(pdMS_TO_TICKS(5));
    io44_read(PI4IO_REG_INPUT, &in_down);
    io44_write(PI4IO_REG_PULL_SEL, sel);
    io44_write(PI4IO_REG_PULL_EN, en);
    bool up = in_up & CHG_STAT_BIT, down = in_down & CHG_STAT_BIT;
    return up && down ? 'H' : !up && !down ? 'L' : up ? 'Z' : '?';
}

static void sampler_task(void *arg)
{
    (void)arg;
    for (;;) {
        float v, a;
        if (power_read(&v, &a) == ESP_OK) {
            xSemaphoreTake(s_stats_lock, portMAX_DELAY);
            s_stats.n++;
            s_stats.a_min = a < s_stats.a_min ? a : s_stats.a_min;
            s_stats.a_max = a > s_stats.a_max ? a : s_stats.a_max;
            s_stats.v_min = v < s_stats.v_min ? v : s_stats.v_min;
            s_boot_a_min = a < s_boot_a_min ? a : s_boot_a_min;
            s_boot_a_max = a > s_boot_a_max ? a : s_boot_a_max;
            s_last_v = v;
            s_last_a = a;
            s_have_last = true;
            xSemaphoreGive(s_stats_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
    }
}

void power_log(void)
{
    float v, a;
    if (power_read(&v, &a) != ESP_OK) {
        return;
    }
    char stat = chg_stat_probe();
    s_last_stat = stat;
    // Sign verified by unplugging USB: positive = out of the pack.
    const char *state = a < -0.02f ? "charging" : a > 0.02f ? "on battery" : "idle";
    if (s_stats_lock) {
        xSemaphoreTake(s_stats_lock, portMAX_DELAY);
        typeof(s_stats) st = s_stats;
        float bmin = s_boot_a_min, bmax = s_boot_a_max;
        stats_reset();
        xSemaphoreGive(s_stats_lock);
        if (st.n > 0) {
            ESP_LOGI(TAG,
                     "battery %.3f V (min %.3f), %+.0f mA %s (last %d s: %+.0f..%+.0f; since boot: %+.0f..%+.0f), "
                     "CHG_STAT %c",
                     v, st.v_min, a * 1e3f, state, st.n * SAMPLE_PERIOD_MS / 1000, st.a_min * 1e3f,
                     st.a_max * 1e3f, bmin * 1e3f, bmax * 1e3f, stat);
            v = st.v_min < v ? st.v_min : v;
        } else {
            ESP_LOGI(TAG, "battery %.3f V, %+.0f mA %s, CHG_STAT %c", v, a * 1e3f, state, stat);
        }
    } else { // sampler not started yet (power_init)
        ESP_LOGI(TAG, "battery %.3f V, %+.0f mA %s, CHG_STAT %c", v, a * 1e3f, state, stat);
    }
    if (v > 1.0f && v < 6.4f && a > -0.02f) { // not while charging
        ESP_LOGW(TAG, "battery below 6.4 V; pack protection trips at 6.0 V");
    }
}

bool power_get(float *volts, float *amps, char *chg_stat)
{
    if (!s_stats_lock) {
        return false;
    }
    xSemaphoreTake(s_stats_lock, portMAX_DELAY);
    bool ok = s_have_last;
    *volts = s_last_v;
    *amps = s_last_a;
    *chg_stat = s_last_stat;
    xSemaphoreGive(s_stats_lock);
    return ok;
}

static esp_err_t ina_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = INA226_ADDR,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &s_ina), TAG, "add INA226");
    uint16_t id = 0;
    esp_err_t err = ina_read(INA226_REG_MFG_ID, &id);
    if (err != ESP_OK || id != INA226_MFG_TI) {
        ESP_LOGE(TAG, "INA226 not found at 0x%02x (id 0x%04x)", INA226_ADDR, id);
        i2c_master_bus_rm_device(s_ina);
        s_ina = NULL;
        return ESP_ERR_NOT_FOUND;
    }
    ESP_RETURN_ON_ERROR(ina_write(INA226_REG_CONFIG, INA226_CONFIG), TAG, "config");
    vTaskDelay(pdMS_TO_TICKS(50)); // one averaged conversion (16 x 2.2 ms)
    return ESP_OK;
}

esp_err_t power_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t raw_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = IO44_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &raw_cfg, &s_io44_raw) != ESP_OK) {
        s_io44_raw = NULL;
        ESP_LOGW(TAG, "no raw handle for 0x44; CHG_STAT unavailable");
    }

    if (ina_init(bus) == ESP_OK) {
        ESP_LOGI(TAG, "before charger enable:");
        power_log();
    }

    esp_io_expander_handle_t io44 = bsp_io_expander1_init();
    ESP_RETURN_ON_FALSE(io44, ESP_FAIL, TAG, "expander 0x44");
    // Same order and delay as the factory HalEsp32::init(). Level first, then
    // out of high-Z, so each pin starts driving at its final level.
    ESP_RETURN_ON_ERROR(esp_io_expander_set_dir(io44, PIN_nCHG_QC_EN, IO_EXPANDER_OUTPUT), TAG, "QC dir");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_level(io44, PIN_nCHG_QC_EN, 0), TAG, "QC level");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_output_mode(io44, PIN_nCHG_QC_EN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL), TAG,
                        "QC mode");
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(esp_io_expander_set_dir(io44, PIN_CHG_EN, IO_EXPANDER_OUTPUT), TAG, "CHG dir");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_level(io44, PIN_CHG_EN, 1), TAG, "CHG level");
    ESP_RETURN_ON_ERROR(esp_io_expander_set_output_mode(io44, PIN_CHG_EN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL), TAG,
                        "CHG mode");

    // Read back what the chip holds, not the driver's cache.
    uint8_t dir = 0, out = 0, hiz = 0xff;
    const uint8_t want = PIN_nCHG_QC_EN | PIN_CHG_EN;
    if (s_io44_raw && io44_read(PI4IO_REG_DIR, &dir) == ESP_OK && io44_read(PI4IO_REG_OUT, &out) == ESP_OK &&
        io44_read(PI4IO_REG_HIGHZ, &hiz) == ESP_OK) {
        bool ok = (dir & want) == want && !(hiz & want) && (out & want) == PIN_CHG_EN;
        ESP_LOG_LEVEL(ok ? ESP_LOG_INFO : ESP_LOG_ERROR, TAG,
                      "charger %s (0x44 dir 0x%02x out 0x%02x high-Z 0x%02x)", ok ? "enabled" : "NOT enabled", dir, out,
                      hiz);
    } else {
        ESP_LOGW(TAG, "charger enable sent; 0x44 read-back failed");
    }

    if (s_ina) {
        s_stats_lock = xSemaphoreCreateMutex();
        stats_reset();
        xTaskCreate(sampler_task, "power", 3072, NULL, 2, NULL);
    }
    return ESP_OK;
}
