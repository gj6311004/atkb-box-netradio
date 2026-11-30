// ============================================================
// 正点原子 ATK ESP32S3 BOX 网络收音机
// 基于 zhuhai-esp/ESP32-S3-AmourK08-4Keys :: K08-4Keys-NetRadio 修改
//
// 硬件适配:
//   屏幕 ST7789 320x240 i8080 并口  -> include/lgfx.h
//   音频 ES8311 (I2C)              -> include/atk_hardware.h
//   IO   XL9555 (功放/背光/按键)    -> include/atk_hardware.h
//   配网 WiFiManager (SoftAP 网页)  -> 无需 APP
// ============================================================
#include "lgfx.h"
#include "atk_hardware.h"
#include "wifi_portal.h"      // 轻量 SoftAP 网页配网
#include "web_admin.h"        // 后台管理网页
#include "radio_ui.h"         // 动态仪表盘显示层
#include "photo_viewer.h"     // 网络看图模式

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <Audio.h>
#include <WiFi.h>
#include <Preferences.h>

// ---------- 板级对象 ----------
XL9555 atk_io;
ES8311 atk_codec;

// ---------- 显示 ----------
#define FONT16 &fonts::efontCN_16
LGFX tft;                       // radio_ui.h 里 extern
LGFX_Sprite sp(&tft);           // splash / 方向设置 等简单界面仍用
RadioUI ui;                     // 主界面动态仪表盘
#define CX (tft.width() / 2)
#define CY (tft.height() / 2)
#define SW tft.width()
#define SH tft.height()

// ---------- 音频 ----------
Audio audio;
int curVolume = 15;                // 0~21
const char *WEEK_DAYS[] = {"日", "一", "二", "三", "四", "五", "六"};

// ---------- 电台 (name + url; RadioItem 定义在 web_admin.h) ----------
#define FM_URL "http://lhttp.qtfm.cn/live/%lu/64k.mp3"
static String fmUrl(u32_t id) {
    char u[96];
    sprintf(u, FM_URL, id);
    return String(u);
}

// 内置电台 (前 BUILTIN_COUNT 个, 网页不可删除)
static const int BUILTIN_COUNT = 21;
static std::vector<RadioItem> radios = {
    {"清晨音乐台",   fmUrl(4915)},
    {"怀旧好声音",   fmUrl(1223)},
    {"浙江音乐调频", fmUrl(4866)},
    {"厦门音乐广播", fmUrl(1739)},
    {"深圳飞扬971",  fmUrl(1271)},
    {"山东经典音乐", fmUrl(20240)},
    {"湖北经典音乐", fmUrl(1296)},
    {"上海经典947",  fmUrl(267)},
    {"天津TIKI FM",  fmUrl(20003)},
    {"四川城市之音", fmUrl(1111)},
    {"长沙城市之声", fmUrl(4237)},
    {"北京音乐广播", fmUrl(332)},
    {"上海动感101",  fmUrl(274)},
    {"哈尔滨音乐台", fmUrl(839)},
    {"江门旅游之声", fmUrl(1283)},
    {"重庆音乐广播", fmUrl(647)},
    {"郑州音乐广播", fmUrl(4921)},
    {"唐山音乐广播", fmUrl(4871)},
    {"Nice FM",      fmUrl(20033)},
    {"893音乐广播",  fmUrl(4846)},
    // HLS/m3u8 测试台 (AAC in TS, 需要 PSRAM)
    // 用 http 而非 https: ESP32 的 TLS 握手在内存紧张时易失败, 该CDN的http同样可用
    {"CCTV1测试HLS", "http://piccpndali.v.myalicdn.com/audio/cctv1_2.m3u8"},
};
int curIndex = 0;

// ---------- 设置 / 状态 ----------
Preferences prefs;
WiFiPortal portal("ATK-BOX-Setup");
int screenRotation = ATK_DEFAULT_ROTATION;  // 保留: 沿用已保存的横屏设置, 不再提供调整入口
int curTheme = 0;                  // 0=仪表盘主题, 1=FM刻度盘主题
bool configMode = false;           // 主题选择模式 (长按BOOT进入)
bool photoMode = false;            // 看图模式 (K1+K2 同时按进入)
PhotoViewer photos;                // 网络看图

