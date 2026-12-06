#include "lan_probe.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "lwip/sockets.h"

static const char *TAG = "isolation";

#define PROBE_TIMEOUT_MS 2000

typedef enum { PROBE_BLOCKED, PROBE_OPEN, PROBE_REFUSED, PROBE_ERROR } probe_result_t;

static probe_result_t probe(const char *ip, int port)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        return PROBE_ERROR;
    }
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) {
        return PROBE_ERROR;
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);

    probe_result_t res = PROBE_BLOCKED;
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        res = PROBE_OPEN;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        struct timeval tv = {.tv_sec = PROBE_TIMEOUT_MS / 1000, .tv_usec = (PROBE_TIMEOUT_MS % 1000) * 1000};
        if (select(s + 1, NULL, &wfds, NULL, &tv) > 0) {
            int soerr = 0;
            socklen_t len = sizeof(soerr);
            getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &len);
            if (soerr == 0) {
                res = PROBE_OPEN;
            } else if (soerr == ECONNREFUSED || soerr == ECONNRESET) {
                res = PROBE_REFUSED; // a RST came back: the host is reachable
            }
            // EHOSTUNREACH / ETIMEDOUT etc. stay BLOCKED
        }
    } else if (errno == ECONNREFUSED) {
        res = PROBE_REFUSED;
    }
    close(s);
    return res;
}

bool lan_probe_run(const char *targets, int *blocked, int *total)
{
    int n_blocked = 0;
    char *list = strdup(targets);
    if (!list) {
        return false;
    }
    bool isolated = true;
    int n = 0;
    char *save = NULL;
    for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *colon = strchr(tok, ':');
        if (!colon) {
            ESP_LOGW(TAG, "skipping malformed target \"%s\"", tok);
            continue;
        }
        *colon = '\0';
        int port = atoi(colon + 1);
        n++;
        switch (probe(tok, port)) {
        case PROBE_BLOCKED:
            ESP_LOGI(TAG, "PASS  %s:%d blocked", tok, port);
            n_blocked++;
            break;
        case PROBE_OPEN:
            ESP_LOGE(TAG, "FAIL  %s:%d reachable (port open)", tok, port);
            isolated = false;
            break;
        case PROBE_REFUSED:
            ESP_LOGE(TAG, "FAIL  %s:%d reachable (connection refused)", tok, port);
            isolated = false;
            break;
        case PROBE_ERROR:
            ESP_LOGW(TAG, "skipping invalid target %s:%d", tok, port);
            n--;
            break;
        }
    }
    free(list);
    if (blocked) {
        *blocked = n_blocked;
    }
    if (total) {
        *total = n;
    }
    if (n == 0) {
        ESP_LOGW(TAG, "no probe targets configured");
        return false;
    }
    if (isolated) {
        ESP_LOGI(TAG, "guest network isolation OK (%d/%d LAN targets blocked)", n, n);
    } else {
        ESP_LOGE(TAG, "guest network is NOT isolated from the private LAN");
    }
    return isolated;
}
