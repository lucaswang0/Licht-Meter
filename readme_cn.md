# Licht-Meter 光谱传感器

一款便携式光谱传感器，支持实时数据传输与记录，用于测量光的组成和 PPFD（光合有效辐射）。

## 硬件要求

### 组件
- **MCU**：ESP32-S3 DevKitC-1（模块 N16R8：16 MB Flash，8 MB PSRAM）
- **传感器**：AS7341-V2（10 通道光谱传感器，I2C）
- **显示屏**：GMT020-02（ST7789，240x320px，竖屏）
- **按键**：3x 瞬时开关（按钮）
- **连接**：Micro-USB，用于供电和数据传输

### 引脚分配

#### I2C（传感器通信）
- **SDA**：GPIO1
- **SCL**：GPIO2

#### SPI（显示屏）
- **SCLK**：GPIO21
- **MOSI**：GPIO47
- **RST**：GPIO45
- **DC**：GPIO40
- **CS**：GPIO41
- **BL**：GPIO42（背光，代码中固定为高电平）

#### 按键
- **BTN_FREEZE**（暂停）：GPIO39
- **BTN_MODE**（模式）：GPIO38
- **BTN_LOG**（保存）：GPIO0

#### 供电
- **GND**：GND
- **3.3V**：3V3
- **背光**：GPIO42，在 `setup()` 中于引脚 JTAG 复位之后置为高电平
  （在 S3 上 GPIO39-42 是 JTAG 引脚 MTCK/MTDO/MTDI/MTMS）

#### 显示方向
- `tft.setRotation(2)` 确定朝向，随后额外向 MADCTL 写入 MX 位（`0x40`），
  以实现图像水平镜像。若需垂直镜像，则改为设置 MY 位（`0x80`）。

## 接线图

```
ESP32-S3              AS7341-V2
├─ GPIO1 (SDA) ────── SDA
├─ GPIO2 (SCL) ────── SCL
└─ GND ────────────── GND

ESP32-S3              GMT020-02 (ST7789)
├─ GPIO21 (SCLK) ──── SCLK
├─ GPIO47 (MOSI) ──── MOSI
├─ GPIO45 (RST) ───── RST
├─ GPIO40 (DC) ────── DC
├─ GPIO41 (CS) ────── CS
├─ GPIO42 (BL) ────── BL
├─ 3.3V ───────────── VCC
└─ GND ────────────── GND

ESP32-S3              按键
├─ GPIO39 ──── 按键 FREEZE（接 GND）
├─ GPIO38 ──── 按键 MODE（接 GND）
├─ GPIO0 ───── 按键 LOG（接 GND）
└─ GND ────── 按键 GND（所有按键）
```

## 功能与操作

### 显示模式

界面遵循布局参考图 `file.png`：黑色背景、细线、大号白色数值上方的小号灰色标签，
每个屏幕使用一种强调色（植物光照 = 绿色，光谱 = 蓝色，通道 = 琥珀色）。4 个界面
采用卡片式布局（左右分栏 + 竖细线）。文案刻意保持简短，以便在 240 px 宽度下清晰可读；
CCT、Duv、Ra、R1-R14 等需要完整 SPD 的参数不做显示（AS7341 的 8 个宽带通道无法提供）。

#### 1. Plant Light（默认）
- **PPFD**：光合有效辐射（0-1000 μmol/m²/s），作为主数值
- **R/FR**：F7（630 nm）/ F8（680 nm）的比值
- **PEAK / CENTROID**：原始值最高的通道，以及光谱重心（nm）
- **BLUE / RED**：蓝色（F1-F3）和红色（F7-F8）通道的百分比占比
- **CLEAR / NIR**：宽带通道和 ~910 nm 通道的原始值
- **PPFD SCALE**：0-1000 μmol/m²/s 的条形刻度
- **PAUSE / SAT**：状态标签（暂停已激活、传感器饱和）
- **页脚**：传感器状态

#### 2. Spectrum
- **PEAK / CENTROID**：峰值波长和光谱重心
- **SATURATED**：饱和警告（YES/NO）
- **SPD %**：8 个通道的光谱曲线，带 0/50/100 网格线，
  以及 415/555/680 nm 的坐标轴标注
