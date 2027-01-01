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
// 横屏 320x240。旋转档位与 MADCTL 一起决定最终朝向；面板装配方向与常规相反，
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

// 用一块全屏画布 (320x240, 横屏) 替代直接刷屏：153 KB，每个界面都在一处合成后
// 一次性刷屏。
const int SCR_W = 320;
const int SCR_H = 240;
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
// 两条路径：① 传感器自动判定 100/120 Hz（50/60 Hz 工频），已验证可用；
// ② FD 原始采样走 FIFO，由主机自己算频率（手册给出上限约 2 kHz）—— 实验阶段，
//    当前硬件上 FIFO 读回全为 0 且会长时间阻塞，默认关闭。
const bool FD_RAW_EXPERIMENT = false;

static uint16_t lastFlickerHz = 0;        // 硬件判定：0 无 / 1 未知 / 100 / 120
static float    lastFlickerFreq = 0.0f;   // 原始采样过零计数得到的频率 (Hz)
static float    lastFlickerRate = 0.0f;   // 实测采样率 (kSa/s)
static uint16_t lastFlickerPP = 0;        // 峰峰值 counts
static unsigned long lastFlicker = 0;
const unsigned long FLICKER_INTERVAL_MS = 3000;

const uint8_t  AS_ADDR         = 0x39;   // AS7341 默认 I2C 地址
const uint8_t  FD_TIME_STEPS   = 180;    // 180 × 2.78 us ≈ 500 us/样本（约 2 kSa/s）
const uint8_t  FD_GAIN_CODE    = 10;     // FD 增益 512x（最大）
const int      FD_SAMPLE_COUNT = 512;
static uint16_t fdSamples[FD_SAMPLE_COUNT];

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

  drawCnText(12, 40, &CN12, "光合有效辐射", COL_MUTED);
  if (lastPpfd >= 100.0f) snprintf(buf, sizeof(buf), "%.0f", lastPpfd);
  else                   snprintf(buf, sizeof(buf), "%.1f", lastPpfd);
  drawBoldText(12, 56, buf, COL_WHITE, 5);
  drawText(12, 98, "umol/m2/s", COL_MUTED, 1);
  drawText(12, 108, "400-700nm", COL_DIM, 1);

  drawVDivider(168, 40, 120);

  drawCnText(180, 40, &CN12, "红/远红比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRfr);
  drawBoldText(180, 56, buf, COL_WHITE, 4);
  drawText(180, 92, "630/680nm", COL_DIM, 1);
  drawHairline(126);

  drawCnText(12, 134, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, 152, buf, COL_WHITE, 2);

  drawCnText(122, 134, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, 152, buf, COL_WHITE, 2);

  drawCnText(232, 134, &CN12, "饱和", COL_MUTED);
  drawCnText(232, 148, &CN16, lastSat ? "是" : "否", lastSat ? COL_RED : COL_WHITE);
  drawHairline(176);

  drawCnText(12, 184, &CN12, "光合有效辐射刻度 0-1000", COL_MUTED);
  canvas.drawRect(12, 202, SCR_W - 24, 7, COL_LINE);
  int fillW = (int)(lastPpfd / PPFD_MAX * (float)(SCR_W - 26));
  if (fillW < 0) fillW = 0;
  if (fillW > SCR_W - 26) fillW = SCR_W - 26;
  if (fillW > 0) canvas.fillRect(13, 203, fillW, 5, lastSat ? COL_RED : COL_MINT);
  drawHairline(216);

  drawCnText(12, 224, &CN12, "增益 1x 100ms", COL_DIM);
  drawRightCnText(SCR_W - 12, 224, &CN12, sensorOk ? "传感器正常" : "无传感器", COL_DIM);
}

