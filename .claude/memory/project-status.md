---
name: project-status
description: 键盘项目：审查全清零；按键1kHz+key_state位图+五模式灯效引擎全上板通过(2026-12-03)；LED1不亮根因=SPI CPHA写死1Edge已修成描述符逐路配置，layout表按PCB原始数据回填并经涟漪验证；下一任务=USB HID（用户首次接触USB）；路线 USB>编码器>LVGL>指纹>蓝牙；硬件待办（Q7'→Q7 接线）
metadata: 
  node_type: memory
  type: project
  originSessionId: 19eb04a2-f6aa-4be0-a562-ef941e55d7fa
---

# wuyue_heng 项目状态（新会话从这里开始）

## 当前状态快照（2026-12-03 更新）
- **代码**：全绿编译（run.sh 干净构建零错误零警告，Flash 7.32%，RAM 4.35%）
- **灯效引擎已落地（2026-11-07；2026-12-01 上板正常，用户确认）**：Apps/led_effect/ 纯帧生成器
  （无 RTOS/BSP 依赖）+ on-change 跳发 + 全局亮度（默认50%，set_brightness 预留）
  - 五模式：呼吸(3s/γ²曲线)/按键亮/涟漪(4槽并发,60ms/灯)/雨滴(矩阵内随机落点,400ms渐灭)/
    流水灯(沿LED_SEQ蛇形行进,60ms/颗)
  - 硬件拓扑表独立成 led_effect_layout.h：KEY_TO_LED_MAP(24键→18灯) +
    LED_SEQ(视觉顺序,涟漪距离也在该序空间算)。**按 PCB 原始数据填写**，数据在文件
    底部注释；键行 bit 序已上板确认 D7→D0（key 的 bit 号=D 脚号）。2026-12-03 SPI
    模式修正后回填为原始数据（此前"级联错位一格"的改法是错的），见"下一步"第 2 条
  - 效果由 led_rgb_display_app.c 的 set_* 几行决定（2026-12-03 用户在试涟漪，已确认正常）。
    CHASE 已从诊断工具转正为正式灯效：60ms/颗沿 LED_SEQ 蛇形行进（改间隔调
    LED_EFFECT_CHASE_TICKS）；雨滴改为矩阵内随机落点（引擎内置 xorshift16，纯帧生成器
    不碰 libc，种子在 init 里固定）
  - 新增 led_effect_set_speed(percent, 0~100 与亮度同款, uint8_t)：全局时间轴缩放（Q8
    speed255，256=1.0x），百分比=默认速度的百分比，100% 与原默认逐项相等，下限夹 20%
    （0.2 倍）；呼吸/涟漪/雨滴/流水统一变慢，按键亮无时序不受影响。App 里先写死
    LED_EFFECT_SPEED_DEFAULT，后期接键位组合/串口命令时改调 setter
- **按键通道（2026-11-27 重做，2026-12-01 上板通过）**：key_scan 1kHz 扫描（1ms 周期 = RTOS 节拍
  允许的下限，上限推导标注在 Component/74hc165/74hc165.c）+ 逐键按时间消抖 5ms
  （2026-11-30 由 20ms 调低对齐 QMK 默认；若某键重复触发 = 该轴抖动 >5ms，
  上调 KEY_DEBOUNCE_MS 或换轴）
  → 发布 key_state 位图（Apps/key_scan_app/key_state.h，uint32_t word[]，24 键占 1 字）
  → 各业务方按自己的周期读、和上次读到的对比出边沿（现只有 rgb 任务 20ms 读，
  它顺带在状态变化时打印 `[KEY] xx xx xx`）。key_event.h 事件队列已删除。
  归一化只有一步：raw XOR KEY_IDLE_LEVEL_BITMAP。空闲值 = 各片不被按下时 SPI 读回的
  原始字节 {0x00,0xFF,0x00}（raw 域，chip1 的 FF 就是 Q7' 错接造成的反相），原来的
  "奇数片取反"补偿步已删除，由表吸收。发布的永远是校正+消抖后的按键状态，
  SPI 原始字节不出扫描任务
