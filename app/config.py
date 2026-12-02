"""运行时配置：只读环境变量 + .env，不引入额外依赖。

设计原则（规范 §6）：默认完全离线。所有模型地址都必须在园内网，
由 guard.py 在每次出站前强制校验，配置写错也不会把数据送出去。
"""

from __future__ import annotations

import os
import secrets
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ENV_FILE = ROOT / ".env"


def _load_env_file() -> None:
    """极简 .env 解析：不覆盖已存在的真实环境变量。

    兼容 Windows 记事本 / PowerShell 写出的 UTF-8 BOM。
    """
    if not ENV_FILE.exists():
        return
    for raw_line in ENV_FILE.read_text(encoding="utf-8-sig").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        key = key.strip()
        value = value.strip().strip('"').strip("'")
        if key:
            os.environ.setdefault(key, value)


_load_env_file()


def _text(name: str, default: str = "") -> str:
    return (os.getenv(name) or default).strip()


def _number(name: str, default: float) -> float:
    try:
        return float(_text(name, str(default)))
    except ValueError:
        return default


def _whole(name: str, default: int) -> int:
    return int(_number(name, default))


def _flag(name: str, default: bool) -> bool:
    return _text(name, "1" if default else "0").lower() in {"1", "true", "yes", "on"}


@dataclass(frozen=True)
class Settings:
    root: Path
    data_dir: Path
    db_path: Path
    library_dir: Path
    tts_dir: Path

    offline_only: bool
    allowed_hosts: tuple[str, ...]

    host: str
    port: int
    secret_key: str
    teacher_pin: str
    admin_pin: str

    question_delay_seconds: float
    listen_timeout_seconds: float
    teacher_timeout_seconds: float
    # 连续共读多少分钟提醒歇眼睛；设 0 关闭
    eye_rest_minutes: float
    page_limit_per_session: int
    daily_call_limit: int
    asr_confirm_threshold: float
    keep_page_image: bool
    seed_demo: bool

    ocr_mode: str
    vlm_mode: str
    llm_mode: str
    asr_mode: str
    tts_mode: str

    ocr_url: str
    vlm_url: str
    vlm_model: str
    llm_url: str
    llm_model: str
    # 单次生成上限：防止模型“想太久”把孩子晾在那；正常 JSON 输出几十 token 就够
    llm_max_tokens: int
    asr_url: str
    tts_url: str
    tts_voice: str

    # 本机引擎（模式 = local 时生效）：不联网，模型/引擎都装在这台机器上
    asr_model: str
    asr_device: str
    asr_compute_type: str
    asr_model_dir: Path
    tts_local_voice: str
    # 角色声线：讲稿/提问/回应/自由问答/休息各自用哪种（见 voice_style.PROFILES）
    voice_style_page: str
    voice_style_question: str
    voice_style_answer: str
    voice_style_free: str
    voice_style_rest: str
    # 可选本地 Piper 模型目录：TTS_MODE=piper 时用，仍不出园
    piper_bin: str
    piper_dir: Path
    piper_model: str
    ffmpeg_bin: str

    @property
    def demo_mode(self) -> bool:
        """任一环节还是确定性 stub，界面上就要显著提示"演示模式"。"""
        return "stub" in {self.ocr_mode, self.vlm_mode, self.llm_mode, self.asr_mode, self.tts_mode}

    @property
    def model_modes(self) -> dict[str, str]:
        return {
            "ocr": self.ocr_mode,
            "vlm": self.vlm_mode,
            "llm": self.llm_mode,
            "asr": self.asr_mode,
            "tts": self.tts_mode,
        }

    @property
    def model_endpoints(self) -> dict[str, str]:
        return {
            "ocr": self.ocr_url,
            "vlm": self.vlm_url,
            "llm": self.llm_url,
            "asr": self.asr_url,
            "tts": self.tts_url,
        }

    def ensure_dirs(self) -> None:
        for directory in (self.data_dir, self.library_dir, self.tts_dir):
            directory.mkdir(parents=True, exist_ok=True)


