/**
 * @file stub_store.c
 * @brief 主机测试用的存储层替身：只记账，不碰 flash。
 */
#include "task_internal.h"

static int s_saved;
static int s_removed;

int stub_store_saved_count(void)
{
    return s_saved;
}

int stub_store_removed_count(void)
{
    return s_removed;
}

esp_err_t task_store_save(const task_t *t)
{
    (void)t;
    s_saved++;
    return ESP_OK;
}

esp_err_t task_store_remove(uint32_t id)
{
    (void)id;
    s_removed++;
    return ESP_OK;
}

esp_err_t task_store_load(task_t *out, int max, int *out_count)
{
    (void)out;
    (void)max;
    *out_count = 0;
    return ESP_OK;
}
