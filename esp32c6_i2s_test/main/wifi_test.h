#pragma once
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

/* Implemented in main.c: lets the web page show and change the current step. */
size_t step_count(void);
size_t step_current(void);
const char *step_describe(size_t idx);

/*
 * Bring up a SoftAP and an HTTP server for measuring Wi-Fi while the
 * transmitter runs. Requested step changes are posted to step_q as size_t.
 */
void wifi_test_start(QueueHandle_t step_q);
