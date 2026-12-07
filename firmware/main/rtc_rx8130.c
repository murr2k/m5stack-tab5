#include "rtc_rx8130.h"

#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "rx8130";

#define RX8130_ADDR      0x32
#define RX8130_TIMEOUT   100 // ms

// Registers (RX8130CE application manual)
#define REG_SEC          0x10 // 0x10..0x16: sec, min, hour, wday, mday, month, year
#define REG_ALARM        0x17 // 0x17..0x19 alarm, 0x1A..0x1B timer counter
#define REG_EXT          0x1C
#define REG_FLAG         0x1D
#define REG_CTRL0        0x1E
#define REG_CTRL1        0x1F

#define EXT_TE           (1 << 4) // fixed-cycle timer running
#define FLAG_UF          (1 << 5) // update, timer and alarm events
#define FLAG_TF          (1 << 4)
#define FLAG_AF          (1 << 3)
#define FLAG_VLF         (1 << 1) // oscillation stopped / supply lost: time invalid
#define CTRL0_STOP       (1 << 6) // halts the counters while the time is written
#define CTRL0_UIE        (1 << 5) // update, timer and alarm events drive nIRQ
#define CTRL0_TIE        (1 << 4)
#define CTRL0_AIE        (1 << 3)
// Backup-supply bits written by M5Stack's factory firmware so the 70 mF
// supercap charges and backs up the clock (INIEN, CHGEN).
#define CTRL1_BACKUP     ((1 << 4) | (1 << 5))

static i2c_master_dev_handle_t s_dev;

static uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, RX8130_TIMEOUT);
}

static esp_err_t wr(uint8_t reg, const uint8_t *buf, size_t len)
{
    uint8_t tmp[8];
    if (len > sizeof(tmp) - 1) {
        return ESP_ERR_INVALID_SIZE;
    }
    tmp[0] = reg;
    for (size_t i = 0; i < len; i++) {
        tmp[i + 1] = buf[i];
    }
    return i2c_master_transmit(s_dev, tmp, len + 1, RX8130_TIMEOUT);
}

static esp_err_t wr8(uint8_t reg, uint8_t v) { return wr(reg, &v, 1); }

esp_err_t rx8130_init(i2c_master_bus_handle_t bus)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = RX8130_ADDR,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &s_dev), TAG, "add device");

    uint8_t ctrl1;
    ESP_RETURN_ON_ERROR(rd(REG_CTRL1, &ctrl1, 1), TAG, "read CTRL1");
    if ((ctrl1 & CTRL1_BACKUP) != CTRL1_BACKUP) {
        ESP_RETURN_ON_ERROR(wr8(REG_CTRL1, ctrl1 | CTRL1_BACKUP), TAG, "write CTRL1");
        ESP_LOGI(TAG, "backup supply enabled (CTRL1 0x%02X -> 0x%02X)", ctrl1, ctrl1 | CTRL1_BACKUP);
    }

    // nIRQ wakes the power controller (U28) through Q11/Q12 and E_TRG, on
    // standby power. An interrupt left enabled (the factory test firmware's
    // RTC wake, kept by the backup supply) turns the Tab5 back on a few
    // seconds after every power-off. Nothing here uses them: switch them off.
    uint8_t r[9]; // 0x17..0x1F
    ESP_RETURN_ON_ERROR(rd(REG_ALARM, r, sizeof(r)), TAG, "read alarm..ctrl");
    uint8_t ext = r[REG_EXT - REG_ALARM], flag = r[REG_FLAG - REG_ALARM];
    uint8_t ctrl0 = r[REG_CTRL0 - REG_ALARM];
    ESP_LOGI(TAG, "alarm %02X %02X %02X, timer %02X%02X, ext %02X, flag %02X, ctrl0 %02X, ctrl1 %02X",
             r[0], r[1], r[2], r[4], r[3], ext, flag, ctrl0, r[8]);
    const uint8_t irq_en = CTRL0_UIE | CTRL0_TIE | CTRL0_AIE;
    const uint8_t events = FLAG_UF | FLAG_TF | FLAG_AF;
    if ((ctrl0 & irq_en) || (ext & EXT_TE)) {
        ESP_RETURN_ON_ERROR(wr8(REG_CTRL0, ctrl0 & ~irq_en), TAG, "write CTRL0");
        ESP_RETURN_ON_ERROR(wr8(REG_EXT, ext & ~EXT_TE), TAG, "write EXT");
        ESP_LOGW(TAG, "wake interrupts were on (%s%s%s%s), now off", (ctrl0 & CTRL0_UIE) ? " update" : "",
                 (ctrl0 & CTRL0_TIE) ? " timer" : "", (ctrl0 & CTRL0_AIE) ? " alarm" : "",
                 (ext & EXT_TE) ? " timer-running" : "");
    }
    if (flag & events) {
        // Event flags clear by writing 0; writing 1 leaves a flag (VLF) as is.
        ESP_RETURN_ON_ERROR(wr8(REG_FLAG, flag & ~events), TAG, "clear events");
    }
    return ESP_OK;
}

