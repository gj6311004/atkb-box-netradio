#pragma once
// ============================================================
// 网络看图模式
//   从 http://198.46.215.63:18080/image/ 抓取目录列表,
//   解析出所有 .jpg 文件; 翻页时按需下载单张并缩放到屏幕显示。
//
//   注意: 必须用带尾斜杠的 /image/, 否则服务器 301 重定向会丢掉 18080 端口。
//
//   内存: JPEG 缓冲用 PSRAM (8MB)。目录列表只存文件名(URL编码原样), 不预下载图片。
// ============================================================
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <esp32-hal-psram.h>       // ps_malloc
#include <vector>
#include <LovyanGFX.hpp>

extern LGFX tft;

class PhotoViewer {
public:
    // 服务器地址 (带尾斜杠! 不带会被301重定向丢掉端口)
    static constexpr const char* BASE_URL = "http://198.46.215.63:18080/image/";

    std::vector<String> files;           // URL 编码的文件名 (相对路径)
    int index = 0;
    bool ready = false;                  // 列表是否已加载
    String status = "";                  // 最近状态/错误

    uint8_t *jpgBuf = nullptr;           // PSRAM 缓冲
    size_t   jpgCap = 0;
    int W = 320, H = 240;

    void begin(int w, int h) {
        W = w; H = h;
    }

    // URL 解码 (%20 -> 空格, %E4%B8%AD -> 中)
    static String urlDecode(const String& s) {
        String out;
        out.reserve(s.length());
        for (size_t i = 0; i < s.length(); i++) {
            if (s[i] == '%' && i + 2 < s.length()) {
                char h1 = s[i+1], h2 = s[i+2];
                auto hv = [](char c)->int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    return -1;
                };
                int a = hv(h1), b = hv(h2);
                if (a >= 0 && b >= 0) {
                    out += (char)((a << 4) | b);
                    i += 2;
                    continue;
                }
            }
            out += s[i];
        }
        return out;
    }

    // 抓取目录列表, 返回图片数量 (<0 表示失败)
    int loadList() {
        files.clear();
        ready = false;
        if (WiFi.status() != WL_CONNECTED) {
            status = "未连接 WiFi";
            return -1;
        }
        HTTPClient http;
        http.begin(BASE_URL);
        http.setTimeout(15000);
        int code = http.GET();
        if (code != 200) {
            status = "列表获取失败 HTTP " + String(code);
            http.end();
            return -1;
        }
        String html = http.getString();
        http.end();

        // 解析 <a href="xxx.jpg"> 和 <a href="xxx.JPG">
        int pos = 0;
        while (true) {
            int a = html.indexOf("href=\"", pos);
            if (a < 0) break;
            a += 6;
            int b = html.indexOf('\"', a);
            if (b < 0) break;
            String href = html.substring(a, b);
            // 只看 jpg 图片, 跳过目录(/)和上级(..)
            if ((href.endsWith(".jpg") || href.endsWith(".JPG") ||
                 href.endsWith(".jpeg") || href.endsWith(".JPEG")) &&
                !href.startsWith("/") && !href.startsWith("..")) {
                files.push_back(href);
            }
            pos = b + 1;
        }
        if (files.empty()) {
            status = "未找到图片";
            return -1;
        }
        ready = true;
        index = 0;
        status = "共 " + String(files.size()) + " 张";
        return files.size();
    }

    // 确保 PSRAM 缓冲足够大
    bool ensureBuf(size_t need) {
        if (jpgBuf && jpgCap >= need) return true;
        if (jpgBuf) free(jpgBuf);
        jpgBuf = (uint8_t*)ps_malloc(need);
        if (!jpgBuf) jpgBuf = (uint8_t*)malloc(need);
        if (!jpgBuf) { jpgCap = 0; return false; }
        jpgCap = need;
        return true;
    }

    // 下载指定图片到缓冲, 返回字节数 (<0 失败)
    int download(int idx) {
        if (!ready || idx < 0 || idx >= (int)files.size()) return -1;
        if (WiFi.status() != WL_CONNECTED) { status = "未连接 WiFi"; return -1; }

        String url = String(BASE_URL) + files[idx];
        HTTPClient http;
        http.begin(url);
        http.setTimeout(20000);
        int code = http.GET();
        if (code != 200) {
            status = "图片下载失败 " + String(code);
            http.end();
            return -1;
        }
        // 用 getString() 一次性读入 (String 按长度存取, 二进制 0x00 安全)
        String payload = http.getString();
        http.end();
        size_t len = payload.length();
        if (len < 10 || len > 2 * 1024 * 1024) {  // 限制 2MB 以内
            status = "图片过大或数据不足";
            return -1;
        }
        if (!ensureBuf(len)) { status = "内存不足"; return -1; }
        memcpy(jpgBuf, payload.c_str(), len);
        status = "OK";
        return (int)len;
    }

    // 显示当前图片 (下载 + 解码 + 居中缩放)
    bool show(int idx) {
        if (!ready) return false;
        index = idx;
        if (index < 0) index = files.size() - 1;
        if (index >= (int)files.size()) index = 0;

        tft.fillScreen(0x0000);
        tft.setTextColor(0xFFFF, 0x0000);
        tft.setFont(&fonts::efontCN_16);
        tft.drawCentreString("载入中...", W / 2, H / 2, &fonts::efontCN_16);

        int len = download(index);
        if (len < 0) return false;

        // 顶部预留 20px 标题栏, 图片区域按 maxWidth/maxHeight 等比缩放
        int imgY = 20;
        int imgH = H - imgY - 14;
        // 关键: scale_x/scale_y 都传 0 才会触发 LovyanGFX 自动等比缩放
        // (传默认 scale_x=1 会导致 zoom 固定 1.0, 图片按原尺寸只显示左上角!)
        tft.setTextDatum(textdatum_t::top_left);
        bool ok = tft.drawJpg(jpgBuf, len, 0, imgY, W, imgH, 0, 0, 0.0f, 0.0f);

        // 顶部标题栏: 解码后的文件名 + 页码
        tft.fillRect(0, 0, W, 20, 0x0000);
        tft.setTextColor(0x07E0, 0x0000);          // 绿色
        String name = urlDecode(files[index]);
        char title[24];
        snprintf(title, sizeof(title), "%d/%d", index + 1, (int)files.size());
        tft.setTextDatum(textdatum_t::top_left);   // drawJpg 可能改了对齐, 这里重设
        tft.drawString(title, 8, 2);                // x=8, 避免靠边被裁
        // 文件名可能很长, 截断显示
        tft.setTextColor(0xFFFF, 0x0000);
        int maxChars = (W - 90) / 9;
        if (name.length() > (size_t)maxChars) name = name.substring(0, maxChars) + "...";
        tft.setTextDatum(textdatum_t::top_right);
        tft.drawString(name, W - 4, 2);

        // 底部提示
        tft.setTextDatum(textdatum_t::top_center);
        tft.setTextColor(0x8410, 0x0000);
        tft.drawString("K1/K2 翻页  双键返回", W / 2, H - 15);

        return ok;
    }

    int count() const { return files.size(); }
};
