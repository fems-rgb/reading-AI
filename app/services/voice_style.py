"""A6 角色声线：同一台本机 TTS，按角色做音高/语速/音色变化。

不下载任何模型：先用本机 TTS 合成原声，再用 ffmpeg 做变声（升/降调、
回补语速、加轻微颤音），离线可用、可单测。想要更接近动画原声，可把
TTS_MODE 切成 piper 并放入本地模型，接口不变。
"""

from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

# pitch：音高倍数（>1 更尖，<1 更低沉）
# speed：整体语速倍数（1 = 与原声一样快）
# vibrato：ffmpeg vibrato 参数，机器人声加一点机械颤音
PROFILES: dict[str, dict] = {
    "storyteller": {"label": "讲故事", "pitch": 1.0, "speed": 1.0},
    "bunny": {"label": "小兔", "pitch": 1.26, "speed": 1.04},
    "bear": {"label": "小熊", "pitch": 0.86, "speed": 0.95},
    "robot": {"label": "机器人", "pitch": 1.02, "speed": 1.0, "vibrato": "f=6:d=0.25"},
    "fairy": {"label": "小精灵", "pitch": 1.42, "speed": 1.08},
    "panda": {"label": "熊猫老师", "pitch": 0.93, "speed": 0.92},
}


def normalize(name: str) -> str:
    """认不出的名字退回讲故事，不让一个错配置把整条语音链弄断。"""
    key = (name or "").strip().lower()
    return key if key in PROFILES else "storyteller"


def describe(name: str) -> dict:
    key = normalize(name)
    return {"name": key, **PROFILES[key]}


def is_neutral(name: str) -> bool:
    return normalize(name) == "storyteller"


def _tempo(pitch: float, speed: float) -> float:
    """asetrate 会把时长按 pitch 缩短，atempo 回补后再乘目标语速。"""
    value = speed / pitch
    return max(0.5, min(2.0, round(value, 4)))


def apply(name: str, wav: bytes, ffmpeg: str = "ffmpeg", timeout: float = 30.0) -> bytes:
    """把一段 WAV 变成该角色的声线；失败抛 RuntimeError，由调用方决定是否退回原声。"""
    key = normalize(name)
    profile = PROFILES[key]
    if key == "storyteller" or not wav:
        return wav
    pitch = float(profile["pitch"])
    tempo = _tempo(pitch, float(profile.get("speed") or 1.0))
    chain = (
        f"aresample=16000,asetrate=16000*{pitch},aresample=16000,atempo={tempo}"
    )
    if profile.get("vibrato"):
        chain += f",vibrato={profile['vibrato']}"
    with tempfile.TemporaryDirectory(prefix="reading-ai-voice-") as folder:
        source = Path(folder) / "in.wav"
        target = Path(folder) / "out.wav"
        source.write_bytes(wav)
        command = [
            ffmpeg, "-y", "-loglevel", "error",
            "-i", str(source),
            "-af", chain,
            "-ac", "1", "-ar", "16000", "-c:a", "pcm_s16le",
            str(target),
        ]
        try:
            subprocess.run(command, check=True, capture_output=True, timeout=timeout)
        except (OSError, subprocess.SubprocessError) as exc:
            detail = ""
            if isinstance(exc, subprocess.CalledProcessError) and exc.stderr:
                detail = exc.stderr.decode("utf-8", "ignore").strip()[:120]
            raise RuntimeError(f"变声失败：{detail or exc}") from exc
        if not target.exists() or target.stat().st_size <= 44:
            raise RuntimeError("变声没有生成有效音频")
        return target.read_bytes()
