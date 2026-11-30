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

if NEEDLE not in src:
    if "[PATCH] 优先使用播放列表" in src:
        print("[patch] already patched, skip")
        sys.exit(0)
    print("[patch] WARNING: target not found, patch failed", file=sys.stderr)
    sys.exit(1)

src = src.replace(NEEDLE, PATCH, 1)
open(path, "w", encoding="utf-8").write(src)
print("[patch] done")