// 屏幕常亮: 背光在 atk_io.begin() 时已打开, 之后不再关闭。
// (自动熄屏功能已移除: 之前的熄屏/唤醒状态机在部分板子上出现按键 toggle 黑屏的怪象)
int screenTimeout = 0;             // 保留变量以兼容 WebAdmin 接口, 恒为 0 = 常亮

WebAdmin admin(radios, curVolume, curIndex, screenTimeout, BUILTIN_COUNT);

long t1s = 0, t10ms = 0;
char buf[128] = {0};

// 诊断: audioI2S 状态消息 (回调写入, loop 显示到屏幕底部)
char gAudioInfo[128] = {0};
volatile unsigned long gAudioInfoMs = 0;

// ---------- 播放守护 ----------
// 流中断时 (m3u8 分片队列耗尽 / 网络掉线) 库只会 stopSong(), 不会自己重连。
// 这里记住"用户想放音"的意图, 停了就自动重连。
bool          playWanted    = false;
unsigned long lastPlayReqMs = 0;
uint8_t       wdRetry       = 0;

// ---------- 软件增益 (数字末级) ----------
// 日志实测: 解码后峰值 ~31000/32767 (94%), 音量 21/21 时 m_limit=1.0,
// 也就是说数字侧已经打满 0dBFS —— 再"小"就只能靠放大并削波来硬顶。
// 这里用库里现成的弱符号钩子 audio_process_i2s (每个样本写 I2S 之前回调),
// 在最后一级做数字增益, 完全不碰 I2S/时钟配置, 不容易再引入杂音。
// 增益 100% = 原样; 200% = +6dB; 400% = +12dB (超过满幅会削波)。
int curGain = 100;                 // 100 ~ 400 (%)

void audio_process_i2s(uint32_t *sample, bool *continueI2S) {
    (void)continueI2S;
    if (curGain <= 100) return;    // 不做任何处理, 保持原样(零风险路径)

    int16_t l = (int16_t)(*sample >> 16);
    int16_t r = (int16_t)(*sample & 0xFFFF);
    int32_t lo = (int32_t)l * curGain / 100;
    int32_t ro = (int32_t)r * curGain / 100;
    if (lo > 32767)  lo = 32767;
    if (lo < -32768) lo = -32768;
    if (ro > 32767)  ro = 32767;
    if (ro < -32768) ro = -32768;
    *sample = ((uint32_t)(uint16_t)(int16_t)lo << 16) | (uint16_t)(int16_t)ro;
}

// 保留接口(网页回调/按键会调用), 但不再操作背光, 仅默认重绘
void wakeScreen() {
    // 屏幕常亮, 无需点亮背光; 不重绘以免打断动画
}

// ============================================================
// 显示辅助
//   主界面由 RadioUI (ui) 负责; splash / 方向设置用 sp 简单绘制
// ============================================================
// 把当前状态同步到仪表盘 (供状态变化时调用)
void refreshUI() {
    if (!ui.ready) return;
    ui.setPlaying(audio.isRunning());
    ui.setRssi(WiFi.RSSI());
}

void showSplash(const char *line1, const char *line2 = nullptr,
                const char *line3 = nullptr) {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawCentreString(line1, CX, CY - 30, FONT16);
    if (line2) tft.drawCentreString(line2, CX, CY, FONT16);
    if (line3) tft.drawCentreString(line3, CX, CY + 30, FONT16);
}

// 主题选择模式界面: 显示当前主题
void showThemeScreen() {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawCentreString("界面主题设置", CX, 20, FONT16);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawCentreString(curTheme == 0 ? "主题 1: 圆环仪表盘" : "主题 2: FM刻度盘", CX, CY - 24, FONT16);
    tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    sprintf(buf, "当前 %d / 2", curTheme + 1);
    tft.drawCentreString(buf, CX, CY + 4, FONT16);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawCentreString("短按:切换主题  长按2秒:保存", CX, SH - 40, FONT16);
}

