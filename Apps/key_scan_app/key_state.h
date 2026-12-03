#ifndef __KEY_STATE_H_
#define __KEY_STATE_H_

/**
 ******************************************************************************
 * @file    key_state.h
 * @author  Pan
 * @brief   按键状态位图（key_scan 发布 -> 各业务方读取）
 *
 * 单发布、多读取：扫描任务是唯一写者，消抖后发布"现在哪些键按着"；
 * 灯效、将来的 USB HID、OLED 各按自己的周期读，和上一次读到的对比，
 * 得出按下沿 / 释放沿。
 *
 * 读取是整份拷出、不清除，谁读都不影响别人，也不存在"队列满了丢事件"。
 *
 * 快照存的是物理键位（键号 = chip*8+bit，见 led_effect_layout.h 坐标系约定）。
 * FN 分层、键码翻译是 HID 一侧的事，不要放进扫描任务。
 *
 * 业务方两条使用约定：
 *   1. 只关心"哪些键按着"的业务方（灯效、OLED），按自己的节拍读即可；
 *   2. 依赖按键先后顺序、按压时长的逻辑（分层、长按、组合键）只放一处，
 *      且该处的读取间隔不长于扫描周期（1ms）。读得慢会漏掉只存在一个
 *      扫描周期的中间状态，先后顺序就分不出来了。
 ******************************************************************************
 */

#include <stdbool.h>
#include <stdint.h>

/* 物理键总数：3 片 74HC165 x 8（须 >= key_scan_app.c 的 KEY_SCAN_NUM_CHIPS x 8） */
#define KEY_STATE_KEY_NUM 24u

/* 位图字数：每字 32 键，向上取整（键数变化只改上面一行） */
#define KEY_STATE_WORDS ((KEY_STATE_KEY_NUM + 31u) / 32u)

/* 按键状态快照 */
typedef struct
{
    uint32_t word[KEY_STATE_WORDS]; /* bit n = 键 n 按下（1） */
} key_state_t;

/* 读第 key 号键：true = 按下。(& 1u 已把结果钳成 0/1，无需再 != 0) */
static inline bool key_state_get(const key_state_t *st, uint8_t key)
{
    return (st->word[key / 32u] >> (key % 32u)) & 1u;
}

/* 写第 key 号键 */
static inline void key_state_set(key_state_t *st, uint8_t key, bool pressed)
{
    if (pressed)
    {
        st->word[key / 32u] |= (1UL << (key % 32u));
    }
    else
    {
        st->word[key / 32u] &= ~(1UL << (key % 32u));
    }
}

/* 两份快照是否完全相同（业务方用来跳过"没变化"的一轮） */
static inline bool key_state_is_equal(const key_state_t *a, const key_state_t *b)
{
    for (uint8_t w = 0; w < KEY_STATE_WORDS; w++)
    {
        if (a->word[w] != b->word[w])
        {
            return false;
        }
    }
    return true;
}

/* 发布最新状态。只有扫描任务调用；状态有变化时调一次即可 */
void key_state_publish(const key_state_t *st);

/* 读取当前状态到 out（整份拷出，不清除）。各业务方在任务上下文调用 */
void key_state_read(key_state_t *out);

#endif /* __KEY_STATE_H_ */