- **硬件验证**：
  - 按键 1kHz 扫描 + 5ms 消抖 + key_state 位图 + 空闲值表 ✓（2026-12-01 用户上板确认）
  - **WS2812 灯效链路 ✓（2026-08-17 首灯红色点亮；2026-12-03 SPI 改模式1 后 LED1 也亮，
    用户上板确认）**：SPI3@2.625MHz 模式1/4bit编码/GRB序/DMA+ISR路由/RESET锁存
    全链路过真实芯片。组件 Component/ws2812_led
  - led_effect_layout ✓（2026-12-03 涟漪模式上板验证：按任意键涟漪从脚下那颗灯出发，
    KEY_TO_LED_MAP 正确；蛇形流水+涟漪几何确认 LED_SEQ）
  - 未做：单次读取耗时（74hc165.c 注释里的 20~30us）未用示波器实测
- **架构**：审查清单全部清零，三路 SPI 接入模式（KEY_SCAN/WS2812）已实战两例
- 本文件是进度+决策中枢；架构规则看 CLAUDE.md（自动加载）；
  CMake/CCMRAM 深层知识看本目录两个 reference 文件

## 新器件/驱动开发 SOP（入口指针，详细规则以源头为准）
1. 架构约定与惯例 → `CLAUDE.md`（配置表模式、预填描述符、事务锁、优先级登记）
2. SPI 设备三步接入法 → `Bsp/stm32f4/spi/bsp_spi.c` 头注释
3. 照抄范例 → SPI：`bsp_spi.c` 的 `spi_hw_config_t`；器件：`Component/74hc165/74hc165.h`
4. 新任务三件事：优先级进 `Apps/common/app_common_def.h`、源文件手动加
   `Apps/CMakeLists.txt`、（如有钩子）进 `Apps/common/app_hooks.c`

---

# 历史进度归档（截至 2026-08-16，P0~P3 全部完成）

## P0~P2（2026-06-09/10 完成）
- P0 全部、P1 除 FIX-08（用户跳过）、P2 大部分：见 `doc/project/architecture-fix-plan-20260609.md`

## P3（2026-08-16 收尾）
- FIX-27: 已确认 bsp_systick.c 无 u8/u16/u32 残留（无需改）
- FIX-28: HardFault 打印 HFSR/CFSR/MMFAR/BFAR/LR（已完成）
- FIX-29: FreeRTOS 堆 48KB 放 CCMRAM（commit 86a8562）
- FIX-30: 链接脚本 /DISCARD/ 已移除（.ld 内有注释说明）
- FIX-31: L1~L7、L9、L11 已完成；L8 接受现状（GPIO_TOGGLE 留在状态枚举）；
  L10（log 层）、L12（hc165_init 7 参数重构）有意推迟
- L3: 任务优先级宏移入 key_scan_app.h / led_status_app.h，app_init.c 引用宏
- L5: 任务头文件瘦身（删 queue.h/semphr.h/bsp_interface.h，.c 自行 include）
- L6: 全部 CMakeLists 弃用 aux_source_directory，显式列源文件
- L7: usart_send_string/send_array 参数加 const
- L9: led_init/hc165_init 返回 bsp_status_e，调用方 configASSERT

## 硬件相关（未提交/待硬件确认）
- Q7' 错接（上一片的反相输出接到下一片 SER，chip1 读数整体反相）**不再单独补偿**：
  由 KEY_IDLE_LEVEL_BITMAP 吸收。板子改 Q7->SER 后，把表里 chip1 的空闲值
  0xFF 改成 0x00（key_scan_app.c 注释里有 TODO）
- KEY_IDLE_LEVEL_BITMAP {0x00, 0xFF, 0x00} = 各片不被按下时 SPI 读回的原始字节
  （2026-12-01 上板验证通过）。语义是"空闲状态"不是"按下电平"：读数 XOR 空闲值 = 按下
- **待确认 HC165 供电电压**：SPI 时钟 21MHz。手册（TI SN74HC165）只在 2V/4.5V/6V
  三点给保证值，全温 fCLK 上限 5/25/29MHz。5V 供电有余量；3.3V 供电则没有保证值
  （典型芯片能跑，旧版已上板通过）。求稳可把 bsp_spi.c 的分频改成 _4 = 10.5MHz，
  移位时间 1.14us 变 2.3us，对 1kHz 扫描没有影响