// ============================================================
// 播放控制
// ============================================================
// URL 规范化: 该 CDN 的 https 在 ESP32 上 TLS 握手因内存不足失败, 而 http 可用。
// 无论地址来自内置列表还是用户手动添加(NVS), 都强制把它转成 http。
static String normalizeUrl(const String& url) {
    String u = url;
    if (u.startsWith("https://piccpndali.v.myalicdn.com/")) {
        u = "http://" + u.substring(8);   // 跳过 "https://" 前8字符
        Serial.printf("[URL] https->http: %s\n", u.c_str());
    }
    return u;
}

// 统一入口: 记录播放意图 + 发起连接 (供看门狗重连使用)
static void startStream(const String &url) {
    lastPlayReqMs = millis();
    playWanted    = true;
    audio.connecttohost(normalizeUrl(url).c_str());
}

void playNext(int offset) {
    if (radios.empty()) return;
    int total = radios.size();
    curIndex += offset;
    if (curIndex >= total) curIndex %= total;
    if (curIndex < 0) curIndex += total;

    startStream(radios[curIndex].url);
    ui.setStation(curIndex, radios.size(), radios[curIndex].name);
    ui.setPlaying(true);
}

// 播放指定电台 (网页调用)
void playIndex(int idx) {
    if (idx < 0 || idx >= (int)radios.size()) return;
    curIndex = idx;
    startStream(radios[curIndex].url);
    ui.setStation(curIndex, radios.size(), radios[curIndex].name);
    ui.setPlaying(true);
}

void setVolAbsolute(int v) {
    if (v < 0) v = 0;
    if (v > 21) v = 21;
    curVolume = v;
    audio.setVolume(curVolume);
    prefs.begin(ADMIN_NS, false);
    prefs.putInt("volume", curVolume);
    prefs.end();
    ui.setVolume(curVolume, 21);
}

void setVol(int offset) {
    setVolAbsolute(curVolume + offset);
}

// 软件增益 100~400% (网页可调, 存 NVS)
void setGainAbsolute(int pct) {
    if (pct < 100) pct = 100;
    if (pct > 400) pct = 400;
    curGain = pct;
    prefs.begin(ADMIN_NS, false);
    prefs.putInt("gain", curGain);
    prefs.end();
    Serial.printf("[AUD] soft gain = %d%%\n", curGain);
}

void setScreenTimeout(int sec) {
    // 自动熄屏功能已移除, 屏幕恒常亮; 保留空函数兼容 WebAdmin 回调
    (void)sec;
}

// ============================================================
// 按键
//   BOOT(K0): 短按 播放/暂停; 长按2秒 进入/保存主题选择
//   主题模式内: 短按 切换主题; 长按2秒 保存并重启
//   K1 短按下一台 / 长按音量+; K2 短按上一台 / 长按音量- (低电平按下)
// ============================================================
void setupBootButton() {
    pinMode(0, INPUT_PULLUP);
}

// 进入/退出看图模式
void togglePhotoMode() {
    if (!photoMode) {
        // 进入: 停止播放, 抓目录列表, 显示第一张
        audio.stopSong();                    // 停止电台 (彻底, 避免EOF回调)
        showSplash("看图模式", "正在获取图片列表...");
        int n = photos.loadList();
        if (n <= 0) {
            showSplash("获取失败", photos.status.c_str(), "双键返回收音机");
            photoMode = true;                // 仍进入, 允许双键退出
            return;
        }
        photoMode = true;
        photos.show(0);
        Serial.printf("[PHOTO] enter, %d images\n", n);
    } else {
        // 退出: 恢复仪表盘和播放
        photoMode = false;
        ui.redraw();
        playNext(0);                         // 重新播放当前台
        Serial.println("[PHOTO] exit");
    }
}

