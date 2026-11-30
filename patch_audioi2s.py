#!/usr/bin/env python3
"""
补丁: ESP32-audioI2S 3.0.8 的 m3u8 单分片直播流停止问题。

问题: m3u8_findMediaSeqInURL() 要求播放列表至少有 3 行 #EXTINF,
      否则返回 UINT64_MAX -> stopSong()。但 CCTV 这类直播 m3u8
      每次只列 1 个分片, 播几段后就停止。

修复: 在函数开头优先解析播放列表里明确给出的 #EXT-X-MEDIA-SEQUENCE:N,
      直接返回 N; 只有该行不存在时才回退到原来的"从分片名推算"逻辑。

must run after `pio pkg install` / first pio run has fetched libs.
We run it BEFORE `pio run` but AFTER forcing lib download via `pio pkg install`.
"""
import os, sys, glob

# 找 Audio.cpp (在 .pio/libdeps/<env>/ESP32-audioI2S/src/Audio.cpp)
# 用 os.walk 因为 glob 的 ** 默认不匹配以 . 开头的 .pio 目录
path = None
for root, dirs, files in os.walk("."):
    # 跳过无关目录加速
    dirs[:] = [d for d in dirs if d not in (".git", "node_modules")]
    if "ESP32-audioI2S" in root and "Audio.cpp" in files and root.endswith("src"):
        path = os.path.join(root, "Audio.cpp")
        break
if not path:
    print("[patch] Audio.cpp not found, skip")
    sys.exit(0)
print(f"[patch] patching {path}")
src = open(path, encoding="utf-8", errors="ignore").read()

NEEDLE = """uint64_t Audio::m3u8_findMediaSeqInURL(){ // We have no clue what the media sequence is

    char* pEnd;"""

PATCH = """uint64_t Audio::m3u8_findMediaSeqInURL(){ // We have no clue what the media sequence is

    // [PATCH] 优先使用播放列表中明确的 #EXT-X-MEDIA-SEQUENCE:N
    // 兼容单分片直播流(原逻辑要求>=3个分片, 否则播几段就stop)
    for(uint16_t p=0; p<m_playlistContent.size(); p++){
        if(startsWith(m_playlistContent[p], "#EXT-X-MEDIA-SEQUENCE:")){
            const char* sq = m_playlistContent[p] + strlen("#EXT-X-MEDIA-SEQUENCE:");
            uint64_t seq = strtoull(sq, NULL, 10);
            if(seq > 0){ return seq; }
        }
    }

    char* pEnd;"""

if NEEDLE in src:
    src = src.replace(NEEDLE, PATCH, 1)
    print("[patch] patch1 applied")
elif "[PATCH] 优先使用播放列表" in src:
    print("[patch] patch1 already applied")
else:
    print("[patch] WARNING: patch1 target not found", file=sys.stderr)
    sys.exit(1)

# ---- 补丁2: 分片入队不依赖序号字符串匹配 ----
# 原逻辑: f_mediaSeq_found 时必须 indexOf(tmp, xMedSeq字符串)>0 才入队;
# 但直播分片名里数字会跳变, 匹配失败->队列空->返回NULL->停止。
# 改为和 else 分支一样用 hash 去重, 任何分片都能入队。
NEEDLE2 = """                if(f_mediaSeq_found){
                    lltoa(xMedSeq, llasc, 10);
                    if(indexOf(tmp, llasc) > 0){
                        m_playlistURL.insert(m_playlistURL.begin(), strdup(tmp));
                        xMedSeq++;
                    }
                }
                else{ // without mediaSeqNr, with hash"""

PATCH2 = """                if(true){ // [PATCH2] 用hash去重替代序号匹配, 兼容序号跳变的直播流
                    uint32_t hash = simpleHash(tmp);
                    bool known = false;
                    for(int i = 0; i < (int)m_hashQueue.size(); i++){
                        if(hash == m_hashQueue[i]){ known = true; break; }
                    }
                    if(!known){
                        m_hashQueue.insert(m_hashQueue.begin(), hash);
                        m_playlistURL.insert(m_playlistURL.begin(), strdup(tmp));
                    }
                    if(m_hashQueue.size() > 20) m_hashQueue.pop_back();
                }
                else{ // without mediaSeqNr, with hash"""

if NEEDLE2 in src:
    src = src.replace(NEEDLE2, PATCH2, 1)
    print("[patch] patch2 applied")
elif "[PATCH2]" not in src:
    print("[patch] WARNING: patch2 target not found", file=sys.stderr)