- doc/project/硬件待修改.txt 记录硬件待改事项

## 2026-08-16 Opus 复审 + P1 修复（同日完成）
- Opus 全局架构复审结论：健康度 8/10，无 P0，技术债集中在错误路径/扩展路径
- P1 已全部修复：
  - P1-1: configASSERT -> 真函数 vAssertCalled（app_hooks.c），打印后关中断停车；
    FreeRTOSConfig.h 不再 include stdio.h
  - P1-2: SPI DMA 使能 TE 中断（DMA_IT_TC|DMA_IT_TE），cleanup 对称关闭+清标志，
    KEY_SCAN_SPI_RX_DMA_IT_TE 宏进 bsp_spi.h
  - P1-3: DMA 超时 -> cleanup **之后**排空信号量陈旧令牌（关键：cleanup 前排空
    关不死竞态窗口，用户指出后修正方案）
  - P1-4: g_spi_dma_sync_ptr 单例 -> s_spi_dma_sync_ptrs[SPI_ID_MAX] 按 id 索引；
    bsp_spi_dma_isr_handler(spi_id_e id) 带 id 路由；Bsp_ISR 链接 bsp_common_interface
  - P1-5: USART 4 处忙等加 USART_TIME_OUT（bsp_usart.h），inner send_byte 检查返回值
  - P2-9: app_common_def.h 的 FromISR 优先级注释纠错（正确规则：NVIC 数值 0~4
    禁止调 FromISR，DMA 中断 6 合法）
  - P2-10: 核实为误报（Core/src 实际就是小写，Linux 构建无碍）
- P2 待办（2026-08-16 已做 P2-6/7/8，仅剩 P2-11 用户考虑中）：
  - P2-6+7 已完成：bsp_spi.c V3.0 重构为 spi_hw_config_t 配置描述符表
    （照 FIX-15 USART 模式），7 处 switch-case 收敛为查表；方向校验死代码删除
    （stm32f4_spi_base_config 数组一并移除）。新增 SPI 设备三步：bsp_spi.h 加宏
    + s_spi_cfg[] 加一行 + isr 路由加一条
  - P2-8 已完成：usart_ops_t 加 usart_receive_byte（轮询+超时）；协议级 RX
    （IDLE+DMA + rx_notify 注入，照 spi_dma_sync_t 模式）已在接口头注释占位，
    蓝牙/指纹协议开发时实现
  - P2-11 已完成（2026-08-16）：hc165 + led 统一改"预填描述符"构造
    （C99 指定初始化器预填 struct，init 只做校验+硬件 init）；bsp_lock_t
    事务互斥类型已落 Bsp/common，hc165_t.lock 字段就位（当前 NULL，出现
    第二个总线消费者时 Apps 创建互斥量注入同一实例即可）；hc165_read/
    read_polling 已包事务锁（无锁时零开销直通）。惯例已写入 CLAUDE.md
    （含"出现运行时状态升级为 cfg 结构体"的判据）
  - **Opus 审查清单至此全部清零（P0~P3 + P1 + P2 全部完成）**
- 同 SPI 多任务互斥设计已定（用户确认方向）：Apps 创建互斥量 -> 注入 Component
  （hc165_t 加 mutex 字段包住整个器件事务），BSP 不掺和；等出现第二个消费者时实现

## 2026-08-16 会话补充（P3 收尾后的结构调整）
- 新建 `Apps/common/`：`app_common_def.h`（任务优先级集中定义，对应 bsp_common_def.h 命名）
  + `app_hooks.c`（FreeRTOS 应用钩子统一放这，勿散落到任务文件）
- `vApplicationStackOverflowHook` 从 app_init.c 移到 app_hooks.c
  -> 触发归档提取时机陷阱，用 `App_Hooks` OBJECT 库注入 elf 解决
  （详见 reference-cmake-linking.md 的实战记录）
