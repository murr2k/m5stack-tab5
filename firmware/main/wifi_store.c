#include "wifi_store.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "wifi_store";

#define NVS_NS "wifi_nets"
#define NVS_KEY "list"

static wifi_cred_t s_list[WIFI_STORE_MAX];
static int s_count;
static SemaphoreHandle_t s_lock;

static esp_err_t save_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = s_count ? nvs_set_blob(h, NVS_KEY, s_list, s_count * sizeof(wifi_cred_t)) : nvs_erase_key(h, NVS_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
    }
    return err;
}

static int index_of_locked(const char *ssid)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_list[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

esp_err_t wifi_store_load(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t len = sizeof(s_list);
        err = nvs_get_blob(h, NVS_KEY, s_list, &len);
        if (err == ESP_OK && len % sizeof(wifi_cred_t) == 0) {
            s_count = len / sizeof(wifi_cred_t);
        }
        nvs_close(h);
    }
    for (int i = 0; i < s_count; i++) { // defensive: NUL-terminate
        s_list[i].ssid[sizeof(s_list[i].ssid) - 1] = '\0';
        s_list[i].pass[sizeof(s_list[i].pass) - 1] = '\0';
    }
    ESP_LOGI(TAG, "%d saved network(s)", s_count);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int wifi_store_count(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

bool wifi_store_get(int i, wifi_cred_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = i >= 0 && i < s_count;
    if (ok) {
        *out = s_list[i];
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool wifi_store_find(const char *ssid, wifi_cred_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i = index_of_locked(ssid);
    if (i >= 0 && out) {
        *out = s_list[i];
    }
    xSemaphoreGive(s_lock);
    return i >= 0;
}

esp_err_t wifi_store_put(const char *ssid, const char *pass)
{
    wifi_cred_t c = {0};
    strlcpy(c.ssid, ssid, sizeof(c.ssid));
    strlcpy(c.pass, pass ? pass : "", sizeof(c.pass));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i = index_of_locked(ssid);
    if (i == 0 && strcmp(s_list[0].pass, c.pass) == 0) {
        xSemaphoreGive(s_lock);
        return ESP_OK; // already first and unchanged: skip the flash write
    }
    if (i < 0) {
        i = s_count < WIFI_STORE_MAX ? s_count++ : WIFI_STORE_MAX - 1; // full: drop the oldest
    }
    memmove(&s_list[1], &s_list[0], i * sizeof(wifi_cred_t));
    s_list[0] = c;
    esp_err_t err = save_locked();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t wifi_store_forget(const char *ssid)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i = index_of_locked(ssid);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (i >= 0) {
        memmove(&s_list[i], &s_list[i + 1], (s_count - i - 1) * sizeof(wifi_cred_t));
        s_count--;
        err = save_locked();
        ESP_LOGI(TAG, "forgot \"%s\"", ssid);
    }
    xSemaphoreGive(s_lock);
    return err;
}
