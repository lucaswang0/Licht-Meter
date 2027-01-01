#include <Arduino.h>
#include "driver/gpio.h"
#include <Wire.h>
#include "Adafruit_AS7341.h"
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include "cn_font.h"   // 中文点阵子集（由 tools/gen_cn_font.py 生成）

// === 引脚定义 (ESP32-S3 N16R8) ===
const int I2C_SDA = 1;
const int I2C_SCL = 2;

#define TFT_SCLK    21
#define TFT_MOSI    47
#define TFT_RST     45
#define TFT_DC       40
#define TFT_CS       41
#define TFT_BL       42   // 显示屏背光

#define BTN_FREEZE   39
#define BTN_MODE     38
#define BTN_LOG      0

// === 显示方向 ===
// 横屏 320x240 / 320x170（由 LCD_320X170 开关选择，见下方画布定义）。
// 旋转档位与 MADCTL 一起决定最终朝向；面板装配方向与常规相反，
// 因此额外做了一次镜像（竖屏布局时同样如此）。
// BGR 位不能省：实测该面板为 BGR 顺序，去掉后红蓝会互换。
// 0x08 即 MADCTL 的 BGR 位（Adafruit 只定义了 RGB=0x00，没有 BGR 宏）。
const uint8_t LANDSCAPE_ROT    = 1;
const uint8_t LANDSCAPE_MADCTL = ST77XX_MADCTL_MX | ST77XX_MADCTL_MY |
                                 ST77XX_MADCTL_MV | 0x08;

// === 对象 ===
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
Adafruit_AS7341 as7341;

// === 显示屏配色 (RGB565) ===
// 近黑背景、细线分隔、每个屏幕一种强调色 -- 遵循 file.webp 中的参考布局：
// 小号灰色标签位于大号白色数值上方。
const uint16_t COL_BG    = 0x0000;
const uint16_t COL_LINE  = 0x2145;  // #24282B 细线
const uint16_t COL_MUTED = 0x8C92;  // #8A9096 标签
const uint16_t COL_DIM   = 0x5B0C;  // #5A6066 页脚
const uint16_t COL_WHITE = 0xFFFF;
const uint16_t COL_MINT  = 0x5F13;  // #5FE39B 植物强调色
const uint16_t COL_AMBER = 0xF58A;  // #F2B356 状态 / 警告
const uint16_t COL_SKY   = 0x7DDE;  // #7FB8F0 光谱强调色
const uint16_t COL_RED   = 0xF2AB;  // #F2555A 饱和

// F1..F8 各通道颜色：紫 -> 深红，与参考图中的 SPD 渐变一致
const uint16_t CH_COLOR[8] = {0x8ADC, 0x2B5C, 0x2619, 0x4E4B, 0xBE47, 0xF447, 0xD9A7, 0xB105};

// 标题栏图标全部由直线绘制：不使用图标字体，也不占用 Flash 位图
enum IconId : uint8_t { ICON_LEAF, ICON_WAVE, ICON_BARS, ICON_TRIANGLE, ICON_FLICKER };

// 用一块全屏画布替代直接刷屏（320x240 约 153 KB，320x170 约 109 KB），
// 每个界面都在一处合成后一次性刷屏。
//
// 面板分辨率由编译开关选择：默认 320x240（2.0"/2.4"），
// 定义 -DLCD_320X170 后改用 320x170（1.9"），见 platformio.ini 的两个 env。
// 横屏高度与面板竖屏宽度数值相同，tft.init() 也复用 PANEL_W。
#ifdef LCD_320X170
const int PANEL_W = 170;
#else
const int PANEL_W = 240;
#endif
const int SCR_W = 320;
const int SCR_H = PANEL_W;
GFXcanvas16 canvas(SCR_W, SCR_H);

// === 传感器配置 ===
const as7341_color_channel_t CH_ENUM[8] = {
  AS7341_CHANNEL_415nm_F1, AS7341_CHANNEL_445nm_F2,
  AS7341_CHANNEL_480nm_F3, AS7341_CHANNEL_515nm_F4,
  AS7341_CHANNEL_555nm_F5, AS7341_CHANNEL_590nm_F6,
  AS7341_CHANNEL_630nm_F7, AS7341_CHANNEL_680nm_F8,
};

// === PPFD 计算的 MLR 系数（现仅作对照值，见日志中的 "m"）===
// Rahman et al. (2025), doi:10.20944/preprints202504.1750.v1, Table 6
// GAIN_1X, ATIME=35, ASTEP=999 (100ms), R2=0.9998
// 注意：该模型含有负权重 (F1,F2,F6) -- 对于与训练灯谱不相似的光谱，结果会明显偏差
// （例如在相同通道总和/Clear 下，更多白/蓝、更少红，PPFD 会偏低约 32%）。
// 因此主数值已改用下面的物理模型，这里只保留作日志中的对照值 ("m")。
const float MLR_B0  = -1.83008f;
const float MLR_B[8] = {
  -0.10893f, -0.19323f,  0.149401f, 0.234282f,
   0.019283f, -0.162300f, 0.133297f, 0.087622f,
};

// === 物理 PPFD 模型（取代 MLR 成为主数值）===
// ppfd = K_CAL * Sum(K[i] * ch[i])，所有 K[i] > 0（纯粹累加真实光子数，
// 不再使用带交互项/负权重的回归拟合）。
//
// 每个通道的推导：
//   1) 原始值 [counts] -> 通道辐照度 [uW/cm^2]，通过数据手册中的响应度
//      （见下方 AS7341_REF_RESPONSIVITY）换算：由参考条件 (AGAIN=64x, tint=27.8ms)
//      线性缩放至我们实际使用的设置 (AGAIN=1x, tint=(ATIME+1)*(ASTEP+1)*2.78us)。
//      增益档位的线性关系在数据手册中已由 "Gain ratio" 表确认
//      （例如 AGAIN=1x/64x ~= 1/64 = 0.015625，实测典型值 0.016）-- 该缩放
//      并非臆造，而是直接由数据手册推导得出。
//   2) 辐照度 [W/m^2] -> 光子通量 [光子/s/m^2]，通过各通道中心波长处的
//      光子能量 E = h*c/lambda 换算。
//   3) 光子通量 -> PPFD [umol/m^2/s]，通过阿伏伽德罗常数换算
//      （1 umol = 6.022e17 个粒子）。
//
// 响应度/中心波长/FWHM 来源：ams AS7341 数据手册 DS000504 v3-00
// (2020-06-25)，第 6 章 "Optical Characteristics"，图 8-17（Re_F1...Re_F8，
// 均为 AGAIN=64x、tint=27.8ms、"暖白 2700K" LED、总辐照度 Ee=107.67uW/cm^2）。
//
// 重要前提（未杜撰数据手册数值，但必须在物理上说明）：Re_Fx 是用宽带 2700K
// 测试灯标定的，而非在 lambda_i 处单色标定 -- 因此通道带宽 (FWHM) 已隐含在
// Re_Fx 中（该灯只在滤光片带宽内产生信号）。若再乘一次 FWHM 等于重复计算带宽，
// 所以下方 FWHM_NM 仅作为数据手册数值记录，不进入 K[i] 的因子。
// 该数据手册未提供各通道真实的单色 Re 值（图 18/19 只有归一化光谱曲线，
// 无数据表）-- TODO：若日后具备单色标定条件（逻辑分析仪/参考设备），
// 在此用真实的 Re(lambda_i) 替换宽带近似值。
const float CENTER_WL_NM[8]  = { 415, 445, 480, 515, 555, 590, 630, 680 };
const float FWHM_NM[8]       = {  26,  30,  36,  39,  39,  40,  50,  52 };  // 仅作文档记录，见上
// REF_RESPONSIVITY[8] 是数据手册中的绝对计数值 Re_Fx -- 在具体测试辐照度
// REF_IRRADIANCE_UWCM2（2700K 测试灯总辐照 107.67 uW/cm^2）下测得，
// 并非"每 uW/cm^2 的 counts"！必须先除以 REF_IRRADIANCE_UWCM2 才能得到
// 真正的特征值（初版漏掉了这一步，导致 PPFD 偏小）。
const float REF_RESPONSIVITY[8] = { 55, 110, 210, 390, 590, 840, 1350, 1070 };  // counts，见上方推导
const float REF_IRRADIANCE_UWCM2 = 107.67f;  // Re_Fx 测量时测试灯的 Ee（图 8-15）
const float REF_GAIN_X      = 64.0f;   // 数据手册标定时的 AGAIN
const float REF_TINT_MS     = 27.8f;   // 数据手册标定时的积分时间
const float OUR_GAIN_X      = 1.0f;    // 对应 AS7341_GAIN_1X（见 setup()）