# ---- 补丁3: MCLK 倍数 128 -> 256 ----
# 库代码写 MCLK_MULTIPLE_128, 但同行注释写 "mclk = sample_rate * 256",
# 且小智官方同板型 ES8311 用 I2S_MCLK_MULTIPLE_256。
# 本板 ES8311 从 BCLK 取时钟(slave), bclk_div=4, 用 256 与之匹配,
# 修复 AAC(48k)播放音调变低/速度变慢(约0.92倍=44100/48000)。
cnt = src.count("I2S_MCLK_MULTIPLE_128")
if cnt:
    src = src.replace("I2S_MCLK_MULTIPLE_128", "I2S_MCLK_MULTIPLE_256")
    print(f"[patch] patch3 applied ({cnt} occurrences 128->256)")
else:
    print("[patch] patch3: no 128 found (already 256?)")

# ---- 补丁4: 记住 m3u8 播放列表地址 ----
# 媒体播放列表(没有 #EXT-X-STREAM-INF)时 m_lastM3U8host 只在 m3u8redirection()
# 里赋值, 一直是 NULL。分片队列耗尽后上游 httpPrint(NULL) 就打印
# "Hostaddress is empty" 并 stopSong()。这里在第一次解析时把地址记下来。
NEEDLE4 = """    if(m_f_firstM3U8call){
        m_f_firstM3U8call = false;
        xMedSeq = 0;
        f_mediaSeq_found = false;
    }"""

PATCH4 = """    if(m_f_firstM3U8call){
        m_f_firstM3U8call = false;
        xMedSeq = 0;
        f_mediaSeq_found = false;
    }
    // [PATCH4] 记录播放列表地址(仅媒体播放列表, 无 STREAM-INF 时 m_lastM3U8host 一直为空)
    if(!m_lastM3U8host && m_lastHost && indexOf(m_lastHost, ".m3u8") > 0){
        m_lastM3U8host = strdup(m_lastHost);
    }"""

if "[PATCH4]" in src:
    print("[patch] patch4 already applied")
elif NEEDLE4 in src:
    src = src.replace(NEEDLE4, PATCH4, 1)
    print("[patch] patch4 applied")
else:
    print("[patch] WARNING: patch4 target not found", file=sys.stderr)

# ---- 补丁5: 播放列表响应的 content-type 不能沿用上一段的 AAC 解码器 ----
# 分片队列耗尽后库会 httpPrint(播放列表地址) 重新拉取, 但此时 m_codec 仍是
# CODEC_AAC, parseHttpResponseHeader 的 lastToDo 判定 `m_codec != CODEC_NONE`
# 会把播放列表文本当成音频数据喂给 TS 解析器, 于是播 40 秒就"卡死/断开"。
# 在 CT_M3U8 分支把 m_codec 复位, 重新进入 AUDIO_PLAYLISTINIT。
NEEDLE5 = """        case CT_M3U8:
            m_playlistFormat = FORMAT_M3U8;
            break;"""

PATCH5 = """        case CT_M3U8:
            m_playlistFormat = FORMAT_M3U8;
            m_codec = CODEC_NONE;   // [PATCH5] 这是播放列表, 不是音频数据
            break;"""

if NEEDLE5 in src:
    src = src.replace(NEEDLE5, PATCH5, 1)
    print("[patch] patch5 applied")
elif "[PATCH5]" in src:
    print("[patch] patch5 already applied")
else:
    print("[patch] WARNING: patch5 target not found", file=sys.stderr)

# ---- 补丁6: 打印 setSampleRate 各步返回值 ----
# 库忽略了 I2Sstop / reconfig / I2Sstart 的返回值, 时钟切换失败时毫无痕迹,
# 表现为一直停在初始化时的 44100Hz -> 48k 流播放变慢变调(0.92倍)。
NEEDLE6 = """    m_i2s_std_cfg.clk_cfg.sample_rate_hz = sampRate;
    I2Sstop(0);
    i2s_channel_reconfig_std_clock(m_i2s_tx_handle, &m_i2s_std_cfg.clk_cfg);
    I2Sstart(0);"""

PATCH6 = """    m_i2s_std_cfg.clk_cfg.sample_rate_hz = sampRate;
    esp_err_t sr_e1 = I2Sstop(0);
    esp_err_t sr_e2 = i2s_channel_reconfig_std_clock(m_i2s_tx_handle, &m_i2s_std_cfg.clk_cfg);
    esp_err_t sr_e3 = I2Sstart(0);
    AUDIO_INFO("setSampleRate %lu Hz (stop %d, reconfig %d, start %d)",
               (long unsigned int)sampRate, (int)sr_e1, (int)sr_e2, (int)sr_e3);"""