void pollXL9555Keys() {
    if (configMode) return;                 // 主题选择模式下忽略 K1/K2
    static bool k1Last = true, k2Last = true;
    static unsigned long k1Press = 0, k2Press = 0;
    static bool k1Long = false, k2Long = false;
    static unsigned long k1Repeat = 0, k2Repeat = 0;
    // 双键检测: 两键同时按下持续一段时间即触发, 并抑制本次单键动作
    static unsigned long comboStart = 0;
    static bool comboFired = false;
    static bool comboHandled = false;        // 本次双键按压是否已处理
    bool k1 = atk_io.readInput(XL_P_KEY1);   // 按下=LOW
    bool k2 = atk_io.readInput(XL_P_KEY2);
    unsigned long now = millis();

    bool bothDown = (!k1 && !k2);

    // ---- 双键同时按下检测 ----
    if (bothDown) {
        if (comboStart == 0) { comboStart = now; comboFired = false; comboHandled = false; }
        if (!comboFired && (now - comboStart) >= 180) {
            comboFired = true;
            togglePhotoMode();               // 进入/退出看图模式
        }
        k1Last = k1; k2Last = k2;
        return;                              // 双键时不处理单键
    } else {
        // 松开后: 两键都松开才复位 comboFired, 期间抑制单键, 避免误触发翻页
        comboStart = 0;
        if (comboFired) {
            k1Last = k1; k2Last = k2;
            if (k1 && k2) comboFired = false;
            return;
        }
    }

    // ---- 看图模式: 单键短按翻页 ----
    if (photoMode) {
        if (k1 != k1Last && !k1 && !k1Long) {       // K1 按下
            photos.show(photos.index + 1);
        }
        if (k2 != k2Last && !k2 && !k2Long) {       // K2 按下
            photos.show(photos.index - 1);
        }
        k1Last = k1; k2Last = k2;
        return;
    }

    // ---- 收音机模式: 原来的单键逻辑 ----
    // K1
    if (k1 != k1Last) {
        if (!k1) {
            k1Press = now; k1Long = false; k1Repeat = now;
        } else {
            if (!k1Long && (now - k1Press) < 1200) playNext(1);
        }
        k1Last = k1;
    }
    if (!k1 && k1Press && (now - k1Press) >= 1000) {
        k1Long = true;
        if (now - k1Repeat >= 250) { k1Repeat = now; setVol(1); }
    }
    // K2
    if (k2 != k2Last) {
        if (!k2) {
            k2Press = now; k2Long = false; k2Repeat = now;
        } else {
            if (!k2Long && (now - k2Press) < 1200) playNext(-1);
        }
        k2Last = k2;
    }
    if (!k2 && k2Press && (now - k2Press) >= 1000) {
        k2Long = true;
        if (now - k2Repeat >= 250) { k2Repeat = now; setVol(-1); }
    }
}

void pollBootButton() {
    static bool last = true;
    static unsigned long pressStart = 0;
    static bool longFired = false;
    bool cur = digitalRead(0);              // 按下=LOW
    unsigned long now = millis();

    // 按住期间持续检测长按 (不依赖松开沿); 看图模式下忽略
    if (!photoMode && !cur && pressStart && !longFired && (now - pressStart) >= 2000) {
        longFired = true;
        if (!configMode) {
            configMode = true;               // 进入主题选择模式
            showThemeScreen();
            Serial.printf("[ BTN] long press -> theme mode ON, theme=%d\n", curTheme);
        } else {
            // 主题模式下长按: 保存主题并重启
            prefs.begin("netradio", false);
            prefs.putInt("theme", curTheme);
            prefs.end();
            showSplash("主题已保存", "正在重启...");
            delay(800);
            ESP.restart();
        }
    }

    if (cur != last) {
        if (!cur) {                          // 按下沿
            pressStart = now;
            longFired = false;
        } else {                             // 松开沿
            unsigned long held = now - pressStart;
            if (!longFired && held < 2000) {
                // 短按
                if (configMode) {
                    curTheme = (curTheme + 1) % 2;
                    ui.setTheme(curTheme);   // 主题模式下短按可预览切换
                    showThemeScreen();
                    Serial.printf("[ BTN] short press -> theme=%d\n", curTheme);
                } else {
                    audio.pauseResume();
                    ui.setPlaying(audio.isRunning());
                }
            }
            pressStart = 0;
        }
        last = cur;
    }
}

