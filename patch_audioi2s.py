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

open(path, "w", encoding="utf-8").write(src)
print("[patch] done")