if NEEDLE6 in src:
    src = src.replace(NEEDLE6, PATCH6, 1)
    print("[patch] patch6 applied")
elif "[patch6]" in src or "sr_e2" in src:
    print("[patch] patch6 already applied")
else:
    print("[patch] WARNING: patch6 target not found", file=sys.stderr)

# ---- 补丁7: 统计真实输出帧率 ----
# playSample() 每帧都 i2s_channel_write(...,4字节,timeout=0), 能否写进去由 DMA 空位决定,
# 也就是由 LRCK 节奏决定。统计"每秒成功写入的帧数"就等于真实采样率,
# 与 getSampleRate()(配置值) 对比即可判断 I2S 时钟到底切没切过去。
# 纯软件计数, 不碰任何引脚, 不会引入杂音。
NEEDLE7 = """    if(m_i2s_bytesWritten < 4) { // no more space in dma buffer  --> break and try it later
        return false;
    }
    return true;"""

PATCH7 = """    if(m_i2s_bytesWritten < 4) { // no more space in dma buffer  --> break and try it later
        return false;
    }
    // [PATCH7] 统计实际输出帧率(受 DMA/LRCK 节奏约束)
    {
        static uint32_t p7_frames = 0;
        static uint32_t p7_t0 = 0;
        p7_frames++;
        if((p7_frames & 0x0FFF) == 0) {
            uint32_t p7_now = millis();
            if(p7_t0 == 0) p7_t0 = p7_now;
            if(p7_now - p7_t0 >= 5000) {
                AUDIO_INFO("i2s out %lu Hz (cfg %lu)",
                           (long unsigned int)((uint64_t)p7_frames * 1000 / (p7_now - p7_t0)),
                           (long unsigned int)getSampleRate());
                p7_frames = 0;
                p7_t0 = p7_now;
            }
        }
    }
    return true;"""

if "[PATCH7]" in src:
    print("[patch] patch7 already applied")
elif NEEDLE7 in src:
    src = src.replace(NEEDLE7, PATCH7, 1)
    print("[patch] patch7 applied")
else:
    print("[patch] WARNING: patch7 target not found", file=sys.stderr)

# ---- 补丁9: TS 直播流每次只搬 1 个 188 字节包, 吞吐被主循环频率限死 ----
# 原实现: processWebStreamTS() 里读一次 _client->read() 就处理 1 个 TS 包然后返回,
# 上限 = 188 字节 x loop 频率. 主循环约 60 次/秒时只有 ~11 KB/s (~90 kbps),
# 而 CCTV 这类 m3u8/AAC 流需要 124 kbps -> 持续欠载 -> DMA 补零 ->
# 声音变慢、发闷、每段 10 秒的内容要 13.3 秒才播完 (i2s out 恒定 36kHz 而不是 48kHz)。
# 64kbps 的 MP3 台因为有余量所以一直正常, 正好解释"只有 m3u8 慢"。
# 改为一次尽量多搬(最多 96 包), 直到无数据或缓冲快满, 并打印实际输入吞吐。
NEEDLE9 = """    availableBytes = _client->available();
    if(availableBytes) {
        uint8_t readedBytes = 0;
        if(m_f_chunked) chunkSize = chunkedDataTransfer(&readedBytes);
        int res = _client->read(ts_packet + ts_packetPtr, ts_packetsize - ts_packetPtr);
        if(res > 0) {
            ts_packetPtr += res;
            byteCounter += res;
            if(ts_packetPtr < ts_packetsize) return;
            ts_packetPtr = 0;"""

PATCH9 = """    availableBytes = _client->available();
    if(availableBytes) {
        uint8_t readedBytes = 0;
        if(m_f_chunked) chunkSize = chunkedDataTransfer(&readedBytes);
        // [PATCH9] 一次尽量多搬 TS 包, 不再受主循环频率限制
        uint16_t ts_pkts9 = 0;
        while(ts_pkts9 < 96) {
            if(InBuff.freeSpace() < 1024) break;      // 缓冲快满, 交给解码器消费
            if(_client->available() <= 0) break;
            int res = _client->read(ts_packet + ts_packetPtr, ts_packetsize - ts_packetPtr);
            if(res <= 0) break;
            ts_packetPtr += res;
            byteCounter += res;
            if(ts_packetPtr < ts_packetsize) continue;  // 包未凑满, 继续读
            ts_packetPtr = 0;
            ts_pkts9++;"""