@lru_cache(maxsize=1)
def get_settings() -> Settings:
    data_dir = Path(_text("DATA_DIR", "data"))
    if not data_dir.is_absolute():
        data_dir = ROOT / data_dir
    asr_dir = Path(_text("ASR_MODEL_DIR", "models/whisper"))
    if not asr_dir.is_absolute():
        asr_dir = ROOT / asr_dir
    piper_dir = Path(_text("PIPER_DIR", "models/piper"))
    if not piper_dir.is_absolute():
        piper_dir = ROOT / piper_dir
    allowed = tuple(
        item.strip().lower()
        for item in _text("ALLOWED_HOSTS").split(",")
        if item.strip()
    )
    settings = Settings(
        root=ROOT,
        data_dir=data_dir,
        db_path=data_dir / "app.db",
        library_dir=data_dir / "library",
        tts_dir=data_dir / "tts",
        offline_only=_flag("OFFLINE_ONLY", True),
        allowed_hosts=allowed,
        host=_text("HOST", "127.0.0.1"),
        port=_whole("PORT", 8000),
        secret_key=_text("SECRET_KEY") or secrets.token_hex(32),
        teacher_pin=_text("TEACHER_PIN", "2026"),
        admin_pin=_text("ADMIN_PIN", "8642"),
        question_delay_seconds=_number("QUESTION_DELAY_SECONDS", 8),
        listen_timeout_seconds=_number("LISTEN_TIMEOUT_SECONDS", 20),
        teacher_timeout_seconds=_number("TEACHER_TIMEOUT_SECONDS", 15),
        eye_rest_minutes=_number("EYE_REST_MINUTES", 20),
        page_limit_per_session=_whole("PAGE_LIMIT_PER_SESSION", 60),
        daily_call_limit=_whole("DAILY_CALL_LIMIT", 3000),
        asr_confirm_threshold=_number("ASR_CONFIRM_THRESHOLD", 0.75),
        keep_page_image=_flag("KEEP_PAGE_IMAGE", False),
        # 真实部署默认空库；只有开发/演示时才铺示例孩子与绘本
        seed_demo=_flag("SEED_DEMO", False),
        ocr_mode=_text("OCR_MODE", "stub").lower(),
        vlm_mode=_text("VLM_MODE", "stub").lower(),
        llm_mode=_text("LLM_MODE", "stub").lower(),
        asr_mode=_text("ASR_MODE", "stub").lower(),
        tts_mode=_text("TTS_MODE", "stub").lower(),
        ocr_url=_text("OCR_URL", "http://127.0.0.1:9101").rstrip("/"),
        vlm_url=_text("VLM_URL", "http://127.0.0.1:9102/v1").rstrip("/"),
        vlm_model=_text("VLM_MODEL", "qwen3-vl-8b-instruct"),
        llm_url=_text("LLM_URL", "http://127.0.0.1:9103/v1").rstrip("/"),
        llm_model=_text("LLM_MODEL", "qwen3-8b-instruct"),
        llm_max_tokens=_whole("LLM_MAX_TOKENS", 768),
        asr_url=_text("ASR_URL", "http://127.0.0.1:9104").rstrip("/"),
        tts_url=_text("TTS_URL", "http://127.0.0.1:9105").rstrip("/"),
        tts_voice=_text("TTS_VOICE", "zh-CN-kids"),
        asr_model=_text("ASR_MODEL", "small"),
        asr_device=_text("ASR_DEVICE", "cpu"),
        asr_compute_type=_text("ASR_COMPUTE_TYPE", "int8"),
        asr_model_dir=asr_dir,
        tts_local_voice=_text("TTS_LOCAL_VOICE", ""),
        voice_style_page=_text("VOICE_STYLE_PAGE", "storyteller"),
        voice_style_question=_text("VOICE_STYLE_QUESTION", "fairy"),
        voice_style_answer=_text("VOICE_STYLE_ANSWER", "bunny"),
        voice_style_free=_text("VOICE_STYLE_FREE", "fairy"),
        voice_style_rest=_text("VOICE_STYLE_REST", "bear"),
        piper_bin=_text("PIPER_BIN", "piper"),
        piper_dir=piper_dir,
        piper_model=_text("PIPER_MODEL", "zh_CN-huayan-medium"),
        ffmpeg_bin=_text("FFMPEG_BIN", "ffmpeg"),
    )
    settings.ensure_dirs()
    return settings


def reset_settings_cache() -> None:
    """测试用：让下次 get_settings() 重新读取环境变量。"""
    get_settings.cache_clear()