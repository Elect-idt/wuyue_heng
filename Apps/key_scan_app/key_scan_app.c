/**
 ******************************************************************************
 * @file    key_scan_app.c
 * @author  Pan
 * @brief   按键扫描任务（3片74HC165级联，1ms周期DMA读取=1kHz，消抖后发布按键状态）
 ******************************************************************************
 */

#include "key_scan_app.h"
#include "74hc165.h"
#include "FreeRTOS.h"
#include "bsp_interface.h"
#include "key_state.h"
#include "semphr.h"
#include "task.h"
#include <stdint.h>
#include <stdio.h>

/* 扫描周期 1ms = 1kHz。上限就是 1 个 RTOS 节拍（vTaskDelayUntil 的最小延时）：
 * 单次读取约 30us，器件和驱动都不是瓶颈，推导见 74hc165.c 的"扫描频率上限" */
#define KEY_SCAN_PERIOD_MS 1
#define KEY_SCAN_NUM_CHIPS 3

/* 消抖窗：新读数连续稳定这么久才承认。
 * 按"时间"算而不是按"扫描次数"算——周期从 10ms 改到 1ms 后，次数不变的话
 * 消抖窗会从 20ms 缩到 2ms，挡不住机械抖动。
 * 5ms = QMK 默认值；机械轴典型抖动 1~5ms。上板验证：快速连敲不应出现
 * 一次按键打两行 [KEY]（重复触发 = 该轴抖动 >5ms，上调此值或换轴） */
#define KEY_DEBOUNCE_MS 5

#define KEY_SCAN_PERIOD_TICKS pdMS_TO_TICKS(KEY_SCAN_PERIOD_MS)
#define KEY_DEBOUNCE_TICKS pdMS_TO_TICKS(KEY_DEBOUNCE_MS)

#if ((KEY_SCAN_NUM_CHIPS * 8u) > KEY_STATE_KEY_NUM)
#error "键数超出位图容量：改 key_state.h 的 KEY_STATE_KEY_NUM"
#endif

/* pdMS_TO_TICKS 带类型转换，不能放进 #if，所以这两条用 C11 静态断言（编译期报错，零开销） */
_Static_assert(KEY_SCAN_PERIOD_TICKS >= 1,
               "扫描周期短于 1 个 RTOS 节拍：vTaskDelayUntil 做不到（见 74hc165.c 扫描频率上限）");
_Static_assert(KEY_DEBOUNCE_TICKS >= 1, "消抖窗短于 1 个 RTOS 节拍");

/* ===== 按键空闲状态配置（编译时位图） =====
 * 每片一字节，值 = 该片 8 个键都不被按下时 SPI 读回的原始字节（不做任何补偿）。
 * 归一化：原始读数 XOR 空闲值，结果为 1 的位就是被按下的键。
 * 按键的有效电平、级联接线造成的整片反相，都被这张表一并吸收。
 * 当前接线：不被按下时 = 0x00 / 0xFF / 0x00
 * TODO(硬件)：chip1 是 0xFF，是因为级联误接了上一片的 Q7'（反相输出），读数整体
 * 反相。板子改成 Q7->SER 后 chip1 的空闲值会变成 0x00，改这里即可 */
#define KEY_IDLE_LEVEL_BITMAP {0x00u, 0xFFu, 0x00u}

static hc165_t s_hc165;
/* DMA 接收缓冲区：必须是文件级 static（落 .bss / 主 SRAM），不可用任务局部数组
 * ——任务栈由 pvPortMalloc 分配在 CCMRAM，DMA 无法访问，会读到 0。*/
static uint8_t s_key_data[KEY_SCAN_NUM_CHIPS];
/* 各片空闲状态位图（进 .rodata，按上面宏配置）*/
static const uint8_t s_key_idle_level[KEY_SCAN_NUM_CHIPS] = KEY_IDLE_LEVEL_BITMAP;

/* DMA 同步（FreeRTOS 信号量注入 Component） */
static SemaphoreHandle_t s_spi_dma_sem;
static spi_dma_sync_t s_spi_dma_sync;

/* 消抖状态：逐键独立计时 */
static key_state_t s_keys_stable;                   /* 已确认的稳定状态 = 发布出去的状态 */
static key_state_t s_keys_cand;                     /* 候选状态：和稳定状态不同、还没稳定满一个消抖窗 */
static uint32_t s_cand_since_ms[KEY_STATE_KEY_NUM]; /* 候选开始时刻(ms)，无符号相减，回绕安全 */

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
 * @brief 消抖：新读数连续稳定满 KEY_DEBOUNCE_MS 才承认
 *
 * 逐键独立：一个键在抖，不会拖延同一个芯片上的其他键。每个键三种情况：
 *   采样值 == 稳定值       没有变化；顺手作废候选，下次变化重新计时
 *   采样值 != 稳定值
 *       采样值 != 候选值   记为新候选，开始计时
 *       采样值 == 候选值   候选已持续 >= 消抖窗 -> 承认为新的稳定值
 *
 * @param sampled: 本轮校正后的按键状态（bit = 1 表示按下），还没消抖；不是 SPI 原始字节
 * @param now_ms: 当前时刻（ms）
 * @return true = 稳定状态有变化（调用方据此发布）
 */