- **色带**：8 个通道从 415 到 680 nm 的渐变色带
- **F1-F8**：相对于最强通道的百分比数值

#### 3. Channels
- **F1-F8**：原始值（counts），以 4x2 网格显示，每项含波长和百分比占比
- **CLEAR / NIR / LOG**：宽带通道、NIR 通道，以及已保存的数据条数
- **页脚**：饱和阈值（SAT LIMIT）

#### 4. Pro Data
- **PEAK / CENTROID**：峰值波长与光谱重心（nm）
- **BLUE / RED**：蓝（415-480 nm）、红（630-680 nm）占比
- **R/FR / R:B**：630/680 nm 比值与红蓝比
- **CLEAR / NIR**：宽带通道与 NIR 通道原始值
- **SAT LIMIT**：由 ATIME/ASTEP 计算出的饱和阈值
- **说明**：CCT、Duv、Ra、R1-R14 需要 5 nm 级完整 SPD，AS7341 无法提供，故不显示

### 按键及其功能

#### BTN_FREEZE（GPIO39）- 暂停
- **短按**：开启/关闭暂停
- **效果**：状态显示 "PAUSE"（琥珀色），显示内容不再刷新
- **说明**：暂停激活期间无法切换模式
- **所有模式可用**：是

#### BTN_MODE（GPIO38）- 切换模式
- **短按**：在 Plant Light、Spectrum、Channels 和 Pro Data 之间循环切换
- **效果**：显示屏立即绘制下一个界面
- **说明**：仅在暂停未激活时有效

#### BTN_LOG（GPIO0）- 保存数据
- **短按**：将当前测量值保存到 Flash
- **反馈**：显示屏上的计数器 "LOG n/1000"（Plant-Light 和 Channels 视图）及串口输出
- **容量**：最多可保存 1000 条数据
- **存储**：使用 75% 的可用 Flash 空间

## 数据记录与传输

### 存储
- **容量**：最多 1000 条测量数据
- **每条**：约 32 字节（时间戳 + 8 个通道 + 计算值）
- **存储位置**：通过 NVS（Non-Volatile Storage）存储在 Flash 中

### 数据结构
```json
{
  "t": 120,           // 自启动以来的时间戳（秒）
  "p": 45.5,          // PPFD (umol/m2/s)
  "r": 1.23,          // R:B 比值
  "b": 35,            // 蓝色占比 (%)
  "a": 42,            // 红色占比 (%)
  "s": false,         // 饱和状态 (1=是, 0=否)
  "f": [22, 99, 76, 147, 213, 250, 205, 75]  // F1-F8 原始值
}
```

### USB 命令

连接参数：**115200 波特率，8N1**

#### LOG
- **命令**：`LOG`
- **效果**：传输所有已保存的数据记录
- **输出**：JSON 格式，并附带字段说明

#### STATS
- **命令**：`STATS`
- **效果**：显示存储统计信息
- **输出**：已保存条数和占用率

#### CLEAR
- **命令**：`CLEAR`
- **效果**：删除所有数据记录
- **注意**：该操作无法撤销！

#### HELP
- **命令**：`HELP`
- **效果**：显示所有可用命令

## 启动行为

开机时：
1. 串口输出说明信息
2. 初始化 AS7341 传感器
3. 显示记录统计信息
4. 显示 Plant-Light 视图（准备首次测量）

## 传感器校准与参数

- **积分时间（ATIME）**：35（100ms）
- **增益（Gain）**：1X
- **采样步数（ASTEP）**：999
- **刷新延迟**：每两次测量之间约 1 秒
- **暗电流阈值**：100（低于 100 的值视为 "无光"）

## PPFD 计算

采用多元线性回归，依据：
- Rahman et al. (2025)
- DOI: 10.20944/preprints202504.1750.v1
- 针对以下配置校准：GAIN_1X，100ms 积分时间
- R²：0.9998

## 故障排除

### 显示屏无显示
- 检查 USB 供电
- 检查显示屏线缆（SPI 连接）
- 检查代码中的引脚定义