// ============================================================
// 初始化
// ============================================================
void initHardware() {
    Wire.begin(ATK_I2C_SDA, ATK_I2C_SCL);
    atk_io.begin();                       // 功放 + 背光打开, 探测音频芯片

    // ---- 音频通路自检 (只读, 不改任何寄存器) ----
    // XL9555 的 P0.5 读出来一直是 0, 所以 ES8311 初始化被跳过。
    // 这里直接在 I2C 上探一下 0x18 有没有应答, 判断板子到底是
    // "ES8311 编解码器" 还是 "直连 I2S 功放", 音量问题要靠这个结论定性。
    {
        Wire.beginTransmission(ATK_ES8311_ADDR);
        uint8_t ack = (Wire.endTransmission() == 0) ? 1 : 0;
        uint8_t r00 = 0, r31 = 0, r32 = 0;
        if (ack) {
            uint8_t regs[3] = {0x00, 0x31, 0x32};
            uint8_t vals[3] = {0, 0, 0};
            for (int i = 0; i < 3; i++) {
                Wire.beginTransmission(ATK_ES8311_ADDR);
                Wire.write(regs[i]);
                if (Wire.endTransmission(false) == 0 &&
                    Wire.requestFrom((uint8_t)ATK_ES8311_ADDR, (uint8_t)1) == 1) {
                    vals[i] = Wire.read();
                }
            }
            r00 = vals[0]; r31 = vals[1]; r32 = vals[2];
        }
        Serial.printf("[AUD] XL9555_ES8311=%d  I2C18_ack=%d  reg00=%02X reg31=%02X reg32=%02X\n",
                      (int)atk_io.hasES8311(), (int)ack, r00, r31, r32);
    }

    // 读取保存的屏幕方向
    prefs.begin("netradio", true);
    screenRotation = prefs.getInt("rotation", ATK_DEFAULT_ROTATION);  // 沿用已保存的横屏
    curTheme       = prefs.getInt("theme", 0);                        // 读取保存的界面主题
    prefs.end();
    if (screenRotation < 0 || screenRotation > 7) screenRotation = ATK_DEFAULT_ROTATION;
    if (curTheme < 0 || curTheme > 1) curTheme = 0;

    tft.init();
    tft.setRotation(screenRotation);
    tft.setColorDepth(8);
    tft.fillScreen(TFT_BLACK);
    tft.setFont(FONT16);
    sp.setColorDepth(8);
    sp.setFont(FONT16);

    if (atk_io.hasES8311()) {
        atk_codec.begin();                // ES8311 初始化
    }
    // ESP32-audioI2S: BCLK / LRC / DOUT
    audio.setPinout(ATK_I2S_BCLK, ATK_I2S_LRC, ATK_I2S_DOUT);

    // 读取音量 (namespace "admin"); 亮屏时间已移除, 屏幕恒常亮
    prefs.begin(ADMIN_NS, false);
    int  storedVol = prefs.getInt("volume", curVolume);
    curVolume = storedVol;
    if (curVolume < 0 || curVolume > 21) curVolume = 15;
    // 一次性音量修正: 之前存在 NVS 里的音量偏低(每格是平方曲线, 15/21 只有 51% 电平),
    // 这里只修正一次并置标记, 之后用户按 K1/K2 调的档位照旧保存, 不会被每次开机覆盖。
    // volfix2: 上一版(volfix)已经拉满过一次, 但后来被调回 14 了, 这次再拉满一次。
    if (!prefs.getBool("volfix2", false)) {
        curVolume = 21;
        prefs.putInt("volume", curVolume);
        prefs.putBool("volfix2", true);
    }
    prefs.end();
    audio.setVolume(curVolume);
    Serial.printf("[AUD] volume stored=%d applied=%d max=%d\n",
                  storedVol, curVolume, (int)audio.maxVolume());

    // 软件增益 (网页可调, 默认 100% = 不处理)
    prefs.begin(ADMIN_NS, true);
    curGain = prefs.getInt("gain", 100);
    prefs.end();
    if (curGain < 100) curGain = 100;
    if (curGain > 400) curGain = 400;
    Serial.printf("[AUD] soft gain = %d%%\n", curGain);

    // 载入自定义电台, 接在内置电台后面
    admin.loadCustomStations();

    // 后台网页回调
    admin.onPlay    = playIndex;
    admin.onVolume  = setVolAbsolute;
    admin.onTimeout = setScreenTimeout;
    admin.onWake    = wakeScreen;
    admin.onGain    = setGainAbsolute;
    admin.pGain     = &curGain;

    // 初始化 UI (此时电台列表已完整), 应用保存的主题
    ui.begin(SW, SH, curTheme);
    photos.begin(SW, SH);                  // 看图模式
    ui.setStation(0, radios.size(), radios.size() ? radios[0].name : "网络电台", true);
    ui.setVolume(curVolume, 21, true);
    ui.setPlaying(false);

    setupBootButton();
}