static bool key_scan_debounce(const key_state_t *sampled, uint32_t now_ms)
{
    /* 快速路径：没有键在消抖窗内（既无新变化、也无待确认的候选）时逐字比较即可 */
    if (key_state_is_equal(sampled, &s_keys_stable) && key_state_is_equal(sampled, &s_keys_cand))
    {
        return false;
    }

    bool changed = false;
    for (uint8_t key = 0; key < KEY_STATE_KEY_NUM; key++)
    {
        bool sampled_pressed = key_state_get(sampled, key);

        if (sampled_pressed == key_state_get(&s_keys_stable, key))
        {
            key_state_set(&s_keys_cand, key, sampled_pressed); /* 作废候选 */
            continue;
        }

        if (sampled_pressed != key_state_get(&s_keys_cand, key))
        {
            key_state_set(&s_keys_cand, key, sampled_pressed); /* 新候选，开始计时 */
            s_cand_since_ms[key] = now_ms;
        }
        else if ((now_ms - s_cand_since_ms[key]) >= (uint32_t)KEY_DEBOUNCE_TICKS)
        {
            key_state_set(&s_keys_stable, key, sampled_pressed); /* 稳定满窗，承认 */
            changed = true;
        }
    }
    return changed;
}

/**
 * @brief hc165 原始读数 -> 按键状态（bit=1 表示按下）
 *
 * 1) 归一化：原始读数和空闲值异或，不同的位就是被按下的键
 *      key = raw XOR idle_level
 *    空闲值直接取自 SPI 读回的原始字节，所以按键的有效电平、级联接线造成的
 *    整片反相（当前 Q7' 错接，chip1 读数是反的）都被那张表吸收，不单独做补偿
 * 2) 按"键号 = chip*8+bit"排进位图（第 i 片占第 i 个字节，不跨字）
 */
static void hc165_raw_to_keys(const uint8_t raw[KEY_SCAN_NUM_CHIPS], key_state_t *keys)
{
    for (uint8_t w = 0; w < KEY_STATE_WORDS; w++)
    {
        keys->word[w] = 0;
    }

    for (uint8_t i = 0; i < KEY_SCAN_NUM_CHIPS; i++)
    {
        uint8_t chip_keys = raw[i] ^ s_key_idle_level[i]; /* 1) 归一化：与空闲值不同的位 = 按下 */
        uint32_t bit0 = 8u * i;

        keys->word[bit0 / 32u] |= (uint32_t)chip_keys << (bit0 % 32u); /* 2) 排进位图 */
    }
}

void Key_Scan_Task(void *param)
{
    static TickType_t PreviousWakeTime;
    PreviousWakeTime = xTaskGetTickCount();

    /* 创建 DMA 同步信号量 */
    s_spi_dma_sem = xSemaphoreCreateBinary();
    configASSERT(s_spi_dma_sem != NULL);
    s_spi_dma_sync.handle = s_spi_dma_sem;
    s_spi_dma_sync.wait = spi_dma_wait;
    s_spi_dma_sync.notify_from_isr = spi_dma_notify_from_isr;

    /* 初始化 74HC165：预填描述符（指定初始化器，字段自文档），再校验+硬件 init */
    s_hc165 = (hc165_t){
        .spi_ops = g_board_hw_bsp_->spi_ops,
        .spi_id = SPI_ID_KEY_SCAN,
        .dma_sync = &s_spi_dma_sync, /* NULL = 轮询模式 */
        .num_chips = KEY_SCAN_NUM_CHIPS,
        .gpio_ops = g_board_hw_bsp_->gpio_ops,
        .pl_pin = GPIO_PIN_HC165_PL,
        .lock = NULL, /* 独占 SPI2，暂无互斥需求 */
    };
    configASSERT(BSP_STAT_TRUE == hc165_init(&s_hc165));

    printf("[HC165] init OK, %d chips, period %dms, debounce %dms\r\n", KEY_SCAN_NUM_CHIPS, KEY_SCAN_PERIOD_MS,
           KEY_DEBOUNCE_MS);

    while (1)
    {
        bsp_status_e status = hc165_read(&s_hc165, s_key_data);

        if (status == BSP_STAT_TRUE)
        {
            key_state_t keys; /* 本轮校正后的按键状态（bit = 1 按下），还没消抖 */
            hc165_raw_to_keys(s_key_data, &keys);

            /* 消抖；确认状态有变化才发布（读取方各自按周期来读） */
            if (key_scan_debounce(&keys, (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS))
            {
                key_state_publish(&s_keys_stable); /* 发布的只有这一份：校正 + 消抖后的状态 */
            }
        }
        else
        {
            /* 读取失败只可能是 DMA 超时（hc165_read 内部已等满 100ms）。打印一次，
             * 并把唤醒时刻对齐到"现在"：不对齐的话 PreviousWakeTime 落后 100ms，
             * vTaskDelayUntil 会连续补跑 100 次
             * TODO 后面需要发布到OLED上显示错误码 */
            printf("[HC165] read err: %d\r\n", status);
            PreviousWakeTime = xTaskGetTickCount();
        }

        /* 本任务内不要放周期性 printf：115200 波特率下一行打印阻塞约 1~3ms，
         * 会打断 1ms 的扫描节拍。按键状态的调试打印放在灯效任务（读取方）里 */
        vTaskDelayUntil(&PreviousWakeTime, KEY_SCAN_PERIOD_TICKS);
    }
}