const double H_PLANCK = 6.62607015e-34;   // J*s
const double C_LIGHT  = 2.99792458e8;     // m/s
const double NA_UMOL  = 6.02214076e17;    // 每微摩尔粒子数 (1 umol = 1e-6 mol)

float K_PPFD[8];           // 运行时在 setup() 中计算，见 computePpfdWeights()
// 针对后续参考设备的校准系数 -- Re_Fx 本身来自宽带测试灯测量（无法逐通道做单色比对，
// 见上方前提），因此相对于真正的 PAR 参考仪表必然存在残余系统偏差 -- 一旦有实物
// 对比测量值，就在此对齐，而不是继续围绕数据手册推导猜测。
const float K_CAL = 0.0731f;

void computePpfdWeights() {
  float ourTintMs = (35 + 1) * (999 + 1) * 2.78f / 1000.0f;  // ATIME/ASTEP 与 setup() 中设置一致
  double scale = (OUR_GAIN_X / REF_GAIN_X) * (ourTintMs / REF_TINT_MS);
  for (int i = 0; i < 8; i++) {
    double rePerUwcm2Ref = REF_RESPONSIVITY[i] / REF_IRRADIANCE_UWCM2;  // 64x/27.8ms 下真实的 counts/uW/cm^2
    double reOurs    = rePerUwcm2Ref * scale;                      // 我们设置下的 counts 每 uW/cm^2
    double ePhotonJ  = H_PLANCK * C_LIGHT / (CENTER_WL_NM[i] * 1e-9);  // 每个光子的焦耳数
    // 0.01 = uW/cm^2 -> W/m^2 的换算（1 uW/cm^2 = 1e-6 W / 1e-4 m^2 = 1e-2 W/m^2）
    K_PPFD[i] = (float)(0.01 / (reOurs * ePhotonJ * NA_UMOL));
  }
}

// === 饱和检测 ===
// ADC 满量程 = (ATIME+1)*(ASTEP+1)，见 AS7341 数据手册 Equation 2 -- 在
// ATIME=35/ASTEP=999 时为 36*1000 = 36000，而不是 65535。原先固定的阈值 60000
// 因此永远无法达到（饱和检测实际失效）。SAT_FRACTION = 0.97 按要求设置，
// Clear 通道也一并检测（即使单个 F 通道不饱和，它也可能饱和，例如在很宽带的
// 白光下）。
const uint32_t ADC_MAX = (uint32_t)(35 + 1) * (999 + 1);
const float    SAT_FRACTION = 0.97f;
const uint32_t SAT_THRESHOLD = (uint32_t)(ADC_MAX * SAT_FRACTION);

const float PPFD_MAX = 1000.0f;
const unsigned long READ_INTERVAL_MS = 1000;
unsigned long lastRead = 0;

// === 暂停 / 屏幕状态 ===
bool frozen         = false;
static bool sensorOk = false;
enum ScreenId : uint8_t {
  SCREEN_PLANT = 0, SCREEN_SPECTRUM = 1, SCREEN_FLICKER = 2, SCREEN_CHANNELS = 3,
  SCREEN_PRO = 4, SCREEN_COUNT = 5
};
uint8_t screenIndex = SCREEN_PLANT;

// === 数据记录 ===
Preferences preferences;
const char* LOG_NAMESPACE = "lichtmeter";
const int MAX_RECORDS = 1000;

static uint16_t lastCh[8] = {0};
static uint16_t lastClear = 0;  // 宽带，无滤光片
static uint16_t lastNir   = 0;  // ~910nm
static float lastPpfd = 0.0f;
static float lastPpfdMlr = 0.0f;  // 旧的 MLR 计算，仅作对照值（见日志中的 "m"）
static uint8_t lastBluePct = 0;
static uint8_t lastRedPct = 0;
static bool lastSatStatus = false;
bool lastBtnState   = HIGH;
bool lastBtnMode    = HIGH;
unsigned long lastDebounceFreeze = 0;
unsigned long lastDebounceMod = 0;
float lastRb  = 0.0f;
bool  lastSat = false;

// 三个界面的缓存数值（绘制时只用这些，绝不直接取传感器调用结果）
static uint16_t lastPeakWl   = 0;
static float    lastCentroid = 0.0f;
static float    lastRfr      = 0.0f;
static int      logCount     = 0;

// === 频闪检测 ===
// FD 原始采样走 FIFO，由主机自己算频率（手册给出上限约 2 kHz）。
// 注意 FD 的 ADC 满量程约等于 FD_TIME（counts），增益过高（512x）会直接削顶，
// 波形被压成方波，pp 反而失真，所以这条路径必须带自动量程。
static float    lastFlickerFreq = 0.0f;   // 原始采样过零计数得到的频率 (Hz)
static float    lastFlickerRate = 0.0f;   // 实测采样率 (kSa/s)
static uint16_t lastFlickerPP = 0;        // 峰峰值 counts
static bool     lastFlickerValid = false; // pp 太小、算不出频率时为 false
static unsigned long lastFlicker = 0;
const unsigned long FLICKER_INTERVAL_MS = 3000;

const uint8_t  AS_ADDR         = 0x39;   // AS7341 默认 I2C 地址
const uint16_t FD_TIME_STEPS   = 216;    // 216 × 2.78 us ≈ 600 us/样本（约 1.67 kSa/s，奈奎斯特 833 Hz）
const int      FD_SAMPLE_COUNT = 128;    // FIFO 深度就是 128 个两字节样本
const uint16_t FD_MIN_PP       = 12;     // 峰峰值低于此值认为没有可测闪烁
const uint8_t  FD_GAIN_MAX_CODE = 10;    // 增益档位上限：512x
static uint8_t fdGainCode      = 6;      // 起始 32x，之后按削顶/过暗自动换挡
static uint16_t fdSamples[FD_SAMPLE_COUNT];
static uint16_t asNacks = 0;             // I2C 读写失败次数，用来确认 FD 模式是否在 NACK
static uint16_t fMin = 0, fMax = 0;      // 诊断用：一窗内的最小 / 最大值
static uint16_t fRises = 0, fGapSpread = 0;  // 诊断用：上升沿个数、相邻周期间隔的极差

// === 数据记录函数 ===

void logMeasurement(uint16_t* ch, float ppfd, float ppfdMlr, float rb, uint8_t bluePct, uint8_t redPct, bool sat,
                    uint16_t clearVal, uint16_t nirVal) {
  preferences.begin(LOG_NAMESPACE, false);
  int count = preferences.getInt("count", 0);

  if (count >= MAX_RECORDS) {
    Serial.println("存储已满 / Storage full!");
    preferences.end();
    return;
  }

  // 256 在加上 c/i 两个字段后已不够用 -- ArduinoJson 在内存不足时不会报错，
  // 而是序列化时静默丢掉 f[] 数组的最后一个元素（正是当初把容量调大的原因）。
  // 加上 "m" 后直接提到 512 而不是 384，避免下次再加字段时又不够。
  StaticJsonDocument<512> doc;
  doc["t"] = millis() / 1000;
  doc["p"] = ppfd;      // 物理模型（主数值，见 computePpfdWeights()）
  doc["m"] = ppfdMlr;   // 旧 MLR 计算，仅作对照值
  doc["r"] = rb;
  doc["b"] = bluePct;
  doc["a"] = redPct;
  doc["s"] = sat;
  doc["c"] = clearVal;
  doc["i"] = nirVal;  // 不用 "n" -- 该键在 Tools/spektrum_chart_named.html 中已表示测量名称
  for (int i = 0; i < 8; i++) {
    doc["f"][i] = ch[i];
  }

  String json;
  serializeJson(doc, json);
  preferences.putString(("r" + String(count)).c_str(), json);
  preferences.putInt("count", count + 1);
  preferences.end();

  Serial.println("已保存记录 / Record saved (" + String(count + 1) + "/" + String(MAX_RECORDS) + ")");
  logCount = count + 1;
}

void printStats() {
  preferences.begin(LOG_NAMESPACE, true);
  int count = preferences.getInt("count", 0);
  preferences.end();

  Serial.println("\n=== 存储统计 / Logging stats ===");
  Serial.println("已存记录 / Saved records: " + String(count) + "/" + String(MAX_RECORDS));
  Serial.println("可用空间 / Free space: " + String(MAX_RECORDS - count) + " / records");
  Serial.println("使用率 / Usage: " + String((count * 100) / MAX_RECORDS) + "%\n");
}