- 任务头文件已瘦身为纯函数声明；.c 自行 include FreeRTOS/bsp 头
- 新增任务时：优先级登记到 app_common_def.h；新钩子加到 app_hooks.c；
  源文件手动加进 Apps/CMakeLists.txt 的 App_Task_Src

## 编译状态（2026-08-16 终版，P2-11 后）
- 零错误零警告，Flash: 33272 B (6.35%)，RAM: 3280 B (2.50%)，CCMRAM: 48KB/64KB（堆）

## 会话零散决策（2026-08-16，已固化到代码注释/CLAUDE.md，此处仅索引）
- 74HC165 PL 低电平 80ns 规格：间接调用开销(150~600ns)裕量充足，不加延时；
  失效条件（改直接 BSRR 写/换平台）已注释在 74hc165.c
- GPIO/DMA 时钟使能故意不进 spi_hw_config_t：F4 全家族焊死 AHB1 无设备差异，
  配置表只放"随设备变"的字段；SPI 本体 APB1/APB2 差异已由 base_clk_cmd 覆盖

## 节拍设计定稿（2026-08-17，写效果引擎时直接引用）
- **灯效刷新 20ms（50Hz）**：涟漪需 ≥30fps 才成动画（10Hz 只有 3~5 帧，否决），
  与 QMK 主流（30~60fps）对齐；SPI 占空比 22.5%，CPU 占用≈0（DMA 期间任务睡信号量）
- **按键扫描 1ms（1kHz）**：QMK 同款，人手按键沿 5~10ms，1kHz+20ms 消抖窗标准配置
  （2026-11-27 代码已改到 1ms。消抖按**时间**算 KEY_DEBOUNCE_MS=5（2026-11-30 由 20 调低）、
  逐键独立，不能按扫描次数算，否则周期一变消抖窗跟着变；想调按键延迟只改这一个宏）
- **1kHz 是现行方案的上限**：vTaskDelayUntil 最小延时 1 tick；单次读取估 20~30us
  （按 -O0 反汇编估算，未实测；实测看 CS 引脚 PB12 的低电平脉宽和间隔）。
  再高要改成硬件定时器触发扫描
- **实际编译是 -O0**：run.sh 的 `--config Release` 对 Ninja 无效（2026-12-03 已删该
  参数），CMakeLists 兜底 Debug。软件耗时都按 -O0 估；要 Release 加
  -DCMAKE_BUILD_TYPE=Release
- **两路 DMA1 并发无冲突**：stream 按字节仲裁（单次搬运 ~20ns @168MHz 总线矩阵），
  LED 流每 3us 才要一字节，总带宽占用 <0.2%，不需要任何同步措施
- **on-change 发送**：静态帧跳过 ws2812_led_write（WS2812 有锁存，不发 RESET 保持），
  已实现：led_effect_tick 返回 false 就不发

## 后续功能路线图（2026-11-26 定稿优先级）
产品形态：**键盘**（24键 74HC165 + 18灯 WS2812 + 编码器 + OLED + 指纹 + 蓝牙）。
优先级从高到低（用户 2026-11-26 排序）：
1. **USB（第一要务，键盘核心）**：HID 键盘设备；是否做复合设备（HID+CDC 调试口）待定；
   全新 BSP 驱动域（时钟/引脚/中断路由），无现成 SOP 可照抄，启动时先定接入边界；
   **按键通道已定（2026-11-27）**：共享状态位图 key_state，扫描任务单发布、各业务方
   按周期读。HID 侧三条约定：读取间隔不长于扫描周期 1ms（否则漏中间状态、分不出
   先后）；依赖先后顺序/时长的逻辑（分层、长按、组合键）只放 HID 一处；快照存物理
   键位，FN 分层翻译在 HID 侧，不进扫描任务。HID 的触发方式（每 1ms 读 vs 扫描任务
   变化时给通知）到时再定
2. **旋钮编码器**（新登记硬件）：AB 相 + 按压键；候选方案 STM32 定时器编码器模式
   （硬件计数零 CPU）vs EXTI+软件解码；按压键并入 key_state 位图（键号从 24 起，
   改 KEY_STATE_KEY_NUM）；旋转量是累加计数不是状态位，照 key_state 的单发布/多读取
   另做一份
