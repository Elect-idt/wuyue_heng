/**
 ******************************************************************************
 * @file    led_rgb_display_app.c
 * @author  Pan
 * @brief   rgb led 灯光任务（18颗WS2812级联，20ms周期刷新=50fps）
 ******************************************************************************
 */

#include "led_rgb_display_app.h"
#include "FreeRTOS.h"
#include "bsp_interface.h"
#include "key_state.h"
#include "led_effect.h"
#include "semphr.h"
#include "task.h"
#include "ws2812_led.h"
#include <stdint.h>
#include <stdio.h>

#define LED_RGB_DISPLAY_PERIOD_MS 20
#define LED_RGB_DISPLAY_NUM 18
#define LED_RGB_DISPLAY_PRINT_INTERVAL 200 /* 打印间隔 ms，避免刷屏 */

static ws2812_led_t s_ws2812_led;
static led_effect_t s_led_effect;
/* 上次读到的按键状态：和本次对比得出按下沿/释放沿（状态是共享的，读取不清除） */
static key_state_t s_keys_prev;
/* DMA 同步（FreeRTOS 信号量注入 Component） */
static SemaphoreHandle_t s_spi_dma_sem;
static spi_dma_sync_t s_spi_dma_sync;

/* 灯效帧缓冲：放哪都行（组件内部会拷贝到自己的 static 编码缓冲再 DMA，
 * 见 ws2812_led.h 契约）；用 static 只是为了避免每周期重算内容丢失 */
static ws2812_color_t s_led_rgb_frame[LED_RGB_DISPLAY_NUM] = {0};

static bool spi_dma_wait(void *handle, uint32_t timeout_ms)
{
    return xSemaphoreTake((SemaphoreHandle_t)handle, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void spi_dma_notify_from_isr(void *handle)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)handle, &xHigherPriorityTaskWoken);
    portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
}

/**
 * @brief 读按键状态 -> 和上次对比出按下沿/释放沿 -> 喂给灯效引擎
 *
 * 灯效只关心"哪些键按着"，所以按本任务的 20ms 节拍读就够
 * （状态在扫描任务里已经消抖，这里不做消抖）
 */
static void keys_feed_led_effect(void)
{
    key_state_t keys_now;
    key_state_read(&keys_now);

    for (uint8_t key = 0; key < KEY_STATE_KEY_NUM; key++)
    {
        /* 检测边沿事件 */
        bool pressed = key_state_get(&keys_now, key);
        if (pressed != key_state_get(&s_keys_prev, key))
        {
            led_effect_on_key(&s_led_effect, key, pressed);
        }
    }

    if (!key_state_is_equal(&keys_now, &s_keys_prev))
    {
        /* 调试：消抖后的按键状态，3 片各 1 字节（chip0 chip1 chip2，bit=1 按下），
         * 校对 chip/bit 接线用。放在读取方打印而不放扫描任务：115200 下一行约 1.5ms，
         * 会打断 1ms 的扫描节拍 */
        printf("[KEY] %02X %02X %02X\r\n", (unsigned)(keys_now.word[0] & 0xFFu),
               (unsigned)((keys_now.word[0] >> 8) & 0xFFu), (unsigned)((keys_now.word[0] >> 16) & 0xFFu));
    }

    s_keys_prev = keys_now;
}

void Led_RGB_Display_Task(void *param)
{
    static TickType_t PreviousWakeTime;
    PreviousWakeTime = xTaskGetTickCount();

    /* 创建 DMA 同步信号量 */
    s_spi_dma_sem = xSemaphoreCreateBinary();
    configASSERT(s_spi_dma_sem != NULL);
    s_spi_dma_sync.handle = s_spi_dma_sem;
    s_spi_dma_sync.wait = spi_dma_wait;
    s_spi_dma_sync.notify_from_isr = spi_dma_notify_from_isr;

    /* 初始化 WS2812：预填描述符（指定初始化器，字段自文档），再校验+硬件 init */
    s_ws2812_led = (ws2812_led_t){
        .spi_ops = g_board_hw_bsp_->spi_ops,
        .spi_id = SPI_ID_WS2812_LED,
        .dma_sync = &s_spi_dma_sync, /* NULL = 轮询模式 */
        .num_leds = LED_RGB_DISPLAY_NUM,
        .lock = NULL, /* 独占 SPI3，暂无互斥需求 */
    };
    configASSERT(BSP_STAT_TRUE == ws2812_led_init(&s_ws2812_led));

    /* 灯效引擎：当前效果由下面几行 set_* 决定（模式清单见 led_effect.h；
     * 后续接键位组合/串口命令，就在那些地方调这些 setter） */
    led_effect_init(&s_led_effect, LED_RGB_DISPLAY_NUM);
    led_effect_set_mode(&s_led_effect, LED_EFFECT_RAINDROP);
    led_effect_set_color(&s_led_effect, LED_COLOR_BLUE);
    led_effect_set_brightness(&s_led_effect, LED_EFFECT_BRIGHTNESS_DEFAULT);
    led_effect_set_speed(&s_led_effect, LED_EFFECT_SPEED_DEFAULT); /* 亮灭速度（%）：呼吸/涟漪/雨滴/流水统一缩放 */

    printf("[WS2812] init OK, %d leds, period %dms\r\n", LED_RGB_DISPLAY_NUM, LED_RGB_DISPLAY_PERIOD_MS);

    uint32_t print_tick = 0;
    while (1)
    {
        /* 1) 读按键状态，对比出边沿，喂给引擎（状态共享，读取不清除） */
        keys_feed_led_effect();

        /* 2) 生成下一帧；帧没变就不发（WS2812 有锁存，静态场景总线占用归零） */
        if (led_effect_tick(&s_led_effect, s_led_rgb_frame))
        {
            bsp_status_e status = ws2812_led_write(&s_ws2812_led, s_led_rgb_frame);

            print_tick += LED_RGB_DISPLAY_PERIOD_MS;
            if (print_tick >= LED_RGB_DISPLAY_PRINT_INTERVAL)
            {
                print_tick = 0;
                if (status != BSP_STAT_TRUE)
                {
                    printf("[WS2812] write err: %d\r\n", status);
                }
            }
        }

        vTaskDelayUntil(&PreviousWakeTime, pdMS_TO_TICKS(LED_RGB_DISPLAY_PERIOD_MS));
    }
}