// 界面 2 -- 光谱分析：顶部三格 KPI，下方全宽 SPD 曲线与渐变色带
void drawScreenSpectrum() {
  char buf[16];
  drawScreenHeader(ICON_WAVE, "光谱分析", frozen);

  drawCnText(12, 40, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, 56, buf, COL_WHITE, 2);

  drawCnText(122, 40, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, 56, buf, COL_WHITE, 2);

  drawCnText(232, 40, &CN12, "饱和", COL_MUTED);
  drawCnText(232, 52, &CN16, lastSat ? "是" : "否", lastSat ? COL_RED : COL_WHITE);

  drawVDivider(110, 38, 76);
  drawVDivider(220, 38, 76);
  drawHairline(80);

  drawCnText(12, 84, &CN12, "相对强度", COL_MUTED);
  const int cx0 = 40, cx1 = 306, cyTop = 106, cyBot = 194;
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

  drawText(cx0 - 6, 198, "415", COL_DIM, 1);
  drawText((cx0 + cx1) / 2 - 9, 198, "555", COL_DIM, 1);
  drawRightText(cx1, 198, "680", COL_DIM, 1);

  const int bx = 12, by = 214, bw = SCR_W - 24, bh = 8;
  for (int i = 0; i < 8; i++) {
    int sx = bx + (i * bw) / 8;
    int sw = bx + ((i + 1) * bw) / 8 - sx;
    canvas.fillRect(sx, by, sw, bh, CH_COLOR[i]);
  }
  for (int i = 1; i < 8; i++) canvas.drawFastVLine(bx + (i * bw) / 8, by, bh, COL_BG);

  drawCnText(12, 226, &CN12, "8 通道 415-680nm", COL_DIM);
  drawRightCnText(SCR_W - 12, 226, &CN12, "积分 100ms", COL_DIM);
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
  Wire.endTransmission(false);
  Wire.requestFrom((int)AS_ADDR, 1);
  // 读失败返回 0xFF：返回 0 会和真实值 0 混淆，之前排查时被误导过
  return Wire.available() ? (uint8_t)Wire.read() : 0xFF;
}

// 把 FD 光电二极管映射到 ADC5，并让 FIFO 只写 FD 原始采样
// fdenFirst: true 表示先把 FDEN 置 1 再让 PON 起来（库 detectFlickerHz 的顺序）
void startFlickerStream(uint16_t fdTime, bool fdenFirst) {
  // FD_TIME/FD_GAIN 必须在 PON=0 时写：手册要求 FDEN=1 且 PON=1 期间不得改动
  asWrite(0x80, 0x00);
  if (fdenFirst) asWrite(0x80, 0x40);       // FDEN=1，PON 仍为 0
  asWrite(0xD8, fdTime & 0xFF);             // FD_TIME[7:0]
  asWrite(0xDA, (uint8_t)((FD_GAIN_CODE << 3) | ((fdTime >> 8) & 0x07)));
  // SMUX 传输必须在 PON=1 下进行（库的顺序是 powerEnable → SMUX → enableSMUX）
  asWrite(0x80, (uint8_t)((fdenFirst ? 0x40 : 0x00) | 0x01));
  asWrite(0xAF, 0x10);                      // SMUX_CMD = WRITE（写 SMUX RAM）
  for (uint8_t r = 0x00; r <= 0x13; r++) asWrite(r, 0x00);
  asWrite(0x13, 0x60);                      // FD -> ADC5
  asWrite(0x80, (uint8_t)((fdenFirst ? 0x40 : 0x00) | 0x01 | 0x10));  // PON | SMUXEN
  for (uint8_t g = 0; g < 100 && (asRead(0x80) & 0x10); g++) delay(1);  // 限时等待，避免卡死
  asWrite(0xD7, 0x80 | 0x21);               // FIFO_WRITE_FD，低 7 位保持默认
  // 关键：最终 ENABLE 只保留 PON|FDEN（0x41）。库 detectFlickerHz() 也是这么覆写的，
  // 保持 SP_EN=1 会让 FD 采样被光谱积分周期门控。
  asWrite(0x80, 0x41);
}

void stopFlickerStream() {
  asWrite(0xD7, 0x21);                      // 关掉 FIFO 写 FD
  asWrite(0x80, 0x03);                      // 清 FDEN，保留 PON | SP_EN
}

// 抽干 FIFO 直到攒够样本，返回耗时（用来反推真实采样周期，免得依赖理论值）。
// FDATA 必须一次读 2 字节：每次访问 0xFE/0xFF 都会弹出样本，分两次读会串位。
// 2 s 兜底：万一 FD/FIFO 配置没生效，不会把主循环卡死。
static int fdSampleGot = 0;

uint32_t captureFlicker() {
  uint32_t t0 = micros();
  fdSampleGot = 0;
  while (fdSampleGot < FD_SAMPLE_COUNT) {
    if ((fdSampleGot & 0x07) == 0 && asRead(0xFD) < 2) {
      if (micros() - t0 > 2000000UL) break;
      continue;  // FIFO 还没攒够一个样本，先别读，否则读到的是空数据
    }
    Wire.beginTransmission(AS_ADDR);
    Wire.write(0xFE);
    Wire.endTransmission(false);
    Wire.requestFrom((int)AS_ADDR, 2);
    if (Wire.available() >= 2) {
      uint16_t lo = Wire.read();
      uint16_t hi = Wire.read();
      fdSamples[fdSampleGot++] = (uint16_t)(lo | (hi << 8));
    }
    if (micros() - t0 > 2000000UL) break;
  }
  return micros() - t0;
}