void connectWiFi() {
    // 1) 尝试连接已存 WiFi
    String ssid, pass;
    if (portal.load(ssid, pass) && portal.tryConnect(ssid, pass)) {
        return;                            // 连上了
    }

    // 2) 连不上 -> 开热点, 网页配网
    showSplash("配网模式", "连接热点 ATK-BOX-Setup", "然后打开 192.168.4.1");
    portal.startConfigPortal();            // 阻塞直到用户提交

    // 3) 用户提交后重启, 用新账号连接
    showSplash("已保存 WiFi", "正在重启...");
    delay(800);
    ESP.restart();
}

void setupOTA() {
    ArduinoOTA.onStart([] {
        audio.stopSong();
        showSplash("软件升级", "请勿断电...");
    });
    ArduinoOTA.onProgress([](u32_t pro, u32_t total) {
        sprintf(buf, "升级进度: %u / %u", pro, total);
        sp.createSprite(SW, 20);
        sp.drawCentreString(buf, CX, 0);
        sp.pushSprite(0, SH / 2);
        sp.deleteSprite();
    });
    ArduinoOTA.onEnd([] { showSplash("升级成功", "正在重启..."); });
    ArduinoOTA.onError([](ota_error_t e) { ESP.restart(); });
    ArduinoOTA.begin();
}

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("ATK ESP32S3 BOX NetRadio boot");

    initHardware();

    // PSRAM 自检 (m3u8 播放必需), 开机显示 1.5 秒
    {
        bool ps = psramFound();
        char psBuf[40];
        if (ps) snprintf(psBuf, sizeof(psBuf), "可用 %dMB", (int)(ESP.getPsramSize()/1024/1024));
        else    snprintf(psBuf, sizeof(psBuf), "未启用");
        showSplash("PSRAM 自检", ps ? "已启用" : "未启用(m3u8不可用)", psBuf);
        Serial.printf("[PSRAM] found=%d size=%d\n", ps, (int)ESP.getPsramSize());
        delay(1500);
    }

    connectWiFi();
    configTime(8 * 3600, 0, "ntp6.aliyun.com", "cn.ntp.org.cn", "ntp.ntsc.ac.cn");

    setupOTA();
    admin.begin();                         // 启动后台管理网页

    // 显示后台管理地址 2 秒, 然后进入仪表盘
    showSplash("后台管理地址", WiFi.localIP().toString().c_str());
    delay(2000);

    playNext(0);                           // 触发仪表盘首次绘制
    Serial.printf("WiFi=%s  ES8311=%d  IP=%s  rotation=%d\n",
                  WiFi.status() == WL_CONNECTED ? "OK" : "FAIL",
                  atk_io.hasES8311(), WiFi.localIP().toString().c_str(),
                  screenRotation);
}