void transferData() {
  preferences.begin(LOG_NAMESPACE, true);
  int count = preferences.getInt("count", 0);

  Serial.println("\n=== 开始传输数据 / Transfer start ===");
  Serial.println("记录数 / Records:" + String(count));
  Serial.println("\n字段说明 / Field description:");
  Serial.println("  t  = 时间戳（秒，自启动） / Timestamp (s since boot)");
  Serial.println("  p  = PPFD (umol/m2/s)，物理模型 / physical model (responsivity + photon energy)");
  Serial.println("  m  = PPFD (umol/m2/s)，旧 MLR 计算（仅对照） / legacy MLR (reference only)");
  Serial.println("  r  = R:B 比值（红/蓝） / R:B ratio (red/blue)");
  Serial.println("  b  = 蓝色占比 (%) / Blue share (%)");
  Serial.println("  a  = 红色占比 (%) / Red share (%)");
  Serial.println("  s  = 饱和 (1=是, 0=否) / Saturation (1=yes, 0=no)");
  Serial.println("  c  = Clear（宽带，无滤光片） / Clear (broadband, unfiltered)");
  Serial.println("  i  = 近红外 / NIR (~910nm)");
  Serial.println("  f  = 光谱通道 / Spectrum channels [F1-415nm, F2-445nm, F3-480nm, F4-515nm, F5-555nm, F6-590nm, F7-630nm, F8-680nm]\n");

  for (int i = 0; i < count; i++) {
    String json = preferences.getString(("r" + String(i)).c_str(), "");
    Serial.println(json);
  }

  Serial.println("\n=== 传输结束 / Transfer end ===\n");
  preferences.end();
}

void clearData() {
  preferences.begin(LOG_NAMESPACE, false);
  preferences.clear();
  preferences.putInt("count", 0);
  preferences.end();
  logCount = 0;
  Serial.println("所有数据已删除 / All data cleared!");
  printStats();
}

void handleSerialCommands() {
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();

    if (cmd == "LOG") {
      transferData();
    } else if (cmd == "CLEAR") {
      clearData();
    } else if (cmd == "STATS") {
      printStats();
    } else if (cmd == "HELP") {
      Serial.println("\n=== 命令 / Commands ===");
      Serial.println("LOG   - 传输全部数据 / Transfer all records");
      Serial.println("CLEAR - 删除全部数据 / Delete all records");
      Serial.println("STATS - 显示统计信息 / Show statistics");
      Serial.println("HELP  - 显示本帮助 / This help\n");
    }
  }
}

// === 辅助函数 ===

// 内置字体度量：每个字符宽 6 px，行高 8 px，按 size 缩放
int getTextWidth(const char* text, uint8_t size) {
  return (int)strlen(text) * 6 * size;
}

void drawText(int x, int y, const char* text, uint16_t color, uint8_t size) {
  canvas.setTextSize(size);
  canvas.setTextColor(color);
  canvas.setCursor(x, y);
  canvas.print(text);
}

// 内置 5x7 字体没有粗体：向右偏一像素再画一次以模拟加粗
void drawBoldText(int x, int y, const char* text, uint16_t color, uint8_t size) {
  drawText(x, y, text, color, size);
  drawText(x + 1, y, text, color, size);
}

void drawRightText(int right, int y, const char* text, uint16_t color, uint8_t size) {
  drawBoldText(right - getTextWidth(text, size), y, text, color, size);
}

void drawHairline(int y) {
  canvas.fillRect(10, y, SCR_W - 20, 1, COL_LINE);
}

// 竖分隔线：把一屏拆成左右两个卡片，与参考图中的双栏卡片一致
void drawVDivider(int x, int y0, int y1) {
  canvas.drawFastVLine(x, y0, y1 - y0, COL_LINE);
}

// === 中文点阵绘制 ===
uint32_t utf8Decode(const char** s) {
  const uint8_t* p = (const uint8_t*)*s;
  uint32_t cp;
  uint8_t extra;
  if (p[0] < 0x80) {
    *s += 1;
    return p[0];
  } else if ((p[0] & 0xE0) == 0xC0) {
    cp = p[0] & 0x1F; extra = 1;
  } else if ((p[0] & 0xF0) == 0xE0) {
    cp = p[0] & 0x0F; extra = 2;
  } else {
    cp = p[0] & 0x07; extra = 3;
  }
  for (uint8_t i = 1; i <= extra; i++) cp = (cp << 6) | (p[i] & 0x3F);
  *s += extra + 1;
  return cp;
}

// 画一个汉字，返回步进宽度；字形缺失时返回 0（不会静默画出错位文本）
uint8_t drawCnGlyph(int x, int y, const CnFont* f, uint32_t cp, uint16_t color) {
  for (uint16_t i = 0; i < f->count; i++) {
    if (f->glyphs[i].cp != cp) continue;
    const uint8_t* bits = f->glyphs[i].bits;
    int stride = (f->w + 7) / 8;
    for (uint8_t row = 0; row < f->h; row++) {
      for (uint8_t col = 0; col < f->w; col++) {
        if (bits[row * stride + (col >> 3)] & (0x80 >> (col & 7))) {
          canvas.drawPixel(x + col, y + row, color);
        }
      }
    }
    return f->w + f->spacing;
  }
  return 0;
}

int cnTextWidth(const CnFont* f, const char* s) {
  uint8_t asciiSize = (f->h >= 16) ? 2 : 1;
  int w = 0;
  while (*s) {
    uint32_t cp = utf8Decode(&s);
    w += (cp < 0x80) ? 6 * asciiSize : (f->w + f->spacing);
  }
  return w;
}

// 中文串优先用点阵字体，ASCII 回落到内置字体（两者按字形高度对齐）
void drawCnText(int x, int y, const CnFont* f, const char* s, uint16_t color) {
  uint8_t asciiSize = (f->h >= 16) ? 2 : 1;
  while (*s) {
    uint32_t cp = utf8Decode(&s);
    if (cp < 0x80) {
      char c[2] = { (char)cp, 0 };
      drawText(x, y + (f->h - asciiSize * 8), c, color, asciiSize);
      x += 6 * asciiSize;
    } else {
      x += drawCnGlyph(x, y, f, cp, color);
    }
  }
}

void drawRightCnText(int right, int y, const CnFont* f, const char* s, uint16_t color) {
  drawCnText(right - cnTextWidth(f, s), y, f, s, color);
}

void drawHeaderIcon(IconId icon) {
  switch (icon) {
    case ICON_LEAF:
      canvas.drawLine(13, 25, 17, 17, COL_MINT);
      canvas.drawLine(17, 17, 25, 13, COL_MINT);
      canvas.drawLine(25, 13, 25, 21, COL_MINT);
      canvas.drawLine(25, 21, 21, 25, COL_MINT);
      canvas.drawLine(21, 25, 13, 25, COL_MINT);
      canvas.drawLine(15, 24, 23, 16, COL_MINT);
      break;
    case ICON_WAVE:
      canvas.drawLine(10, 23, 13, 23, COL_SKY);
      canvas.drawLine(13, 23, 16, 14, COL_SKY);
      canvas.drawLine(16, 14, 19, 23, COL_SKY);
      canvas.drawLine(19, 23, 22, 17, COL_SKY);
      canvas.drawLine(22, 17, 25, 23, COL_SKY);
      canvas.drawLine(25, 23, 29, 23, COL_SKY);
      break;
    case ICON_FLICKER:
      // 方波，表示闪烁
      canvas.drawLine(9, 24, 9, 14, COL_SKY);
      canvas.drawLine(9, 14, 15, 14, COL_SKY);
      canvas.drawLine(15, 14, 15, 24, COL_SKY);
      canvas.drawLine(15, 24, 21, 24, COL_SKY);
      canvas.drawLine(21, 24, 21, 14, COL_SKY);
      canvas.drawLine(21, 14, 27, 14, COL_SKY);
      canvas.drawLine(27, 14, 27, 24, COL_SKY);
      break;
    case ICON_BARS:
      // 三根立柱，用于原始的通道明细界面
      canvas.fillRect(11, 18, 3, 7, COL_AMBER);
      canvas.fillRect(17, 13, 3, 12, COL_AMBER);
      canvas.fillRect(23, 16, 3, 9, COL_AMBER);
      break;
    default:
      canvas.drawLine(17, 12, 25, 24, COL_AMBER);
      canvas.drawLine(25, 24, 9, 24, COL_AMBER);
      canvas.drawLine(9, 24, 17, 12, COL_AMBER);
      break;
  }
}