// 过零计数估频；pp 返回峰峰值，太小说明没光或没有可测闪烁
float estimateFlickerHz(float sampleUs, uint16_t* pp) {
  uint32_t sum = 0;
  uint16_t mn = 0xFFFF, mx = 0;
  for (int i = 0; i < FD_SAMPLE_COUNT; i++) {
    sum += fdSamples[i];
    if (fdSamples[i] < mn) mn = fdSamples[i];
    if (fdSamples[i] > mx) mx = fdSamples[i];
  }
  *pp = (uint16_t)(mx - mn);

  float mean = (float)sum / (float)FD_SAMPLE_COUNT;
  int crossings = 0;
  bool above = (float)fdSamples[0] > mean;
  for (int i = 1; i < FD_SAMPLE_COUNT; i++) {
    bool now = (float)fdSamples[i] > mean;
    if (now != above) {
      crossings++;
      above = now;
    }
  }
  float seconds = sampleUs * (float)(FD_SAMPLE_COUNT - 1) / 1e6f;
  return (seconds > 0.0f) ? ((float)crossings * 0.5f / seconds) : 0.0f;
}

// 界面 3 -- 频闪检测：用传感器内置 FD 模块判定 100/120 Hz 频带（对应 50/60 Hz 工频）。
// 原始采样路径见 FD_RAW_EXPERIMENT，目前关闭。
void drawScreenFlicker() {
  char buf[16];
  drawScreenHeader(ICON_FLICKER, "频闪检测", frozen);

  drawCnText(12, 40, &CN12, "光照闪烁频率", COL_MUTED);
  if (lastFlickerHz == 1) {
    drawCnText(12, 58, &CN16, "频率未知", COL_AMBER);
  } else if (lastFlickerHz == 0) {
    drawCnText(12, 58, &CN16, "无闪烁", COL_MINT);
  } else {
    snprintf(buf, sizeof(buf), "%u", (unsigned)lastFlickerHz);
    drawBoldText(12, 52, buf, COL_WHITE, 5);
    drawCnText(12 + getTextWidth(buf, 5) + 6, 76, &CN12, "Hz", COL_MUTED);
  }

  drawVDivider(168, 40, 120);

  drawCnText(180, 40, &CN12, "对应工频", COL_MUTED);
  if (lastFlickerHz == 100)      snprintf(buf, sizeof(buf), "50 Hz");
  else if (lastFlickerHz == 120) snprintf(buf, sizeof(buf), "60 Hz");
  else                           snprintf(buf, sizeof(buf), "--");
  drawBoldText(180, 54, buf, COL_WHITE, 4);
  drawHairline(126);

  drawCnText(12, 134, &CN12, "检测频带", COL_MUTED);
  drawRightText(SCR_W - 12, 136, "100/120 Hz", COL_WHITE, 1);

  drawCnText(12, 160, &CN12, "检测方式", COL_MUTED);
  drawRightCnText(SCR_W - 12, 160, &CN12, "传感器 FD", COL_WHITE);

  drawHairline(184);
  drawCnText(12, 194, &CN12, "硬件判定 50/60 Hz 工频闪烁，每 3 秒检测一次", COL_DIM);
}

// 界面 4 -- 通道明细：4x2 网格的原始计数，右侧为相对百分比
void drawScreenChannels() {
  char buf[16];
  drawScreenHeader(ICON_BARS, "通道明细", frozen);

  uint16_t maxVal = 0;
  for (int i = 0; i < 8; i++) if (lastCh[i] > maxVal) maxVal = lastCh[i];
  if (maxVal < 5) maxVal = 5;

  for (int r = 0; r < 2; r++) {
    for (int c = 0; c < 4; c++) {
      int idx = r * 4 + c;
      int x = 12 + c * 76;
      int y = 40 + r * 68;
      canvas.fillRect(x - 6, y + 2, 2, 52, CH_COLOR[idx]);
      snprintf(buf, sizeof(buf), "F%d %unm", idx + 1, (unsigned)CENTER_WL_NM[idx]);
      drawText(x, y, buf, COL_MUTED, 1);
      snprintf(buf, sizeof(buf), "%u", (unsigned)lastCh[idx]);
      // 五位原始值在 76 px 的格子里放不下 size 3，降一档并保持基线一致
      bool big = lastCh[idx] < 10000;
      drawBoldText(x, y + (big ? 12 : 20), buf, COL_WHITE, big ? 3 : 2);
      snprintf(buf, sizeof(buf), "%d%%", (int)((float)lastCh[idx] / (float)maxVal * 100.0f));
      drawRightText(x + 62, y + 44, buf, COL_DIM, 1);
    }
    drawHairline(40 + r * 68 + 56);
  }

  drawCnText(12, 184, &CN12, "全通道", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastClear);
  drawBoldText(12, 202, buf, COL_WHITE, 2);

  drawCnText(122, 184, &CN12, "近红外", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastNir);
  drawBoldText(122, 202, buf, COL_WHITE, 2);

  drawCnText(232, 184, &CN12, "记录", COL_MUTED);
  snprintf(buf, sizeof(buf), "%d/1000", logCount);
  drawBoldText(232, 202, buf, COL_WHITE, 2);
  drawHairline(222);

  snprintf(buf, sizeof(buf), "饱和阈值 %lu", (unsigned long)SAT_THRESHOLD);
  drawCnText(12, 226, &CN12, buf, COL_DIM);
  drawRightCnText(SCR_W - 12, 226, &CN12, "原始计数", COL_DIM);
}

