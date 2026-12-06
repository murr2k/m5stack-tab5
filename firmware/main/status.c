#include "status.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static app_status_t s_status;
static SemaphoreHandle_t s_lock;

void status_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        memset(&s_status, 0, sizeof(s_status));
    }
}

app_status_t *status_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    return &s_status;
}

void status_unlock(void)
{
    xSemaphoreGive(s_lock);
}

void status_get(app_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}
