/**
 ******************************************************************************
 * @file    led_effect.c
 * @author  Pan
 * @brief   WS2812 灯效引擎实现（纯帧生成器，无 FreeRTOS/BSP 依赖）
 ******************************************************************************
 */

#include "led_effect.h"
#include "led_effect_layout.h"
#include <string.h>

/* ===================== 可调参数（节拍 = 20ms） ===================== */
#define LED_EFFECT_BREATH_PERIOD_TICKS 150u /* 呼吸总周期 3s（半程 75tick = 1.5s） */
#define LED_EFFECT_RIPPLE_LIFE_TICKS   60u  /* 涟漪寿命 1.2s */
#define LED_EFFECT_RIPPLE_TICKS_PER_LED 3u  /* 波峰推进 3tick/灯 = 60ms/灯，跨 18 灯约 1.1s */
#define LED_EFFECT_RIPPLE_WIDTH        2u  /* 波峰三角窗宽度（表序距离） */
#define LED_EFFECT_DROP_LIFE_TICKS     20u /* 雨滴渐灭 400ms */
#define LED_EFFECT_DROP_INTERVAL_TICKS 5u  /* 每 100ms 随机落一滴（平均 4 滴并存） */

/* ===================== 七色板（全亮度，输出级再乘全局亮度） ===================== */
static const ws2812_color_t s_palette[LED_COLOR_NUM] = {
    [LED_COLOR_RED]    = { .r = 0xFF, .g = 0x00, .b = 0x00 },
    [LED_COLOR_ORANGE] = { .r = 0xFF, .g = 0x50, .b = 0x00 },
    [LED_COLOR_YELLOW] = { .r = 0xFF, .g = 0xD7, .b = 0x00 },
    [LED_COLOR_GREEN]  = { .r = 0x00, .g = 0xFF, .b = 0x00 },
    [LED_COLOR_CYAN]   = { .r = 0x00, .g = 0xFF, .b = 0xFF },
    [LED_COLOR_BLUE]   = { .r = 0x00, .g = 0x40, .b = 0xFF },
    [LED_COLOR_PURPLE] = { .r = 0x80, .g = 0x00, .b = 0xFF },
};

/* ===================== 基础工具 ===================== */

/* 按占空比缩放颜色（duty 0~255）。乘法全在 uint16 域，无溢出 */
static ws2812_color_t color_duty(ws2812_color_t c, uint16_t duty)
{
    return (ws2812_color_t){
        .g = (uint8_t)(((uint16_t)c.g * duty) >> 8),
        .r = (uint8_t)(((uint16_t)c.r * duty) >> 8),
        .b = (uint8_t)(((uint16_t)c.b * duty) >> 8),
    };
}

/* 饱和叠加（多枚涟漪并发时帧内累加） */
static void color_acc(ws2812_color_t *dst, ws2812_color_t add)
{
    uint16_t g = (uint16_t)dst->g + add.g;
    uint16_t r = (uint16_t)dst->r + add.r;
    uint16_t b = (uint16_t)dst->b + add.b;

    dst->g = (g > 0xFFu) ? 0xFFu : (uint8_t)g;
    dst->r = (r > 0xFFu) ? 0xFFu : (uint8_t)r;
    dst->b = (b > 0xFFu) ? 0xFFu : (uint8_t)b;
}

/* 16 位 xorshift 随机数（雨滴落点用）。引擎是纯帧生成器，不碰 libc/RTOS，
 * 自带小 PRNG；种子非零即有完整 65535 周期。固定种子 = 每次上电同一段"雨"，
 * 想换花样改 init 里的种子值 */
static uint16_t led_effect_rand(led_effect_t *fx)
{
    uint16_t x = fx->rng_state;
    x ^= (uint16_t)(x << 7);
    x ^= (uint16_t)(x >> 9);
    x ^= (uint16_t)(x << 8);
    fx->rng_state = x;
    return x;
}