if "[PATCH9]" in src:
    print("[patch] patch9 already applied")
elif NEEDLE9 in src:
    src = src.replace(NEEDLE9, PATCH9, 1)
    print("[patch] patch9 applied")
else:
    print("[patch] WARNING: patch9 target not found", file=sys.stderr)

# 补丁9b: while 结束时打印 TS 输入吞吐; 并在读完一个分片时立刻 break
NEEDLE9B = """            if(byteCounter == m_contentlength || byteCounter == chunkSize) {
                f_chunkFinished = true;
                byteCounter = 0;
            }
            if(byteCounter > m_contentlength) log_e("byteCounter overflow");
        }
    }
    if(f_chunkFinished) {
        if(m_f_psramFound) {"""

PATCH9B = """            if(byteCounter == m_contentlength || byteCounter == chunkSize) {
                f_chunkFinished = true;
                byteCounter = 0;
                break;          // [PATCH9] 本分片读完, 不要越界读下一个 chunk
            }
            if(byteCounter > m_contentlength) log_e("byteCounter overflow");
        }
        {   // [PATCH9] TS 输入吞吐
            static uint32_t p9_pkts = 0;
            static uint32_t p9_t0 = 0;
            p9_pkts += ts_pkts9;
            uint32_t p9_now = millis();
            if(p9_t0 == 0) p9_t0 = p9_now;
            if(p9_now - p9_t0 >= 5000) {
                uint32_t el = p9_now - p9_t0;
                AUDIO_INFO("ts in %lu pkt/s (%lu KB/s)",
                           (long unsigned int)((uint64_t)p9_pkts * 1000 / el),
                           (long unsigned int)((uint64_t)p9_pkts * 188 * 1000 / el / 1024));
                p9_pkts = 0;
                p9_t0 = p9_now;
            }
        }
    }
    if(f_chunkFinished) {
        if(m_f_psramFound) {"""

if "[PATCH9] TS 输入吞吐" in src:
    print("[patch] patch9b already applied")
elif NEEDLE9B in src:
    src = src.replace(NEEDLE9B, PATCH9B, 1)
    print("[patch] patch9b applied")
else:
    print("[patch] WARNING: patch9b target not found", file=sys.stderr)

# ---- 补丁10: 电平统计 (定位"声音特别小") ----
# 每 5 秒输出一次: 解码后的峰值(原始 16bit) 与 经过音量系数后的峰值(实际写进 I2S 的值)。
#   raw 已接近 32767, out 很小  -> 是音量系数/硬件增益问题
#   raw 本身就小                -> 是音源/解码输出电平低, 需要软件增益
NEEDLE10 = """int32_t Audio::Gain(int16_t s[2]) {
    int32_t v[2];

    /* important: these multiplications must all be signed ints, or the result will be invalid */
    v[LEFTCHANNEL] = s[LEFTCHANNEL] * m_limit_left;
    v[RIGHTCHANNEL] = s[RIGHTCHANNEL] * m_limit_right;
"""

PATCH10 = """int32_t Audio::Gain(int16_t s[2]) {
    int32_t v[2];

    /* important: these multiplications must all be signed ints, or the result will be invalid */
    v[LEFTCHANNEL] = s[LEFTCHANNEL] * m_limit_left;
    v[RIGHTCHANNEL] = s[RIGHTCHANNEL] * m_limit_right;
    {   // [PATCH10] 电平统计: 解码峰值 vs 实际输出峰值
        static int32_t p10_raw = 0, p10_out = 0;
        static uint32_t p10_t0 = 0;
        int32_t a = abs((int)s[LEFTCHANNEL]); if(a > p10_raw) p10_raw = a;
        int32_t b = abs((int)v[LEFTCHANNEL]); if(b > p10_out) p10_out = b;
        uint32_t n10 = millis();
        if(p10_t0 == 0) p10_t0 = n10;
        if(n10 - p10_t0 >= 5000) {
            AUDIO_INFO("level raw %ld out %ld (of 32767) vol %d/%d",
                       (long)p10_raw, (long)p10_out, (int)m_vol, (int)m_vol_steps);
            p10_raw = 0; p10_out = 0; p10_t0 = n10;
        }
    }
"""

if "[PATCH10]" in src:
    print("[patch] patch10 already applied")
elif NEEDLE10 in src:
    src = src.replace(NEEDLE10, PATCH10, 1)
    print("[patch] patch10 applied")
else:
    print("[patch] WARNING: patch10 target not found", file=sys.stderr)

open(path, "w", encoding="utf-8").write(src)
print("[patch] done")