// 界面 5 -- 专业参数：只显示传感器能真实算出的量。
// CCT / Duv / Ra / R1-R14 需要 5nm 级完整 SPD，AS7341 的 8 个宽带通道无法提供，
// 因此这里不做近似、也不放占位值。
void drawScreenPro() {
  char buf[24];
  drawScreenHeader(ICON_TRIANGLE, "专业参数", frozen);

  drawCnText(12, 40, &CN12, "峰值波长", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)lastPeakWl);
  drawBoldText(12, 56, buf, COL_WHITE, 2);

  drawCnText(122, 40, &CN12, "光谱重心", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u nm", (unsigned)(lastCentroid + 0.5f));
  drawBoldText(122, 56, buf, COL_WHITE, 2);

  drawCnText(232, 40, &CN12, "蓝光占比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u %%", (unsigned)lastBluePct);
  drawBoldText(232, 56, buf, COL_WHITE, 2);
  drawHairline(80);

  drawCnText(12, 88, &CN12, "红光占比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u %%", (unsigned)lastRedPct);
  drawBoldText(12, 104, buf, COL_WHITE, 2);

  drawCnText(122, 88, &CN12, "红/远红比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRfr);
  drawBoldText(122, 104, buf, COL_WHITE, 2);

  drawCnText(232, 88, &CN12, "红蓝比", COL_MUTED);
  snprintf(buf, sizeof(buf), "%.2f", lastRb);
  drawBoldText(232, 104, buf, COL_WHITE, 2);
  drawHairline(128);

  drawCnText(12, 136, &CN12, "全通道", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastClear);
  drawBoldText(12, 152, buf, COL_WHITE, 2);

  drawCnText(122, 136, &CN12, "近红外", COL_MUTED);
  snprintf(buf, sizeof(buf), "%u", (unsigned)lastNir);
  drawBoldText(122, 152, buf, COL_WHITE, 2);

  drawCnText(232, 136, &CN12, "饱和阈值", COL_MUTED);
  snprintf(buf, sizeof(buf), "%lu", (unsigned long)SAT_THRESHOLD);
  drawBoldText(232, 152, buf, COL_WHITE, 2);
  drawHairline(176);

  drawCnText(12, 184, &CN12, "8 通道 415-680nm", COL_DIM);
  drawRightCnText(SCR_W - 12, 184, &CN12, sensorOk ? "传感器正常" : "无传感器", COL_DIM);
  drawCnText(12, 208, &CN12, "色温与显色指数需完整光谱，本机不提供", COL_DIM);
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
  tft.init(240, 320);
  // 横屏：setRotation(1) 把面板旋转 90°，逻辑分辨率变为 320x240。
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

  // 频闪检测：只在对应界面处于前台时执行（库函数内部有 500 ms 延时）。
  if (sensorOk && !frozen && screenIndex == SCREEN_FLICKER &&
      millis() - lastFlicker >= FLICKER_INTERVAL_MS) {
    lastFlicker = millis();
    if (FD_RAW_EXPERIMENT) {
      startFlickerStream(FD_TIME_STEPS, false);
      uint32_t elapsed = captureFlicker();
      stopFlickerStream();

      float sampleUs = (float)elapsed / (float)FD_SAMPLE_COUNT;
      if (fdSampleGot < FD_SAMPLE_COUNT) {
        lastFlickerFreq = 0.0f;
        lastFlickerRate = 0.0f;
        lastFlickerPP = 0;
      } else {
        lastFlickerRate = 1000.0f / sampleUs;
        lastFlickerFreq = estimateFlickerHz(sampleUs, &lastFlickerPP);
      }
      Serial.printf("FLICKER: %.1f Hz  rate=%.2f kSa/s  pp=%u  n=%d\n",
                    lastFlickerFreq, lastFlickerRate, lastFlickerPP, fdSampleGot);
    } else {
      lastFlickerHz = as7341.detectFlickerHz();
      Serial.printf("FLICKER: hw=%u\n", lastFlickerHz);
    }
    drawActiveScreen();
  }

  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  if (!sensorOk) return;

  if (!as7341.readAllChannels()) {
    Serial.println("AS7341: 读取失败 / read error!");
    return;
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