/* 速度换算：把基准 tick 数按 speed255 折算（256 = 1.0 倍，速度越快周期越短）。
 * 向上取整并夹最小 1，保证任何速度下周期不为 0 */
static uint16_t scale_ticks(uint16_t base_ticks, uint16_t speed255)
{
    uint32_t scaled = ((uint32_t)base_ticks * 256u + speed255 - 1u) / speed255;
    return (scaled < 1u) ? 1u : (uint16_t)scaled;
}

/* ===================== 各模式帧生成（全亮度域） ===================== */

/* 呼吸：三角相位 + γ² 曲线。线性渐变在 WS2812 上"下半程没动静、上头猛亮"，
 * (x*x)>>8 近似 γ=2，得到感知均匀的呼吸 */
static void render_breath(const led_effect_t *fx, ws2812_color_t *frame)
{
    uint16_t period = scale_ticks(LED_EFFECT_BREATH_PERIOD_TICKS, fx->speed255); /* 速度缩放后周期 */
    uint16_t phase = fx->tick_cnt % period;
    uint16_t half = period / 2u;
    uint16_t tri = (phase < half) ? phase : (uint16_t)(period - phase);
    uint16_t lin = (uint16_t)((uint32_t)tri * 255u / half); /* 0~255 */
    uint16_t duty = (uint16_t)((uint32_t)lin * lin >> 8);

    ws2812_color_t c = color_duty(s_palette[fx->color], duty);
    for (uint8_t i = 0; i < fx->num_leds; i++)
    {
        frame[i] = c;
    }
}

/* 按键亮：按住的键点亮映射表指定的灯 */
static void render_key_light(const led_effect_t *fx, ws2812_color_t *frame)
{
    for (uint8_t key = 0; key < KEY_LAYOUT_KEY_NUM; key++)
    {
        if ((fx->key_held_bitmap & (1UL << key)) == 0)
        {
            continue;
        }

        uint8_t led = KEY_TO_LED_MAP[key];
        if (led != KEY_LED_NONE && led < fx->num_leds)
        {
            frame[led] = s_palette[fx->color];
        }
    }
}

/* 涟漪：每槽一个波峰，从原点沿表序向两端扩散，距离/时间双衰减 */
static void render_ripple(led_effect_t *fx, ws2812_color_t *frame)
{
    /* 速度缩放后的寿命/波速（帧内常量，提出循环免得每槽除一遍） */
    const uint16_t life = scale_ticks(LED_EFFECT_RIPPLE_LIFE_TICKS, fx->speed255);
    const uint16_t tpl = scale_ticks(LED_EFFECT_RIPPLE_TICKS_PER_LED, fx->speed255);

    for (uint8_t s = 0; s < LED_EFFECT_RIPPLE_SLOTS; s++)
    {
        led_effect_ripple_slot_t *slot = &fx->ripple[s];
        if (slot->seq_pos < 0 || slot->age >= life)
        {
            slot->seq_pos = -1; /* 到寿回收 */
            continue;
        }

        uint16_t front = slot->age / tpl; /* 波峰当前位置（表序） */
        uint16_t decay = (uint16_t)(255u - (uint32_t)slot->age * 255u / life);

        for (uint8_t led = 0; led < fx->num_leds; led++)
        {
            int dist = (int)fx->seq_pos[led] - (int)slot->seq_pos;
            if (dist < 0)
            {
                dist = -dist;
            }

            int diff = dist - (int)front; /* 距波峰的距离 */
            if (diff < 0)
            {
                diff = -diff;
            }

            if ((uint16_t)diff < LED_EFFECT_RIPPLE_WIDTH) /* 三角窗内的灯才亮 */
            {
                uint16_t env = (uint16_t)((LED_EFFECT_RIPPLE_WIDTH - (uint16_t)diff) * 255u / LED_EFFECT_RIPPLE_WIDTH);
                color_acc(&frame[led], color_duty(s_palette[fx->color], (uint16_t)((env * decay) >> 8)));
            }
        }
        slot->age++;
    }
}