void drawScreenHeader(IconId icon, const char* title, bool paused) {
  drawHeaderIcon(icon);
  drawCnText(36, 8, &CN16, title, COL_WHITE);

  uint16_t statusColor = paused ? COL_AMBER : (sensorOk ? COL_MINT : COL_RED);
  const char* status = paused ? "暂停" : (sensorOk ? "实时" : "离线");
  int w = cnTextWidth(&CN12, status);
  canvas.fillCircle(SCR_W - 12 - w - 9, 16, 2, statusColor);
  drawCnText(SCR_W - 12 - w, 10, &CN12, status, statusColor);
  drawHairline(32);
}

// 界面 1 -- 植物光照：左卡片 PPFD 主数值，右卡片红/远红比，下方三格 KPI 与刻度条
void drawScreenPlant() {
  char buf[16];
  drawScreenHeader(ICON_LEAF, "植物光照", frozen);

#ifdef LCD_320X170
  // 320x170：主体与 KPI 上收，保留全部数值和刻度条，舍弃刻度条标题与页脚
  const int yLbl = 36, yBig = 50, yUnit = 92, yRange = 102;
  const int yDiv0 = 36, yDiv1 = 114;
  const int yRlbl = 36, yRfr = 50, yRnote = 86;
  const int yHairA = 114, yKpiLbl = 120, yKpiVal = 136, ySatVal = 132;
  const int yHairB = 154, yBar = 158;
#else
  const int yLbl = 40, yBig = 56, yUnit = 98, yRange = 108;
  const int yDiv0 = 40, yDiv1 = 120;
  const int yRlbl = 40, yRfr = 56, yRnote = 92;
  const int yHairA = 126, yKpiLbl = 134, yKpiVal = 152, ySatVal = 148;
  const int yHairB = 176, yBar = 202;
#endif

  drawCnText(12, yLbl, &CN12, "光合有效辐射", COL_MUTED);
  if (lastPpfd >= 100.0f) snprintf(buf, sizeof(buf), "%.0f", lastPpfd);
  else                   snprintf(buf, sizeof(buf), "%.1f", lastPpfd);
  drawBoldText(12, yBig, buf, COL_WHITE, 5);
  drawText(12, yUnit, "umol/m2/s", COL_MUTED, 1);
  drawText(12, yRange, "400-700nm", COL_DIM, 1);

  drawVDivider(168, yDiv0, yDiv1);

  drawCnText(180, yRlbl, &CN12, "红/远红比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRfr);
  drawBoldText(180, yRfr, buf, COL_WHITE, 4);
  drawText(180, yRnote, "630/680nm", COL_DIM, 1);
  drawHairline(yHairA);

  drawCnText(12, yKpiLbl, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(122, yKpiLbl, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(232, yKpiLbl, &CN12, "饱和", COL_MUTED);
  drawCnText(232, ySatVal, &CN16, lastSat ? "是" : "否", lastSat ? COL_RED : COL_WHITE);
  drawHairline(yHairB);

#ifndef LCD_320X170
  drawCnText(12, 184, &CN12, "光合有效辐射刻度 0-1000", COL_MUTED);
#endif
  canvas.drawRect(12, yBar, SCR_W - 24, 7, COL_LINE);
  int fillW = (int)(lastPpfd / PPFD_MAX * (float)(SCR_W - 26));
  if (fillW < 0) fillW = 0;
  if (fillW > SCR_W - 26) fillW = SCR_W - 26;
  if (fillW > 0) canvas.fillRect(13, yBar + 1, fillW, 5, lastSat ? COL_RED : COL_MINT);
#ifndef LCD_320X170
  drawHairline(216);

  drawCnText(12, 224, &CN12, "增益 1x 100ms", COL_DIM);
  drawRightCnText(SCR_W - 12, 224, &CN12, sensorOk ? "传感器正常" : "无传感器", COL_DIM);
#endif
}

// 界面 2 -- 光谱分析：顶部三格 KPI，下方全宽 SPD 曲线与渐变色带
void drawScreenSpectrum() {
  char buf[16];
  drawScreenHeader(ICON_WAVE, "光谱分析", frozen);

#ifdef LCD_320X170
  // 320x170：曲线框压到 96-144，X 轴标签与色带保留，页脚省略
  const int yKpiLbl = 36, yKpiVal = 52, ySatVal = 48;
  const int yDiv0 = 34, yDiv1 = 72, yHair = 74, yChartLbl = 78;
  const int cyTop = 96, cyBot = 144, yAxis = 146, yBand = 158;
#else
  const int yKpiLbl = 40, yKpiVal = 56, ySatVal = 52;
  const int yDiv0 = 38, yDiv1 = 76, yHair = 80, yChartLbl = 84;
  const int cyTop = 106, cyBot = 194, yAxis = 198, yBand = 214;
#endif

  drawCnText(12, yKpiLbl, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(122, yKpiLbl, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(232, yKpiLbl, &CN12, "饱和", COL_MUTED);
  drawCnText(232, ySatVal, &CN16, lastSat ? "是" : "否", lastSat ? COL_RED : COL_WHITE);

  drawVDivider(110, yDiv0, yDiv1);
  drawVDivider(220, yDiv0, yDiv1);
  drawHairline(yHair);

  drawCnText(12, yChartLbl, &CN12, "相对强度", COL_MUTED);
  const int cx0 = 40, cx1 = 306;
  canvas.drawFastHLine(cx0, cyTop, cx1 - cx0, COL_LINE);
  canvas.drawFastHLine(cx0, (cyTop + cyBot) / 2, cx1 - cx0, COL_LINE);
  canvas.drawFastHLine(cx0, cyBot, cx1 - cx0, COL_LINE);
  drawRightText(cx0 - 4, cyTop - 4, "100", COL_DIM, 1);
  drawRightText(cx0 - 4, (cyTop + cyBot) / 2 - 4, "50", COL_DIM, 1);
  drawRightText(cx0 - 4, cyBot - 4, "0", COL_DIM, 1);

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (lastCh[i] > maxVal) maxVal = lastCh[i];
  if (maxVal < 5) maxVal = 5;

  int px[8], py[8];
  for (int i = 0; i < 8; i++) {
    px[i] = cx0 + (i * (cx1 - cx0)) / 7;
    py[i] = cyBot - (int)((float)lastCh[i] / (float)maxVal * (float)(cyBot - cyTop));
  }
  for (int i = 0; i < 7; i++) {
    canvas.drawLine(px[i], py[i], px[i + 1], py[i + 1], CH_COLOR[i]);
    canvas.drawLine(px[i], py[i] + 1, px[i + 1], py[i + 1] + 1, CH_COLOR[i + 1]);
  }
  for (int i = 0; i < 8; i++) canvas.fillRect(px[i] - 1, py[i] - 1, 2, 2, CH_COLOR[i]);

  drawText(cx0 - 6, yAxis, "415", COL_DIM, 1);
  drawText((cx0 + cx1) / 2 - 9, yAxis, "555", COL_DIM, 1);
  drawRightText(cx1, yAxis, "680", COL_DIM, 1);

  const int bx = 12, by = yBand, bw = SCR_W - 24, bh = 8;
  for (int i = 0; i < 8; i++) {
    int sx = bx + (i * bw) / 8;
    int sw = bx + ((i + 1) * bw) / 8 - sx;
    canvas.fillRect(sx, by, sw, bh, CH_COLOR[i]);
  }
  for (int i = 1; i < 8; i++) canvas.drawFastVLine(bx + (i * bw) / 8, by, bh, COL_BG);

#ifndef LCD_320X170
  drawCnText(12, 226, &CN12, "8 通道 415-680nm", COL_DIM);
  drawRightCnText(SCR_W - 12, 226, &CN12, "积分 100ms", COL_DIM);
#endif
}

// === 频闪原始采样的底层寄存器访问 ===
// 库没有暴露 FD 时序/FIFO 的接口，这里直接读写寄存器（地址见数据手册 §10.2）。
void asWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(AS_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

uint8_t asRead(uint8_t reg) {
  Wire.beginTransmission(AS_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) asNacks++;
  Wire.requestFrom((int)AS_ADDR, 1);
  if (!Wire.available()) {
    asNacks++;
    return 0xFF;  // 读失败返回 0xFF：返回 0 会和真实值 0 混淆
  }
  return (uint8_t)Wire.read();
}

// 把 FD 光电二极管映射到 ADC5，并让 FIFO 只写 FD 原始采样
// gainCode: 0=0.5x，每加 1 翻一倍，10=512x（ADC5 的满量程约等于 fdTime）
void startFlickerStream(uint16_t fdTime, uint8_t gainCode) {
  // FD_TIME/FD_GAIN 必须在 PON=0 时写：手册要求 FDEN=1 且 PON=1 期间不得改动
  asWrite(0x80, 0x00);
  asWrite(0xD8, fdTime & 0xFF);             // FD_TIME[7:0]
  asWrite(0xDA, (uint8_t)((gainCode << 3) | ((fdTime >> 8) & 0x07)));
  // SMUX 传输必须在 PON=1 下进行（库的顺序是 powerEnable → SMUX → enableSMUX）
  asWrite(0x80, 0x01);
  asWrite(0xAF, 0x10);                      // SMUX_CMD = WRITE（写 SMUX RAM）
  for (uint8_t r = 0x00; r <= 0x13; r++) asWrite(r, 0x00);
  asWrite(0x13, 0x60);                      // FD -> ADC5
  asWrite(0x80, 0x11);                      // PON | SMUXEN
  for (uint8_t g = 0; g < 100 && (asRead(0x80) & 0x10); g++) delay(1);  // 限时等待，避免卡死
  asWrite(0xFA, 0x02);                      // FIFO_CLR：清掉上一轮的残留与 FIFO_OV
  asWrite(0xD7, 0x80 | 0x21);               // FIFO_WRITE_FD，低 7 位保持默认
  // 关键：最终 ENABLE 只保留 PON|FDEN（0x41）。库 detectFlickerHz() 也是这么覆写的，
  // 保持 SP_EN=1 会让 FD 采样被光谱积分周期门控。
  asWrite(0x80, 0x41);
}

// 退出 FD 模式后把传感器放回干净状态：只留 PON，SP_EN/SMUXEN/FDEN 全部清零。
// 之前这里保留 SP_EN=1 交回去，等于让光谱引擎带着"只有 ADC5 接了 FD"的 SMUX 空转，
// 之后再让库去改 SMUX 时容易卡在 SMUXEN/AVALID 上。
void stopFlickerStream() {
  asWrite(0xD7, 0x21);                      // 关掉 FIFO 写 FD
  asWrite(0xFA, 0x02);                      // FIFO_CLR，清掉待读样本
  asWrite(0x80, 0x00);                      // 全关
  delay(2);
  asWrite(0x80, 0x01);                      // 只留 PON
}

// 把传感器彻底拉回默认状态。强光直接照进来会把 FD 的模拟前端打到过曝饱和并锁死，
// 这时零散写寄存器（甚至只翻一次 PON）都救不回来——现象就是"必须重新上电"。
// 所以 PON=0 之后必须留足够时间让模拟前端放电，再清饱和标志、ROM_RESET 重来。
void resetAs7341() {
  asWrite(0x80, 0x00);                      // 全关：PON/FDEN/SP_EN/SMUXEN
  asWrite(0xD7, 0x21);                      // 关掉 FIFO 写 FD
  delay(200);                               // 关键：模拟前端放电时间要足够长，才等价于"重新上电"
  asWrite(0xFA, 0x02);                      // FIFO_CLR
  asWrite(0xA3, 0xFF);                      // STATUS2：写 1 清饱和/有效标志（只读位无副作用）
  asWrite(0x80, 0x01);                      // 只开 PON
  asWrite(0xAF, 0x00);                      // SMUX_CMD = ROM_RESET
  asWrite(0x80, 0x11);                      // PON | SMUXEN，执行 ROM 复位
  for (uint8_t g = 0; g < 100 && (asRead(0x80) & 0x10); g++) delay(1);
  as7341.setATIME(35);                      // 与 setup() 的积分/增益保持一致
  as7341.setASTEP(999);
  as7341.setGain(AS7341_GAIN_1X);
  fdGainCode = 4;                           // 复位后从 8x 重新自适应，别一上来就削顶
}

// 采集一窗样本。FIFO 只有 128 格，不能等填满再读：读 128 个样本要 ~23 ms I²C 时间，
// 这期间新样本会把 FIFO 顶到溢出，溢出标志在读取过程中被清掉后新样本又往空槽里写，
// 窗口尾部就混进了一段有跳变的数据（过零计数会算出乱频）。
// 所以先安静等到 3/4 窗，再用"有多少读多少"的方式补齐，全程留 1/4 的余量给新样本。
const int FD_PREFILL = (FD_SAMPLE_COUNT * 3) / 4;
const uint32_t FD_CAPTURE_TIMEOUT_US = 300000UL;  // 正常一窗约 51 ms，只用来兜底，绝不允许无限等

bool readFlickerWindow(float* sampleUs) {
  const uint32_t t0 = micros();
  // 先等第一个样本出现再开始计时：首个样本本身要等一个积分周期才写进 FIFO，
  // 从 ENABLE 开始计时会把周期算长，频率系统性偏低约 1%。
  while (asRead(0xFD) == 0) {
    if (micros() - t0 > FD_CAPTURE_TIMEOUT_US) return false;
  }
  const uint32_t tFirst = micros();
  while (asRead(0xFD) < FD_PREFILL) {
    if (micros() - t0 > FD_CAPTURE_TIMEOUT_US) return false;
  }
  // 用这 3/4 窗的填充耗时反推真实采样周期：FD 的实际速率和 FD_TIME 的理论值有偏差，
  // 频率必须用实测周期算，否则整体偏差。
  *sampleUs = (float)(micros() - tFirst) / (float)(FD_PREFILL - 1);

  // 块读：寄存器地址由器件自己从 0xFF 回卷到 0xFE，中途不能插别的寄存器访问，
  // 否则样本会错位。每次最多 32 个样本（64 字节），ESP32 的 Wire 缓冲只有 128 字节。
  int got = 0;
  while (got < FD_SAMPLE_COUNT) {
    uint8_t lvl = asRead(0xFD);
    if (lvl == 0) {
      if (micros() - t0 > FD_CAPTURE_TIMEOUT_US) return false;
      continue;
    }
    int chunk = FD_SAMPLE_COUNT - got;
    if (chunk > (int)lvl) chunk = (int)lvl;
    if (chunk > 32) chunk = 32;
    Wire.beginTransmission(AS_ADDR);
    Wire.write(0xFE);
    if (Wire.endTransmission(false) != 0 ||
        (int)Wire.requestFrom((int)AS_ADDR, chunk * 2) != chunk * 2) {
      asNacks++;
      return false;
    }
    for (int i = 0; i < chunk; i++) {
      uint16_t lo = Wire.read();
      uint16_t hi = Wire.read();
      fdSamples[got++] = (uint16_t)(lo | (hi << 8));
    }
  }
  return true;
}

// 施密特触发过零计数：只有真正穿过 mean±pp/4 才算一次翻转，避免把噪声当成周期。
// valid=false 表示峰峰值太小（没光 / 没有可测闪烁），此时给出的频率没有物理意义。
float estimateFlickerHz(float sampleUs, uint16_t* pp, bool* valid) {
  uint32_t sum = 0;
  uint16_t mn = 0xFFFF, mx = 0;
  for (int i = 0; i < FD_SAMPLE_COUNT; i++) {
    sum += fdSamples[i];
    if (fdSamples[i] < mn) mn = fdSamples[i];
    if (fdSamples[i] > mx) mx = fdSamples[i];
  }
  *pp = (uint16_t)(mx - mn);
  fMin = mn;
  fMax = mx;

  const uint16_t span = *pp;
  *valid = false;
  if (span < FD_MIN_PP) return 0.0f;

  const float mean = (float)sum / (float)FD_SAMPLE_COUNT;
  const float hi = mean + (float)span * 0.25f;
  const float lo = mean - (float)span * 0.25f;

  int rises = 0, firstIdx = -1, lastIdx = -1;
  bool inHigh = false;
  int prevIdx = -1, minGap = 0, maxGap = 0;
  for (int i = 0; i < FD_SAMPLE_COUNT; i++) {
    float v = (float)fdSamples[i];
    if (!inHigh && v > hi) {
      inHigh = true;
      rises++;
      if (firstIdx < 0) firstIdx = i;
      if (prevIdx >= 0) {          // 记录相邻上升沿的间隔，用来看信号到底有没有周期性
        int gap = i - prevIdx;
        if (minGap == 0 || gap < minGap) minGap = gap;
        if (gap > maxGap) maxGap = gap;
      }
      prevIdx = i;
      lastIdx = i;
    } else if (inHigh && v < lo) {
      inHigh = false;
    }
  }
  if (rises < 3 || lastIdx <= firstIdx) return 0.0f;
  fRises = (uint16_t)rises;

  // 周期一致性检验：真实闪烁各周期几乎等长，而直流光（手电筒、太阳光）下数的其实是噪声，
  // 过零间隔参差不齐。间隔差超过均值 30% 且超过量化容差就判为噪声。
  // 量化容差随"每周期几个采样点"放大：1 kSa/s 下 240 Hz 只有 3.7 个点/周期，
  // 间隔天然在 3/4/5 之间跳，固定 1.5 的余量会把真实信号误杀。
  const float meanGap = (float)(lastIdx - firstIdx) / (float)(rises - 1);
  const float gapSpread = (float)(maxGap - minGap);
  fGapSpread = (uint16_t)gapSpread;
  const float gapTol = 1.5f + 0.15f * meanGap;
  if (gapSpread > gapTol && gapSpread > 0.3f * meanGap) return 0.0f;

  const float seconds = (float)(lastIdx - firstIdx) * sampleUs / 1e6f;
  *valid = true;
  return (seconds > 0.0f) ? ((float)(rises - 1) / seconds) : 0.0f;
}

// 界面 3 -- 频闪检测：FD 原始采样 + 过零计数，直接给出环境光的闪烁频率。
void drawScreenFlicker() {
  char buf[16];
  drawScreenHeader(ICON_FLICKER, "频闪检测", frozen);

#ifdef LCD_320X170
  // 320x170：数值块与两行参数上收，底部说明保留，只去掉最后一条分隔线
  const int yLbl = 36, yBig5 = 44, yBig4 = 48, yHz = 68;
  const int yDiv0 = 36, yDiv1 = 112, yRlbl = 36, yRval = 48;
  const int yHair = 112, yBandLbl = 118, yBandVal = 120;
  const int yModeLbl = 140, yModeVal = 140, yFoot = 156;
#else
  const int yLbl = 40, yBig5 = 52, yBig4 = 56, yHz = 76;
  const int yDiv0 = 40, yDiv1 = 120, yRlbl = 40, yRval = 54;
  const int yHair = 126, yBandLbl = 134, yBandVal = 136;
  const int yModeLbl = 160, yModeVal = 160, yFoot = 194;
#endif

  drawCnText(12, yLbl, &CN12, "光照闪烁频率", COL_MUTED);
  if (!lastFlickerValid) {
    drawCnText(12, yLbl + 18, &CN16, "无闪烁", COL_MINT);
  } else {
    // 三位数（100 Hz 以上）用 4 号字，否则会顶到中间那条分隔线
    const int sc = (lastFlickerFreq >= 100.0f) ? 4 : 5;
    snprintf(buf, sizeof(buf), "%.1f", lastFlickerFreq);
    drawBoldText(12, (sc == 5) ? yBig5 : yBig4, buf, COL_WHITE, sc);
    drawCnText(12 + getTextWidth(buf, sc) + 6, yHz, &CN12, "Hz", COL_MUTED);
  }

  drawVDivider(168, yDiv0, yDiv1);

  // 50 Hz 工频对应 100 Hz 闪烁，60 Hz 对应 120 Hz，留 ±3 Hz 余量
  // （2.5 kSa/s、128 样本窗口约 51 ms，跨度计算法本身的误差在 1% 以内）
  drawCnText(180, yRlbl, &CN12, "对应工频", COL_MUTED);
  if (lastFlickerValid && fabsf(lastFlickerFreq - 100.0f) <= 3.0f)      snprintf(buf, sizeof(buf), "50 Hz");
  else if (lastFlickerValid && fabsf(lastFlickerFreq - 120.0f) <= 3.0f) snprintf(buf, sizeof(buf), "60 Hz");
  else                                                                 snprintf(buf, sizeof(buf), "--");
  drawBoldText(180, yRval, buf, COL_WHITE, 4);
  drawHairline(yHair);

  drawCnText(12, yBandLbl, &CN12, "检测频带", COL_MUTED);
  drawRightText(SCR_W - 12, yBandVal, "9-830 Hz", COL_WHITE, 1);

  drawCnText(12, yModeLbl, &CN12, "检测方式", COL_MUTED);
  drawRightCnText(SCR_W - 12, yModeVal, &CN12, "FD 原始数据", COL_WHITE);

#ifndef LCD_320X170
  drawHairline(184);
#endif
  drawCnText(12, yFoot, &CN12, "FD 原始数据每 3 秒检测一次", COL_DIM);
}

// 界面 4 -- 通道明细：4x2 网格的原始计数，右侧为相对百分比
void drawScreenChannels() {
  char buf[24];  // "饱和阈值 34920" = 13 字节 UTF-8 + 5 位数字，16 字节会被截断
  drawScreenHeader(ICON_BARS, "通道明细", frozen);

#ifdef LCD_320X170
  // 320x170：两行网格行距由 68 压到 52，底部三格汇总保留，页脚省略
  const int yRow0 = 36, rowStep = 52, pctDy = 38, hairDy = 46;
  const int yKpiLbl = 138, yKpiVal = 152;
#else
  const int yRow0 = 40, rowStep = 68, pctDy = 44, hairDy = 56;
  const int yKpiLbl = 184, yKpiVal = 202;
#endif

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (lastCh[i] > maxVal) maxVal = lastCh[i];
  if (maxVal < 5) maxVal = 5;

  for (int r = 0; r < 2; r++) {
    for (int c = 0; c < 4; c++) {
      int idx = r * 4 + c;
      int x = 12 + c * 76;
      int y = yRow0 + r * rowStep;
      canvas.fillRect(x - 6, y + 2, 2, hairDy - 4, CH_COLOR[idx]);
      snprintf(buf, sizeof(buf), "F%d %unm", idx + 1, (unsigned)CENTER_WL_NM[idx]);
      drawText(x, y, buf, COL_MUTED, 1);
      snprintf(buf, sizeof(buf), "%u", (unsigned)lastCh[idx]);
      // 五位原始值在 76 px 的格子里放不下 size 3，降一档并保持基线一致
      bool big = lastCh[idx] < 10000;
      drawBoldText(x, y + (big ? 12 : 20), buf, COL_WHITE, big ? 3 : 2);
      snprintf(buf, sizeof(buf), "%d%%", (int)((float)lastCh[idx] / (float)maxVal * 100.0f));
      drawRightText(x + 62, y + pctDy, buf, COL_DIM, 1);
    }
    drawHairline(yRow0 + r * rowStep + hairDy);
  }

  drawCnText(12, yKpiLbl, &CN12, "全通道", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastClear);
  drawBoldText(12, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(122, yKpiLbl, &CN12, "近红外", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastNir);
  drawBoldText(122, yKpiVal, buf, COL_WHITE, 2);

  drawCnText(232, yKpiLbl, &CN12, "记录", COL_MUTED);
  snprintf(buf, sizeof(buf), "%d/1000", logCount);
  drawBoldText(232, yKpiVal, buf, COL_WHITE, 2);

#ifndef LCD_320X170
  drawHairline(222);
  snprintf(buf, sizeof(buf), "饱和阈值 %lu", (unsigned long)SAT_THRESHOLD);
  drawCnText(12, 226, &CN12, buf, COL_DIM);
  drawRightCnText(SCR_W - 12, 226, &CN12, "原始计数", COL_DIM);
#endif
}

// 界面 5 -- 专业参数：只显示传感器能真实算出的量。
// CCT / Duv / Ra / R1-R14 需要 5nm 级完整 SPD，AS7341 的 8 个宽带通道无法提供，
// 因此这里不做近似、也不放占位值。
void drawScreenPro() {
  char buf[24];
  drawScreenHeader(ICON_TRIANGLE, "专业参数", frozen);

#ifdef LCD_320X170
  // 320x170：三行 KPI 行距由 48 压到 42，保留传感器状态行，省略色温说明
  const int r1Lbl = 36, r1Val = 52, h1 = 72;
  const int r2Lbl = 78, r2Val = 94, h2 = 112;
  const int r3Lbl = 118, r3Val = 134, h3 = 152;
  const int yFoot = 154;
#else
  const int r1Lbl = 40, r1Val = 56, h1 = 80;
  const int r2Lbl = 88, r2Val = 104, h2 = 128;
  const int r3Lbl = 136, r3Val = 152, h3 = 176;
  const int yFoot = 184;
#endif

  drawCnText(12, r1Lbl, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, r1Val, buf, COL_WHITE, 2);

  drawCnText(122, r1Lbl, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, r1Val, buf, COL_WHITE, 2);

  drawCnText(232, r1Lbl, &CN12, "蓝光占比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u %%", (unsigned)lastBluePct);
  drawBoldText(232, r1Val, buf, COL_WHITE, 2);
  drawHairline(h1);

  drawCnText(12, r2Lbl, &CN12, "红光占比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u %%", (unsigned)lastRedPct);
  drawBoldText(12, r2Val, buf, COL_WHITE, 2);

  drawCnText(122, r2Lbl, &CN12, "红/远红比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRfr);
  drawBoldText(122, r2Val, buf, COL_WHITE, 2);

  drawCnText(232, r2Lbl, &CN12, "红蓝比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRb);
  drawBoldText(232, r2Val, buf, COL_WHITE, 2);
  drawHairline(h2);

  drawCnText(12, r3Lbl, &CN12, "全通道", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastClear);
  drawBoldText(12, r3Val, buf, COL_WHITE, 2);

  drawCnText(122, r3Lbl, &CN12, "近红外", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastNir);
  drawBoldText(122, r3Val, buf, COL_WHITE, 2);

  drawCnText(232, r3Lbl, &CN12, "饱和阈值", COL_MUTED);
  snprintf(buf, sizeof(buf), "%lu", (unsigned long)SAT_THRESHOLD);
  drawBoldText(232, r3Val, buf, COL_WHITE, 2);
  drawHairline(h3);

  drawCnText(12, yFoot, &CN12, "8 通道 415-680nm", COL_DIM);
  drawRightCnText(SCR_W - 12, yFoot, &CN12, sensorOk ? "传感器正常" : "无传感器", COL_DIM);
#ifndef LCD_320X170
  drawCnText(12, 208, &CN12, "色温与显色指数需完整光谱，本机不提供", COL_DIM);
#endif
}


// === 临时颜色核对页 ===
// 置 true 时所有界面都换成 7 色条 + 色名 + RGB565 值，用来确认面板配色是否正常。
// 核对完把它改回 false 即可恢复原本的四个界面。
const bool TEST_COLORS = false;

void drawScreenColors() {
  drawScreenHeader(ICON_BARS, "颜色测试", frozen);

  struct ColorRow {
    uint16_t color;
    const char* name;
    const char* hex;
    const char* rgb;
  };
  static const ColorRow rows[7] = {
    { 0xF800, "红", "F800", "255,0,0"     },
    { 0xFD20, "橙", "FD20", "255,165,0"   },
    { 0xFFE0, "黄", "FFE0", "255,255,0"   },
    { 0x07E0, "绿", "07E0", "0,255,0"     },
    { 0x07FF, "青", "07FF", "0,255,255"   },
    { 0x001F, "蓝", "001F", "0,0,255"     },
    { 0x801F, "紫", "801F", "128,0,255"   },
  };

  for (int i = 0; i < 7; i++) {
    int y = 40 + i * 28;
    canvas.fillRect(12, y, 84, 24, rows[i].color);
    drawCnText(106, y + 6, &CN12, rows[i].name, COL_WHITE);
    drawText(140, y + 8, rows[i].hex, COL_DIM, 1);
    drawText(184, y + 8, rows[i].rgb, COL_MUTED, 1);
  }
}

void drawActiveScreen() {
  canvas.fillScreen(COL_BG);
  if (TEST_COLORS) {
    drawScreenColors();
  } else {
    switch (screenIndex) {
      case SCREEN_SPECTRUM: drawScreenSpectrum(); break;
      case SCREEN_FLICKER:  drawScreenFlicker();  break;
      case SCREEN_CHANNELS: drawScreenChannels(); break;
      case SCREEN_PRO:      drawScreenPro();      break;
      default:              drawScreenPlant();    break;
    }
  }
  tft.drawRGBBitmap(0, 0, canvas.getBuffer(), SCR_W, SCR_H);
}

// === 初始化 ===
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n[MAIN] 光量表启动 / Light meter starting...");

  Wire.begin(I2C_SDA, I2C_SCL);

  // GPIO 39/40/41/42 在 S3 上是 JTAG 引脚 (MTCK/MTDO/MTDI/MTMS) -- 用作 GPIO 前
  // 需显式释放
  gpio_reset_pin(GPIO_NUM_39);
  gpio_reset_pin(GPIO_NUM_40);
  gpio_reset_pin(GPIO_NUM_41);
  gpio_reset_pin(GPIO_NUM_42);

  // 必须在释放 JTAG 引脚之后再开背光，否则显示屏保持黑屏
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  pinMode(BTN_FREEZE, INPUT_PULLUP);
  pinMode(BTN_MODE,   INPUT_PULLUP);
  pinMode(BTN_LOG,    INPUT_PULLUP);

  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
  // 竖屏参数传入 (面板宽, 320)：320x170 面板由库自动算出 colstart=(240-170)/2=35
  tft.init(PANEL_W, 320);
  // 横屏：setRotation(1) 把面板旋转 90°，逻辑分辨率变为 320xSCR_H。
  // 面板装配方向与常规相反，需要额外在 MADCTL 里做镜像（竖屏时同样处理过）。
  // 若上电后画面上下颠倒或左右镜像，把 LANDSCAPE_ROT 改成 3，
  // 或去掉 MADCTL 里的 MX 位，两种组合即可覆盖 4 个方向。
  tft.setRotation(LANDSCAPE_ROT);
  uint8_t madctl = LANDSCAPE_MADCTL;
  tft.sendCommand(ST77XX_MADCTL, &madctl, 1);
  // Adafruit 的 ST7789 初始化序列里已经发了 INVON（Adafruit_ST7789.cpp 的 init 表），
  // 这块面板因此呈现白底黑字；这里补一条 INVOFF 恢复成黑底白字。
  // 若换用颜色正常的同型号屏，删掉这一行即可。
  tft.invertDisplay(false);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  if (!as7341.begin()) {
    Serial.println("AS7341: 未找到 / not found!");
  } else {
    Serial.println("AS7341: 已找到 / found");
    sensorOk = true;
    // 传感器在 MCU 复位时不会断电，可能残留上一次的 FD/SMUX 配置（会读全 0）。
    // 这里主动清 ENABLE 再恢复 PON，并复位 SMUX 命令寄存器。
    asWrite(0x80, 0x00);
    delay(50);
    asWrite(0xAF, 0x00);  // SMUX_CMD = ROM_RESET
    asWrite(0x80, 0x01);  // PON
    delay(50);
    Serial.printf("RESET: en=0x%02X cfg=0x%02X\n", asRead(0x80), asRead(0x70));
    as7341.setATIME(35);
    as7341.setASTEP(999);
    as7341.setGain(AS7341_GAIN_1X);
  }

  computePpfdWeights();

  preferences.begin(LOG_NAMESPACE, true);
  logCount = preferences.getInt("count", 0);
  preferences.end();

  printStats();
  drawActiveScreen();
  Serial.println("命令 / Commands: LOG, CLEAR, STATS, HELP");
}

// === 主循环 ===
void loop() {
  bool btnNow = digitalRead(BTN_FREEZE);
  if (btnNow == LOW && lastBtnState == HIGH &&
      millis() - lastDebounceFreeze > 200) {
    frozen = !frozen;
    lastDebounceFreeze = millis();
    drawActiveScreen();  // 重绘，让 PAUSE 标签和状态点跟随当前状态
  }
  lastBtnState = btnNow;

  handleSerialCommands();

  bool btnMode = digitalRead(BTN_MODE);
  if (btnMode == LOW && lastBtnMode == HIGH &&
      millis() - lastDebounceMod > 200 && !frozen) {
    screenIndex = (uint8_t)((screenIndex + 1) % SCREEN_COUNT);
    if (screenIndex == SCREEN_FLICKER) lastFlicker = 0;  // 进入即测一次
    lastDebounceMod = millis();
    drawActiveScreen();
  }
  lastBtnMode = btnMode;

  static unsigned long lastDebounceLog = 0;
  static bool lastBtnLog = HIGH;
  bool btnLog = digitalRead(BTN_LOG);
  if (btnLog == LOW && lastBtnLog == HIGH &&
      millis() - lastDebounceLog > 200) {
    logMeasurement(lastCh, lastPpfd, lastPpfdMlr, lastRb, lastBluePct, lastRedPct, lastSat, lastClear, lastNir);
    lastDebounceLog = millis();
  }
  lastBtnLog = btnLog;

  // 频闪检测：只在对应界面处于前台时执行（一次窗口约 130 ms，最坏 3 次）
  if (sensorOk && !frozen && screenIndex == SCREEN_FLICKER &&
      millis() - lastFlicker >= FLICKER_INTERVAL_MS) {
    lastFlicker = millis();
    asNacks = 0;
    bool got = false;
    float sampleUs = 0.0f;
    uint8_t fdStatus = 0;
    // 自动量程：FD 满量程约等于 FD_TIME，削顶就降增益、过暗就升增益，最多试 3 次。
    // 一次窗口约 130 ms，三次也远小于 3 s 的检测周期。
    for (int attempt = 0; attempt < 3; attempt++) {
      startFlickerStream(FD_TIME_STEPS, fdGainCode);
      got = readFlickerWindow(&sampleUs);
      fdStatus = asRead(0xDB);       // bit4 = FD_SATURATION_DETECTED
      stopFlickerStream();
      if (!got) break;
      uint16_t mx = 0;
      for (int i = 0; i < FD_SAMPLE_COUNT; i++) if (fdSamples[i] > mx) mx = fdSamples[i];
      if (mx + 2 >= FD_TIME_STEPS && fdGainCode >= 2) { fdGainCode -= 2; continue; }
      // 升档必须保证升完不削顶：一档是 4 倍，所以 mx 低于满量程的 1/4 才升。
      // 原来用 mx*8（要暗到满量程的 1/8 才升）死区太大，档位一旦落低就永远升不回去，
      // 结果 DC 只有二三十、pp 卡在有效门限上，读数在"有效/无效"之间反复跳。
      if (mx * 4 < FD_TIME_STEPS && fdGainCode + 2 <= FD_GAIN_MAX_CODE) { fdGainCode += 2; continue; }
      break;
    }

    lastFlickerValid = false;
    if (!got) {
      lastFlickerFreq = 0.0f;
      lastFlickerRate = 0.0f;
      lastFlickerPP = 0;
      resetAs7341();       // FIFO 一窗都攒不出来，多半是传感器卡住了
    } else {
      lastFlickerRate = 1000.0f / sampleUs;
      lastFlickerFreq = estimateFlickerHz(sampleUs, &lastFlickerPP, &lastFlickerValid);
    }
    float gainX = 0.5f * (float)(1 << fdGainCode);
    Serial.printf("FLICKER: %.1f Hz  valid=%u  gain=%.1fx  rate=%.2f kSa/s  pp=%u  min=%u max=%u  rises=%u gap=%u  sat=%u  nack=%u\n",
                  lastFlickerFreq, (unsigned)lastFlickerValid, gainX, lastFlickerRate,
                  lastFlickerPP, fMin, fMax, fRises, fGapSpread,
                  (unsigned)((fdStatus >> 4) & 0x01), asNacks);

    // 锁死特征（强光过曝后）：直流被顶高（min 超过满量程 1/5）却几乎没有交流，
    // 或整窗全 0。正常的暗场 / 直流光（min 贴近 0）不会命中，所以不必频繁复位；
    // 再叠加 3 窗阈值，进一步避免直流光源下反复打断测量。
    static uint8_t fdDeadWindows = 0;
    bool fdDead = got && !lastFlickerValid &&
                  (fMax == 0 || (fMin > FD_TIME_STEPS / 5 && lastFlickerPP <= 10));
    if (!fdDead) {
      fdDeadWindows = 0;
    } else if (++fdDeadWindows >= 3) {
      fdDeadWindows = 0;
      Serial.println("AS7341: FD 读数卡死，执行深复位");
      resetAs7341();
    }
    drawActiveScreen();
  }

  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  if (!sensorOk) return;

  // 库的 readAllChannels() 内部是 delayForData(0)——注释写着 "Wait forever"，
  // 量测一旦不 ready 就永久阻塞（现象：串口停死、必须按复位）。这里走库的非阻塞接口
  // 并自己限时；超时先打印关键寄存器，再做一次完整重初始化把传感器拉回来。
  as7341.startReading();
  uint32_t specStart = millis();
  while (!as7341.checkReadingProgress()) {
    if (millis() - specStart > 400) {
      // en: ENABLE(0x80)  s2: STATUS2(0xA3) 的 AVALID 位  s6: STATUS6(0xA7) 的 SP_TRIG/INT_BUSY
      Serial.printf("AS7341: 光谱量测超时 / spectral timeout  en=0x%02X s2=0x%02X s6=0x%02X nack=%u\n",
                    asRead(0x80), asRead(0xA3), asRead(0xA7), asNacks);
      resetAs7341();
      return;
    }
    delay(1);
  }

  uint16_t ch[8];
  for (int i = 0; i < 8; i++) ch[i] = as7341.getChannel(CH_ENUM[i]);
  uint16_t clearVal = as7341.getChannel(AS7341_CHANNEL_CLEAR);
  uint16_t nirVal   = as7341.getChannel(AS7341_CHANNEL_NIR);

  // 物理模型（主数值，见上方 computePpfdWeights()）-- 仅对正权重求和，
  // 不再使用回归拟合。
  float ppfd = 0.0f;
  for (int i = 0; i < 8; i++) ppfd += K_PPFD[i] * (float)ch[i];
  ppfd *= K_CAL;
  if (ppfd < 0.0f) ppfd = 0.0f;

  // MLR 仅作对照值（见日志中的 "m"）-- 存在负权重，见上方 MLR_B 处注释。
  float ppfdMlr = MLR_B0;
  for (int i = 0; i < 8; i++) ppfdMlr += MLR_B[i] * (float)ch[i];
  if (ppfdMlr < 0.0f) ppfdMlr = 0.0f;

  uint32_t parSum = 0;
  for (int i = 0; i < 8; i++) parSum += ch[i];

  uint32_t blueSum = (uint32_t)ch[0] + ch[1] + ch[2];
  uint32_t redSum  = (uint32_t)ch[6] + ch[7];

  float rb = (parSum > 500 && blueSum > 0) ? (float)redSum / blueSum : 0.0f;

  uint8_t bluePct = (parSum > 500) ? (uint8_t)((float)blueSum / parSum * 100.0f) : 0;
  uint8_t redPct  = (parSum > 500) ? (uint8_t)((float)redSum  / parSum * 100.0f) : 0;

  bool sat = (clearVal > SAT_THRESHOLD);
  for (int i = 0; i < 8; i++) {
    if (ch[i] > SAT_THRESHOLD) sat = true;
  }

  // 峰值通道和光谱重心直接由八个通道计数得到（不做拟合、不臆造数据 --
  // 两个数值都直接来自传感器输出）。
  uint16_t peakIdx = 0;
  uint32_t maxRaw = 0;
  uint32_t chSum = 0;
  float centroidAcc = 0.0f;
  for (int i = 0; i < 8; i++) {
    if (ch[i] > maxRaw) { maxRaw = ch[i]; peakIdx = (uint16_t)i; }
    chSum += ch[i];
    centroidAcc += CENTER_WL_NM[i] * (float)ch[i];
  }
  uint16_t peakWl = (uint16_t)(CENTER_WL_NM[peakIdx] + 0.5f);
  float centroid = (chSum > 0) ? centroidAcc / (float)chSum : 0.0f;

  // R:FR 用 F7 (630 nm) / F8 (680 nm) 近似，这是该传感器能提供的最接近的一对通道
  float rfr = (ch[7] > 0) ? (float)ch[6] / (float)ch[7] : 0.0f;

  for (int i = 0; i < 8; i++) lastCh[i] = ch[i];
  lastClear = clearVal;
  lastNir   = nirVal;
  lastPpfd = ppfd;
  lastPpfdMlr = ppfdMlr;
  lastBluePct = bluePct;
  lastRedPct = redPct;
  lastSatStatus = sat;
  lastRb  = rb;
  lastSat = sat;
  lastPeakWl = peakWl;
  lastCentroid = centroid;
  lastRfr = rfr;

  if (!frozen) drawActiveScreen();
}
