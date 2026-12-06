#include "devname.h"

#include <ctype.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "devname";

#define NVS_NS "device"
#define NVS_KEY "name"

static char s_active[DEVNAME_MAX + 1]; // fixed after devname_load()
static char s_saved[DEVNAME_MAX + 1];
static SemaphoreHandle_t s_lock;

bool devname_valid(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    if (n < 1 || n > DEVNAME_MAX || name[0] == '-' || name[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isalnum((unsigned char)name[i]) && name[i] != '-') {
            return false;
        }
    }
    return true;
}

void devname_load(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    char buf[DEVNAME_MAX + 1] = "";
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(buf);
        if (nvs_get_str(h, NVS_KEY, buf, &len) != ESP_OK) {
            buf[0] = '\0';
        }
        nvs_close(h);
    }
    if (!devname_valid(buf)) {
        strlcpy(buf, devname_valid(CONFIG_APP_DEVICE_NAME) ? CONFIG_APP_DEVICE_NAME : "M5STACK-TAB5", sizeof(buf));
    }
    strlcpy(s_active, buf, sizeof(s_active));
    strlcpy(s_saved, buf, sizeof(s_saved));
    ESP_LOGI(TAG, "device name \"%s\"", s_active);
}

const char *devname_active(void)
{
    return s_active;
}

void devname_get_saved(char *out, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out, s_saved, len);
    xSemaphoreGive(s_lock);
}

esp_err_t devname_save(const char *name)
{
    if (!devname_valid(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY, name);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_saved, name, sizeof(s_saved));
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "saved \"%s\" (applies after restart)", name);
    } else {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
    }
    return err;
}