### 传感器未被识别
- 检查 I2C 线缆（SDA/SCL）
- 检查传感器地址（默认：0x39）
- 在串口监视器中检查是否出现 "AS7341: 未找到" 提示

### 按键无响应
- 增大消抖时间（当前为 200ms）
- 检查与 GND 的连接
- 检查 GPIO 引脚

### 存储已满
- 使用 `LOG` 命令传输数据
- 使用 `CLEAR` 命令删除旧数据

## 光谱分析与可视化

### 光谱图表工具
`html/` 目录中有一个用于光谱数据可视化的交互式网页工具。

**文件**：`spektrum_chart.html`

**功能**：
- 可视化最多 8 个光谱通道（415nm - 680nm）
- 依据波长进行物理上正确的颜色编码
- 可同时对比多组测量数据
- 实时编辑：可调整名称、颜色和数值
- 支持深色模式
- 响应式设计（桌面/平板/手机）

**使用方法**：
1. 在浏览器中打开 `html/spektrum_chart.html`
2. 以逗号分隔输入你的测量值（例如 "22,69,58,125,194,277,212,96"）
3. 调整数据系列的名称和颜色
4. 使用 "+ 数据系列" 对比多组测量数据

**从设备导入数据**：
1. 通过 USB 连接 ESP32
2. 打开串口终端（115200 波特率）
3. 输入 `LOG` 获取所有已保存的数据
4. 输出为 JSON 格式
5. 从每个 JSON 对象中提取 "f" 值（光谱通道 F1-F8）
6. 以逗号分隔将数值填入 HTML 工具

**JSON 转数据的示例**：
```json
{"t":120,"p":45.5,"r":1.23,"b":35,"a":42,"s":false,"f":[22,69,58,125,194,277,212,96]}
```
→ 填入数值：`22,69,58,125,194,277,212,96`

## 固件安装

### 方案 1：Web 刷写工具（简单 - 无需下载！）

1. **打开 ESP32 Webflasher**：https://espressif.github.io/esptool-js/
2. **下载固件**：
   - 使用 PlatformIO 自行编译（方案 2）
   - 或等待首个带有预编译 `firmware.bin` 的 [Release](../../releases)
3. **连接设备**：
   - 通过 USB 线将 ESP32-S3 连接到电脑
   - 选择串口（COM...）
4. **刷写**：
   - 点击 "Choose file" 并选择 `firmware.bin`
   - 点击 "Program"
   - 等待显示 "Done"
5. **完成！** 设备将自动启动

**优点**：在浏览器中即可完成，无需任何环境配置

### 方案 2：PlatformIO（开发者）

**所需库**：
- Adafruit AS7341 (@^1.2.2)
- Adafruit GFX Library (@^1.12.1)
- Adafruit ST7735/ST7789 Library (@^1.11.0)
- ArduinoJson (@^6.21.0)

**安装与上传**：
```bash
# 安装 PlatformIO IDE
# https://platformio.org/

# 克隆项目
git clone git@github.com:lucaswang0/Licht-Meter.git
cd Licht-Meter

# 编译并上传
platformio run -t upload -e esp32s3_devkitc_1
```

## 生成二进制文件

为 Web 刷写工具生成二进制文件：

```bash
platformio run -e esp32s3_devkitc_1
```

生成的二进制文件位于：
```
.pio/build/esp32s3_devkitc_1/firmware.bin
```

该文件可直接用于 [ESP32 Webflasher](https://espressif.github.io/esptool-js/)。

## 许可证

本项目采用 **MIT 许可证** - 详见 [LICENSE](LICENSE) 文件。

简要说明：你可以自由使用、修改和分发此代码。请保留许可证和作者信息。

## 作者与贡献

本项目作为便携式光谱传感器开发，用于温室和人工光照场景下的光组成测量。

**欢迎贡献！** 相关规范请参见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 参考资料

- **PPFD 计算**：Rahman et al. (2025)，DOI: 10.20944/preprints202504.1750.v1
- **AS7341 传感器**：https://www.ams.com/as7341
- **ESP32-S3**：https://www.espressif.com/
- **Chart.js**：https://www.chartjs.org/
