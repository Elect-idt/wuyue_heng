/**
 ******************************************************************************
 * @file    key_state.c
 * @author  Pan
 * @brief   按键状态位图：唯一一份存储 + 发布/读取接口（契约见 key_state.h）
 ******************************************************************************
 */

#include "key_state.h"
#include "FreeRTOS.h"
#include "task.h"

/* 唯一一份状态，写者只有扫描任务 */
static key_state_t s_key_state;

void key_state_publish(const key_state_t *st)
{
    /* 临界区保证多字整份一致；单字时 32 位对齐访问本身原子，进临界区只是统一路径 */
    taskENTER_CRITICAL();
    for (uint8_t w = 0; w < KEY_STATE_WORDS; w++)
    {
        s_key_state.word[w] = st->word[w];
    }
    taskEXIT_CRITICAL();
}

void key_state_read(key_state_t *out)
{
    taskENTER_CRITICAL();
    for (uint8_t w = 0; w < KEY_STATE_WORDS; w++)
    {
        out->word[w] = s_key_state.word[w];
    }
    taskEXIT_CRITICAL();
}
