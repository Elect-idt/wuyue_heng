#ifndef __LED_EFFECT_H_
#define __LED_EFFECT_H_

/**
 ******************************************************************************
 * @file    led_effect.h
 * @author  Pan
 * @brief   WS2812 灯效引擎 —— 纯帧生成器
 *
 * 引擎不碰 FreeRTOS、不碰 BSP：吃按键事件，吐 ws2812_color_t 帧缓冲。
 * 控制接口（切模式/换色/调亮度）全部预留，后续接键位组合或串口命令时
 * 调 setter 即可，引擎内部不改。
 *
 * 用法（20ms 节拍的任务循环里）：
 *   led_effect_init(&fx, 18);
 *   led_effect_on_key(&fx, key, pressed);      // 边沿事件：调用方读 key_state，自己对比得出
 *   if (led_effect_tick(&fx, frame))           // true = 帧有变化
 *       ws2812_led_write(&dev, frame);         // 才需要发（on-change 跳发）
 ******************************************************************************
 */

#include <stdbool.h>
#include <stdint.h>
#include "ws2812_led.h"

/* 灯效模式 */
typedef enum
{
    LED_EFFECT_BREATH = 0, /* 呼吸：全灯同色渐亮渐暗 */
    LED_EFFECT_KEY_LIGHT,  /* 按键亮：按住哪个键亮对应的灯（映射表见 layout） */
    LED_EFFECT_RIPPLE,     /* 涟漪：按键处波峰沿视觉顺序向两端扩散 */
    LED_EFFECT_RAINDROP,   /* 雨滴：矩阵内随机落点亮起、渐灭，多滴并存 */
    LED_EFFECT_CHASE,      /* 流水灯：沿视觉顺序表（LED_SEQ）逐颗行进，蛇形路径 */
    LED_EFFECT_MODE_NUM
} led_effect_mode_e;

/* 七色板（赤橙黄绿青蓝紫） */
typedef enum
{
    LED_COLOR_RED = 0,
    LED_COLOR_ORANGE,
    LED_COLOR_YELLOW,
    LED_COLOR_GREEN,
    LED_COLOR_CYAN,
    LED_COLOR_BLUE,
    LED_COLOR_PURPLE,
    LED_COLOR_NUM
} led_effect_color_e;

/* 涟漪并发槽位数（连按叠加，超过则复用最老槽） */
#define LED_EFFECT_RIPPLE_SLOTS 4

/* 默认亮度（%），预留接口可调 */
#define LED_EFFECT_BRIGHTNESS_DEFAULT 50u

/* 速度（%）：默认速度的百分比，和亮度同款 0~100。100% = 默认节奏，往低调变慢；
 * 低于 20% 夹到 20%（0.2 倍）——再慢雨滴渐灭寿命会超出年龄字段。
 * 作用于所有含时间的效果：呼吸周期/涟漪扩散/雨滴落点与渐灭/流水灯行进 */
#define LED_EFFECT_SPEED_MIN  20u
#define LED_EFFECT_SPEED_MAX  100u
#define LED_EFFECT_SPEED_DEFAULT 50u

/* 涟漪槽：seq_pos = 原点在 LED_SEQ 中的位置，-1 = 空槽 */
typedef struct
{
    int8_t seq_pos;
    uint16_t age; /* 出生以来的 tick 数（慢速下寿命被拉长，可超 255） */
} led_effect_ripple_slot_t;

/* 灯效引擎实例（约 650B，调用方静态分配，勿放栈上） */
typedef struct
{
    /* ---- 配置（setter 可改，预留键位组合/串口控制） ---- */
    led_effect_mode_e mode;
    led_effect_color_e color;
    uint8_t brightness255; /* 0~255（percent 换算），输出级统一缩放 */
    uint16_t speed255;     /* Q8 速度（256 = 1.0 倍）：所有时序效果的时间轴缩放 */

    /* ---- 运行时（引擎维护） ---- */
    uint8_t num_leds;
    uint16_t tick_cnt;                          /* 20ms 节拍计数（呼吸相位） */
    uint32_t key_held_bitmap;                   /* 24 键按住状态（KEY_LIGHT 用） */
    led_effect_ripple_slot_t ripple[LED_EFFECT_RIPPLE_SLOTS];
    uint16_t rng_state;                         /* 雨滴落点 PRNG（xorshift16，种子须非零） */
    int8_t drop_age[WS2812_LED_MAX_NUM];        /* 每灯雨滴年龄，-1 = 无 */
    uint8_t seq_pos[WS2812_LED_MAX_NUM];        /* LED_SEQ 逆映射（涟漪距离用） */
    ws2812_color_t last_frame[WS2812_LED_MAX_NUM]; /* on-change 快照 */
    bool first_tick;                            /* 首帧必发 */
} led_effect_t;

/* 初始化引擎并回到默认配置（呼吸 + 赤 + 默认亮度），num_leds 上限截断到 WS2812_LED_MAX_NUM */
void led_effect_init(led_effect_t *fx, uint8_t num_leds);

/* ---- 控制接口（App 已在用；后续接键位组合/串口命令） ---- */
void led_effect_set_mode(led_effect_t *fx, led_effect_mode_e mode);        /* 切换会清涟漪/雨滴状态，干净起手 */
void led_effect_set_color(led_effect_t *fx, led_effect_color_e color);
void led_effect_set_brightness(led_effect_t *fx, uint8_t percent /*0~100*/); /* 全局亮度，效果算完统一缩放 */
void led_effect_set_speed(led_effect_t *fx, uint8_t percent /*20~100, 100=默认*/); /* 全局时间轴缩放：
    呼吸/涟漪/雨滴/流水一起变快变慢；按键亮无时序不受影响 */

/* 喂按键事件（key = chip*8+bit，见 led_effect_layout.h 坐标系约定）。
 * 始终记录按住状态；涟漪模式下按下沿还会激一枚涟漪 */
void led_effect_on_key(led_effect_t *fx, uint8_t key_idx, bool pressed);

/* 生成下一帧（20ms 调一次）。frame 由调用方提供（长度 = num_leds），
 * 引擎全程只写此缓冲 + 内部快照。返回 true = 帧相对上次有变化，调用方
 * 才需要 ws2812_led_write（静态帧零总线占用，WS2812 靠锁存保持） */
bool led_effect_tick(led_effect_t *fx, ws2812_color_t *frame);

#endif /* __LED_EFFECT_H_ */