void loop() {
    audio.loop();
    ArduinoOTA.handle();
    admin.handle();                        // 处理后台网页请求

    unsigned long now = millis();
    if (now - t10ms >= 10) { t10ms = now; pollXL9555Keys(); pollBootButton(); }

    // ---- 播放守护: 库自己停了(分片队列耗尽/网络掉线)就自动重连 ----
    if (audio.isRunning()) wdRetry = 0;
    if (!photoMode && !configMode && playWanted && !audio.isRunning()
        && (now - lastPlayReqMs > 8000) && wdRetry < 30) {
        wdRetry++;
        Serial.printf("[WD] 播放已停止, 自动重连 (%u)\n", wdRetry);
        lastPlayReqMs = now;
        audio.connecttohost(normalizeUrl(radios[curIndex].url).c_str());
        ui.setPlaying(true);
    }

    // ---- 诊断: 每 5 秒打印一次状态 (不含任何引脚操作, 不影响音频) ----
    static unsigned long tDiag = 0;
    static unsigned long loopsDiag = 0, tLoopDiag = 0;
    loopsDiag++;
    if (now - tDiag >= 5000) {
        tDiag = now;
        float lps = (now != tLoopDiag) ? (loopsDiag * 1000.0f / (float)(now - tLoopDiag)) : 0.0f;
        tLoopDiag = now;
        loopsDiag = 0;
        Serial.printf("[DIAG] up=%lus sr=%lu ch=%d run=%d heap=%u loop=%.0f/s\n",
                      now / 1000, (unsigned long)audio.getSampleRate(),
                      (int)audio.getChannels(), (int)audio.isRunning(),
                      (unsigned)ESP.getFreeHeap(), lps);
    }

    // 主界面: 推进动画 + 每秒更新时间/信号
    // 主题选择模式 / 看图模式时不重绘, 避免覆盖当前画面
    if (!configMode && !photoMode) {
        ui.tick();
        if (now - t1s >= 1000) {
            t1s = now;
            ui.setRssi(WiFi.RSSI());
            ui.setPlaying(audio.isRunning());
            ui.redraw();                   // 刷新时间显示
        }
    }

    // 诊断条: 把最近一条 audioI2S 状态显示在屏幕底部 (调试 m3u8)
    // 注意: 必须"内容变化才重绘 + 限速", 否则 m3u8 每 10 秒一条消息会让这条 15 秒窗口
    //       几乎常亮, 每次 loop 都 fillRect+drawString, 把主循环频率拖到 60Hz 左右,
    //       进而限制 TS 数据搬运速度 -> 音频欠载变慢。
    if (!configMode && !photoMode && gAudioInfo[0] && (now - gAudioInfoMs < 15000)) {
        static char lastDrawn[128] = {0};
        static unsigned long lastDrawMs = 0;
        if (strcmp(lastDrawn, gAudioInfo) != 0 && (now - lastDrawMs >= 250)) {
            lastDrawMs = now;
            strncpy(lastDrawn, gAudioInfo, sizeof(lastDrawn) - 1);
            lastDrawn[sizeof(lastDrawn) - 1] = '\0';
            tft.setTextDatum(textdatum_t::top_left);
            tft.setFont(&fonts::efontCN_16);
            tft.fillRect(0, SH - 16, SW, 16, TFT_BLACK);
            tft.setTextColor(TFT_YELLOW, TFT_BLACK);
            String msg = String(gAudioInfo);
            if (msg.length() > 40) msg = msg.substring(0, 40);
            tft.drawString(msg, 2, SH - 16);
        }
    }
}

// ---------- audioI2S 回调 ----------
// 诊断: 把库的状态消息存下来显示在屏幕底部 (调试 m3u8 用)
void audio_info(const char *info) {
    Serial.printf("[%lus] %s\n", (unsigned long)(millis() / 1000), info);  // 带时间戳, 便于算每段耗时
    strncpy(gAudioInfo, info, sizeof(gAudioInfo) - 1);
    gAudioInfo[sizeof(gAudioInfo) - 1] = '\0';
    gAudioInfoMs = millis();
}
void audio_eof_mp3(const char *info) { if (!photoMode) playNext(1); }  // 播放结束自动下一台(看图模式忽略)