/* 雨滴：矩阵内随机落点亮起、线性渐灭，多滴并存。
 * 不走 LED_SEQ —— 固定顺序逐个落会变成慢速流水灯，就不是"雨"了 */
static void render_raindrop(led_effect_t *fx, ws2812_color_t *frame)
{
    const uint16_t life = scale_ticks(LED_EFFECT_DROP_LIFE_TICKS, fx->speed255); /* 渐灭时长（速度缩放） */

    /* 落滴：固定间隔在全部灯里随机挑一颗（均匀分布，无视觉规律） */
    if (fx->tick_cnt % scale_ticks(LED_EFFECT_DROP_INTERVAL_TICKS, fx->speed255) == 0)
    {
        uint8_t led = (uint8_t)(led_effect_rand(fx) % fx->num_leds);
        fx->drop_age[led] = 0; /* 该灯正有滴未灭则覆盖，观感无害 */
    }

    for (uint8_t led = 0; led < fx->num_leds; led++)
    {
        int8_t age = fx->drop_age[led];
        if (age < 0)
        {
            continue;
        }

        uint16_t duty = (uint16_t)(255u - (uint32_t)age * 255u / life);
        color_acc(&frame[led], color_duty(s_palette[fx->color], duty));

        fx->drop_age[led] = (age + 1 >= (int16_t)life) ? -1 : (int8_t)(age + 1);
    }
}

/* 流水灯：沿视觉顺序表（LED_SEQ）逐颗行进，板上是蛇形路径（左→右、右→左交替下行） */
#define LED_EFFECT_CHASE_TICKS 3u /* 3tick x 20ms = 60ms/颗，18 颗一圈约 1.1s */

static void render_chase(led_effect_t *fx, ws2812_color_t *frame)
{
    uint16_t step_ticks = scale_ticks(LED_EFFECT_CHASE_TICKS, fx->speed255);
    uint8_t step = (uint8_t)((fx->tick_cnt / step_ticks) % LED_LAYOUT_LED_NUM);
    uint8_t on = LED_SEQ[step];
    if (on < fx->num_leds)
    {
        frame[on] = s_palette[fx->color];
    }
}

void led_effect_init(led_effect_t *fx, uint8_t num_leds)
{
    memset(fx, 0, sizeof(*fx));

    fx->num_leds = (num_leds > WS2812_LED_MAX_NUM) ? WS2812_LED_MAX_NUM : num_leds;
    fx->mode = LED_EFFECT_BREATH;
    fx->color = LED_COLOR_RED;
    led_effect_set_brightness(fx, LED_EFFECT_BRIGHTNESS_DEFAULT);
    led_effect_set_speed(fx, LED_EFFECT_SPEED_DEFAULT);
    fx->first_tick = true;
    fx->rng_state = 0xACE1u; /* 雨滴 PRNG 种子，必须非零（零态 xorshift 恒零） */

    /* 雨滴年龄清为"无滴" */
    for (uint8_t i = 0; i < WS2812_LED_MAX_NUM; i++)
    {
        fx->drop_age[i] = -1;
    }

    /* 涟漪槽清空 + LED_SEQ 逆映射（表必须为排列，越界值防御性跳过） */
    for (uint8_t s = 0; s < LED_EFFECT_RIPPLE_SLOTS; s++)
    {
        fx->ripple[s].seq_pos = -1;
    }
    for (uint8_t n = 0; n < LED_LAYOUT_LED_NUM; n++)
    {
        if (LED_SEQ[n] < fx->num_leds)
        {
            fx->seq_pos[LED_SEQ[n]] = n;
        }
    }
}

void led_effect_set_mode(led_effect_t *fx, led_effect_mode_e mode)
{
    if (mode >= LED_EFFECT_MODE_NUM)
    {
        return;
    }

    fx->mode = mode;

    /* 清瞬态效果状态，切换后干净起手（帧内容变化由 tick 的 on-change 捕捉） */
    for (uint8_t s = 0; s < LED_EFFECT_RIPPLE_SLOTS; s++)
    {
        fx->ripple[s].seq_pos = -1;
    }
    for (uint8_t i = 0; i < WS2812_LED_MAX_NUM; i++)
    {
        fx->drop_age[i] = -1;
    }
}

