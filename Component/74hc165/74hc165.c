#include "74hc165.h"
#include <stddef.h>

/**
 * @brief  可选事务锁：进入事务（无锁注入时直接放行）
 * @return true=可进入事务（无锁或加锁成功）false=加锁超时
 */
static bool hc165_transaction_begin(hc165_t* dev)
{
    if (dev->lock && dev->lock->lock)
    {
        return dev->lock->lock(dev->lock->handle, HC165_LOCK_TIMEOUT_MS);
    }
    return true;
}

/**
 * @brief  可选事务锁：退出事务
 */
static void hc165_transaction_end(hc165_t* dev)
{
    if (dev->lock && dev->lock->unlock)
    {
        (void)dev->lock->unlock(dev->lock->handle);
    }
}

bsp_status_e hc165_init(hc165_t* dev)
{
    /* 1. 校验预填字段：漏填在这里拦截，而不是变成硬件层的怪错误 */
    if (dev == NULL || dev->spi_ops == NULL || dev->gpio_ops == NULL || dev->num_chips == 0)
    {
        return BSP_STAT_INVALID_PARAMS;
    }
    /* dma_sync / lock 为 NULL 合法（轮询 / 不加锁），见头文件契约 */

    /* 2. RAII: 初始化 SPI + GPIO 硬件，任一失败即返回 */
    bsp_status_e status = dev->spi_ops->init(dev->spi_id);
    if (status != BSP_STAT_TRUE)
    {
        return status;
    }
    return dev->gpio_ops->init(dev->pl_pin);
}

/* =====================================================================
 * 单次读取的时序与扫描频率上限
 * （2026-11-27 核对；器件参数取自 TI SN74HC165 手册 SCLS116H 的 6.11 节）
 *
 * hc165_read_dma_body 一次读取的时间轴（N = num_chips）：
 *
 *   PL低 --tw--> PL高 --tsu--> CS低 --T_cfg--> 8xN 个 CLK --T_sync--> CS高
 *                                          \------- T_spi -------/
 *
 * (1) 器件时序要求（三个值对应 VCC = 2V / 4.5V / 6V，TA = 25°C）
 *       tw    PL(SH/LD) 低电平脉宽          80 / 16 / 14 ns  （全温 -40~85°C：100 / 20 / 17）
 *       tsu   PL 高到第一个 CLK 上升沿      80 / 16 / 14 ns  （全温 -40~85°C：100 / 20 / 17）
 *       fCLK  CLK 最高频率                  6 / 31 / 36 MHz （全温 -40~85°C：5 / 25 / 29）
 *     VCC = 3.3V 时手册没有单独一列：21MHz 不在保证范围内，靠典型值和实测。
 *
 * (2) 移位时间
 *       T_spi = 8 x N / f_spi
 *       f_spi = PCLK1 / 分频 = 42MHz / 2 = 21MHz（SPI2 在 APB1，/2 已是最高档）
 *       本板 N = 3：T_spi = 24 / 21MHz = 1.14us
 *
 * (3) 硬件耗时（一次读取的时间下限，软件再快也快不过它）
 *       T_hw = tw + tsu + T_spi = 16 + 16 + 1143 = 1.18us（按 4.5V 列；按 2V 列是 1.30us）
 *
 * (4) 软件耗时（一次读取的实际大头）
 *       T_sw = T_cfg + T_sync + 中断进出 + 清理
 *       内容：函数指针和 SPL 调用、收发两条 DMA 流各配置一次、信号量同步。
 *       整条路径按 -O0 反汇编静态统计约 2500~3000 条指令，168MHz 下估 20~30us。
 *       这是估算值，没有上板实测。实测办法：示波器看 CS 引脚（低有效），
 *       低电平脉宽 = T_cfg + T_spi + T_sync + 清理，相邻两个下降沿的间隔 = 实际扫描周期。
 *
 * (5) 扫描频率上限（三个口径，逐级收紧）
 *       器件本身        f = fCLK_max / (8 x N)   = 25MHz / 24  ≈ 104 万次/s
 *       本驱动背靠背    f = 1 / (T_hw + T_sw)    ≈ 1 / 30us    ≈ 33 kHz
 *       任务按周期调用  f = 1 / 延时分辨率        = 1000 次/s
 *         调用方用 RTOS 延时定时（vTaskDelayUntil），最小周期是 1 个节拍；
 *         节拍 1ms（configTICK_RATE_HZ = 1000），所以最多 1000 次/s。
 *
 * 结论：现行方案（任务按周期调 hc165_read）的上限是 1000 次/s，卡在 RTOS 节拍上，
 *       不卡在器件和驱动上。单次读取约 30us，占 1ms 周期的 3%，1kHz 扫描可行；
 *       要再高只能改成硬件定时器触发扫描，绕开节拍粒度。
 * ===================================================================== */

