// A mutex for one thread: the harness runs every task's code in turn.
#pragma once

#include "FreeRTOS.h"

typedef struct {
    int held;
} StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *buf)
{
    buf->held = 0;
    return buf;
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait)
{
    (void)wait;
    s->held++;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    s->held--;
    return pdTRUE;
}