void led_effect_set_color(led_effect_t *fx, led_effect_color_e color)
{
    if (color < LED_COLOR_NUM)
    {
        fx->color = color;
    }
}

void led_effect_set_brightness(led_effect_t *fx, uint8_t percent)
{
    if (percent > 100u)
    {
        percent = 100u;
    }
    fx->brightness255 = (uint8_t)((uint32_t)percent * 255u / 100u);
}

void led_effect_set_speed(led_effect_t *fx, uint8_t percent)
{
    if (percent < LED_EFFECT_SPEED_MIN)
    {
        percent = LED_EFFECT_SPEED_MIN;
    }
    if (percent > LED_EFFECT_SPEED_MAX)
    {
        percent = LED_EFFECT_SPEED_MAX;
    }
    fx->speed255 = (uint16_t)((uint32_t)percent * 256u / 100u); /* Q8：100% = 256 = 1.0 倍 */
}

void led_effect_on_key(led_effect_t *fx, uint8_t key_idx, bool pressed)
{
    if (key_idx >= KEY_LAYOUT_KEY_NUM)
    {
        return;
    }

    if (pressed)
    {
        fx->key_held_bitmap |= (1UL << key_idx);
    }
    else
    {
        fx->key_held_bitmap &= ~(1UL << key_idx);
    }

    /* 涟漪模式下，按下沿激一枚涟漪（原点 = 该键映射的灯） */
    if (pressed && fx->mode == LED_EFFECT_RIPPLE)
    {
        uint8_t led = KEY_TO_LED_MAP[key_idx];
        if (led == KEY_LED_NONE || led >= fx->num_leds)
        {
            return;
        }

        /* 找空槽；全满则复用最老的 */
        uint8_t target = 0;
        uint16_t oldest_age = 0;
        for (uint8_t s = 0; s < LED_EFFECT_RIPPLE_SLOTS; s++)
        {
            if (fx->ripple[s].seq_pos < 0)
            {
                target = s;
                break;
            }
            if (fx->ripple[s].age >= oldest_age)
            {
                oldest_age = fx->ripple[s].age;
                target = s;
            }
        }

        fx->ripple[target].seq_pos = (int8_t)fx->seq_pos[led];
        fx->ripple[target].age = 0;
    }
}

bool led_effect_tick(led_effect_t *fx, ws2812_color_t *frame)
{
    fx->tick_cnt++;

    /* 1) 全亮度域生成本帧 */
    memset(frame, 0, (size_t)fx->num_leds * sizeof(ws2812_color_t));
    switch (fx->mode)
    {
    case LED_EFFECT_BREATH:
        render_breath(fx, frame);
        break;
    case LED_EFFECT_KEY_LIGHT:
        render_key_light(fx, frame);
        break;
    case LED_EFFECT_RIPPLE:
        render_ripple(fx, frame);
        break;
    case LED_EFFECT_RAINDROP:
        render_raindrop(fx, frame);
        break;
    case LED_EFFECT_CHASE:
        render_chase(fx, frame);
        break;
    default:
        break;
    }

    /* 2) 输出级：全局亮度统一缩放（效果算法与亮度解耦） */
    for (uint8_t i = 0; i < fx->num_leds; i++)
    {
        frame[i] = color_duty(frame[i], fx->brightness255);
    }

    /* 3) on-change：与上帧快照比对，没变就不发（静态场景总线占用归零） */
    size_t frame_bytes = (size_t)fx->num_leds * sizeof(ws2812_color_t);
    bool changed = fx->first_tick || (memcmp(frame, fx->last_frame, frame_bytes) != 0);
    if (changed)
    {
        memcpy(fx->last_frame, frame, frame_bytes);
        fx->first_tick = false;
    }
    return changed;
}