/**
 * @brief  DMA 事务体（不含锁，由 hc165_read 负责事务互斥）
 */
static bsp_status_e hc165_read_dma_body(hc165_t* dev, uint8_t* buf)
{
    /* 1. PL LOW -> 锁存并行输入
     * 时序说明：手册 tw（PL 低电平脉宽）= 80ns @2V / 16ns @4.5V / 14ns @6V，
     * 全温范围最大 120ns。两次 write 经 ops_t 函数指针间接调用 + SPL 函数体，
     * 168MHz 下低电平持续约 150~600ns，裕量充足，无需额外延时。
     * 注意：若将来改成直接 BSRR 寄存器写（1~2 周期，约 12ns）或换平台，
     * 需重新评估并按需插入 NOP */
    dev->gpio_ops->write(dev->pl_pin, GPIO_LOW);
    /* 2. PL HIGH -> 进入移位模式
     * 到第一个 CLK 上升沿要留出 tsu（16ns @4.5V）：后面的 CS 拉低 + DMA 配置
     * 是微秒级，自然满足 */
    dev->gpio_ops->write(dev->pl_pin, GPIO_HIGH);
    /* 3. CE LOW -> 使能 SPI 时钟 */
    dev->spi_ops->spi_cs_control(dev->spi_id, SPI_STATE_ENABLE);
    /* 4. SPI DMA 接收 */
    bsp_status_e status = dev->spi_ops->spi_receive_multi_data_dma(dev->spi_id, buf, dev->num_chips, dev->dma_sync);
    /* 5. CE HIGH -> 结束 */
    dev->spi_ops->spi_cs_control(dev->spi_id, SPI_STATE_DISABLE);
    return status;
}

/**
 * @brief  轮询事务体（不含锁，由 hc165_read_polling 负责事务互斥）
 */
static bsp_status_e hc165_read_polling_body(hc165_t* dev, uint8_t* buf)
{
    /* 1. PL LOW -> 锁存（时序裕量说明见 hc165_read_dma_body） */
    dev->gpio_ops->write(dev->pl_pin, GPIO_LOW);
    /* 2. PL HIGH -> 移位模式 */
    dev->gpio_ops->write(dev->pl_pin, GPIO_HIGH);
    /* 3. CE LOW -> 使能 SPI 时钟 */
    dev->spi_ops->spi_cs_control(dev->spi_id, SPI_STATE_ENABLE);
    /* 4. 逐字节读取 */
    for (uint8_t i = 0; i < dev->num_chips; i++)
    {
        bsp_status_e s = dev->spi_ops->spi_receive_byte(dev->spi_id, &buf[i]);
        if (s != BSP_STAT_TRUE)
        {
            dev->spi_ops->spi_cs_control(dev->spi_id, SPI_STATE_DISABLE);
            return s;
        }
    }
    /* 5. CE HIGH -> 结束 */
    dev->spi_ops->spi_cs_control(dev->spi_id, SPI_STATE_DISABLE);
    return BSP_STAT_TRUE;
}

bsp_status_e hc165_read(hc165_t* dev, uint8_t* buf)
{
    bsp_status_e status;

    /* sync 为 NULL 时走轮询（遵守头文件契约） */
    if (dev->dma_sync == NULL)
    {
        return hc165_read_polling(dev, buf);
    }

    /* 事务互斥：锁住整个 PL+CS+DMA 序列（可选锁，无注入时零开销直通） */
    if (!hc165_transaction_begin(dev))
    {
        return BSP_STAT_TIME_OUT;
    }
    status = hc165_read_dma_body(dev, buf);
    hc165_transaction_end(dev);
    return status;
}

bsp_status_e hc165_read_polling(hc165_t* dev, uint8_t* buf)
{
    bsp_status_e status;

    /* 事务互斥（可选锁，无注入时零开销直通） */
    if (!hc165_transaction_begin(dev))
    {
        return BSP_STAT_TIME_OUT;
    }
    status = hc165_read_polling_body(dev, buf);
    hc165_transaction_end(dev);
    return status;
}