esp_err_t rx8130_get_utc(struct tm *utc, bool *valid)
{
    uint8_t r[7], flag;
    ESP_RETURN_ON_ERROR(rd(REG_FLAG, &flag, 1), TAG, "read FLAG");
    ESP_RETURN_ON_ERROR(rd(REG_SEC, r, sizeof(r)), TAG, "read time");

    *utc = (struct tm){
        .tm_sec = bcd2bin(r[0] & 0x7F),
        .tm_min = bcd2bin(r[1] & 0x7F),
        .tm_hour = bcd2bin(r[2] & 0x3F),
        .tm_mday = bcd2bin(r[4] & 0x3F),
        .tm_mon = bcd2bin(r[5] & 0x1F) - 1, // RTC month is 1..12
        .tm_year = bcd2bin(r[6]) + 100,     // RTC year is 00..99 -> 2000..2099
    };
    // Weekday register is one-hot (bit n = day n); derive it from the date instead.

    *valid = !(flag & FLAG_VLF) && utc->tm_sec < 60 && utc->tm_min < 60 && utc->tm_hour < 24 &&
             utc->tm_mday >= 1 && utc->tm_mday <= 31 && utc->tm_mon >= 0 && utc->tm_mon <= 11 &&
             utc->tm_year >= 125; // >= 2025
    if (flag & FLAG_VLF) {
        ESP_LOGW(TAG, "VLF set: clock lost its backup supply, time is invalid");
    }
    return ESP_OK;
}

esp_err_t rx8130_set_utc(const struct tm *utc)
{
    if (utc->tm_year < 100 || utc->tm_year > 199) {
        return ESP_ERR_INVALID_ARG; // RTC covers 2000..2099
    }

    uint8_t ctrl0, flag;
    ESP_RETURN_ON_ERROR(rd(REG_CTRL0, &ctrl0, 1), TAG, "read CTRL0");
    ESP_RETURN_ON_ERROR(wr8(REG_CTRL0, ctrl0 | CTRL0_STOP), TAG, "stop");

    const uint8_t r[7] = {
        bin2bcd(utc->tm_sec),
        bin2bcd(utc->tm_min),
        bin2bcd(utc->tm_hour),
        (uint8_t)(1 << (utc->tm_wday % 7)),
        bin2bcd(utc->tm_mday),
        bin2bcd(utc->tm_mon + 1),
        bin2bcd(utc->tm_year - 100),
    };
    esp_err_t err = wr(REG_SEC, r, sizeof(r));

    // Restart the counters even if the write failed.
    ESP_RETURN_ON_ERROR(wr8(REG_CTRL0, ctrl0 & ~CTRL0_STOP), TAG, "start");
    ESP_RETURN_ON_ERROR(err, TAG, "write time");

    ESP_RETURN_ON_ERROR(rd(REG_FLAG, &flag, 1), TAG, "read FLAG");
    if (flag & FLAG_VLF) {
        ESP_RETURN_ON_ERROR(wr8(REG_FLAG, flag & ~FLAG_VLF), TAG, "clear VLF");
    }
    return ESP_OK;
}