3. **OLED + LVGL**：LVGL 带入渲染缓冲/flush 回调接到显示总线、tick 心跳任务；
   OLED 总线类型待确认 SPI/I2C；LVGL 耗 RAM/Flash 需评估 CCMRAM 余量——当前堆占 48KB/64KB；
   顺带做：hc165 读错误码上屏（key_scan_app.c 读失败分支里有用户留的 TODO）
4. **指纹**：串口协议设备 → 触发既有待办：usart 协议级 RX，IDLE+DMA+rx_notify 注入，
   模式见 bsp_usart.h 接口头注释
5. **蓝牙**：同为串口协议设备，与指纹共享 usart 协议级 RX 机制
注：④⑤与"触发式待办"里的 usart RX 同源，做一次机制两个设备受益；
LVGL 是首个带"显示回调 + 周期 tick"的组件，接入时参考 ws2812 的"纯写器件 + 任务驱动"模式。

## 下一步（2026-12-03 起）
1. **USB HID 键盘（下一任务；用户首次做 USB，预留充足时间）**：路线图第 1 条已定
   接口约定（共享 key_state 位图；HID 读取间隔 ≤1ms；分层/长按/组合键逻辑只放
   HID 一处；快照存物理键位，FN 翻译在 HID 侧）。启动三件事：
   - 查原理图：USB 座接哪个 OTG（F405 有 FS/HS 两个，键盘大概率 OTG_FS 内置 PHY，
     引脚 PA11/PA12）、VBUS 检测和 D+ 上拉怎么处理
   - 定库：SPL 配套的 ST 官方 USB OTG Device 库（含 HID class 例程）vs 自写最小 HID。
     用户没做过 USB，建议先照官方例程跑通建立认知（枚举/描述符/端点/中断模型），
     再谈怎么塞进 BSP 分层
   - 定接入边界：全新驱动域（时钟/引脚/中断路由），无现成 SOP 可抄；中断进 Bsp_ISR，
     Bsp_Driver 不依赖 FreeRTOS 的规则照旧（同步机制照 spi_dma_sync_t 注入模式）
2. **灯链已收口（2026-12-03）**：LED1 不亮根因 = SPI 驱动 CPHA 写死 1Edge（模式0 下
   帧首码元非标准位宽，第一颗灯整帧放行、下游多一个 '0' 码），已修成描述符逐路配置
   （WS2812 模式1 / 74HC165 模式0）；layout 表按 PCB 原始数据回填，涟漪上板验证通过。
   - 教训：板子现象和用户硬件数据矛盾时，先查驱动时序，别推翻用户的表；
     手填表后必须用 objdump 对一遍字节
   - 佐证资料（带示波器截图）：innomatic.home.blog/2018/12/24/ws2812sk6812-control-with-spi-and-dma
3. **控制接口接线**：set_mode/set_color/set_brightness/set_speed 已预留，接键位组合
   （如 FN+数字切色、长按调亮度——键位语义待定）
4. 硬件遗留：板子改 Q7->SER 后改 KEY_IDLE_LEVEL_BITMAP 的 chip1 值（见"硬件相关"）；
   确认 HC165 供电电压；有示波器的话实测一次 CS(PB12) 低电平脉宽，替换 74hc165.c
   注释里 20~30us 的估算
5. 触发式待办：新 SPI 设备三步接入法（见 bsp_spi.c 头注释）；
   usart 协议级 RX（IDLE+DMA+rx_notify 注入）在蓝牙/指纹开发时实现；
   **组件需要多实例**（如通用按键矩阵驱动多组 74HC165）→ 套虚表/实例分离
   +create/destroy 模板，见 doc/knowledge/c-oop-static-vs-dynamic.md（BSP 层保持
   const 注册表不动）
6. 烧录提示：openocd 的 flash 配置已含 connect_assert_srst + 1MHz（排查
   "init mode failed"时加的，事实证明是杜邦线松了，配置留着无害）

## Why: 确保下次对话直接知道修复进度，避免重复检查。
## How to apply: 审查修复全部完成；下次会话从"下一步"清单或新需求继续。
