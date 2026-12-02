"""开发板链路：页键抓拍、语音上传、WS 握手、角色变声、童言分类。

都走真实接口和真库；摄像头在测试里替换成一张合成页，避免占用真实 USB 摄像头。
"""

from __future__ import annotations

import io
import wave

import numpy as np

from conftest import page_jpeg

from app.core.pipeline import classify_question
from app.services import camera as camera_service
from app.services import speech, voice_style


def _start(client) -> tuple[dict, dict]:
    child = client.get("/api/teacher/children").json()["items"][0]
    book = client.get("/api/teacher/books").json()["items"][0]
    started = client.post(
        "/api/teacher/sessions", json={"child_id": child["id"], "book_id": book["id"]}
    ).json()
    return started, child


def _tone_wav(seconds: float = 1.0) -> bytes:
    """一段 440Hz 的小 WAV：给“孩子说话”的上传口用。"""
    frames = b"".join(
        int(12000 * np.sin(2 * np.pi * 440 * i / 16000)).to_bytes(2, "little", signed=True)
        for i in range(int(16000 * seconds))
    )
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as handle:
        handle.setnchannels(1)
        handle.setsampwidth(2)
        handle.setframerate(16000)
        handle.writeframes(frames)
    return buffer.getvalue()


def test_shoot_captures_from_local_camera(monkeypatch, teacher):
    """“页”键：服务端抓 camera:0 一帧，自动接上识图→讲稿→提问，页码递增。"""
    monkeypatch.setattr(camera_service, "capture", lambda index: page_jpeg())
    client = teacher
    started, _child = _start(client)
    session_id, token = started["session_id"], started["token"]

    first = client.post(f"/api/device/{session_id}/shoot", data={"token": token})
    assert first.status_code == 200, first.text
    body = first.json()
    assert body["page_no"] == 1
    assert body["camera"] == "camera:0"
    assert body.get("question")

    second = client.post(
        f"/api/device/{session_id}/shoot", data={"token": token, "camera": "camera:0"}
    )
    assert second.status_code == 200, second.text
    assert second.json()["page_no"] == 2


def test_shoot_rejects_remote_camera(teacher):
    client = teacher
    started, _child = _start(client)
    reply = client.post(
        f"/api/device/{started['session_id']}/shoot",
        data={"token": started["token"], "camera": "http://192.168.1.9/capture"},
    )
    assert reply.status_code == 400
    assert "camera:0" in reply.json()["detail"]


def test_device_ws_connects_and_pongs(teacher):
    """开发板连上来先收 snapshot；ping/pong 是掉线检测的命脉。"""
    client = teacher
    started, _child = _start(client)
    with client.websocket_connect(
        f"/ws/device/{started['session_id']}?token={started['token']}"
    ) as ws:
        snapshot = ws.receive_json()
        assert snapshot["type"] == "snapshot"
        ws.send_json({"type": "ping"})
        assert ws.receive_json()["type"] == "pong"


def test_voice_style_changes_pitch_not_length(monkeypatch):
    """小兔声线比小熊高，时长不跑偏；变声失败也不该没声音。"""
    base = speech.synthesize("小兔子在草地上跑呀跑", style="storyteller")
    bunny = speech.synthesize("小兔子在草地上跑呀跑", style="bunny")
    bear = speech.synthesize("小兔子在草地上跑呀跑", style="bear")
    assert bunny["style"] == "bunny" and bear["style"] == "bear"
    assert bunny["url"] != base["url"]

    def centroid(result: dict) -> float:
        settings = speech.get_settings()
        path = settings.tts_dir / result["url"].rsplit("/", 1)[-1]
        with wave.open(str(path)) as handle:
            rate = handle.getframerate()
            samples = np.frombuffer(handle.readframes(handle.getnframes()), dtype=np.int16)
        spectrum = np.abs(np.fft.rfft(samples.astype(np.float32)))
        freqs = np.fft.rfftfreq(len(samples), 1 / rate)
        return float((spectrum * freqs).sum() / max(spectrum.sum(), 1e-6))

    assert centroid(bunny) > centroid(bear) * 1.15
    assert abs(bunny["duration"] - base["duration"]) <= base["duration"] * 0.35


def test_unknown_voice_style_falls_back_to_storyteller():
    assert voice_style.normalize("不存在的声线") == "storyteller"
    assert voice_style.describe("bunny")["label"] == "小兔"


def test_piper_without_model_fails_loudly():
    import pytest

    with pytest.raises(RuntimeError) as excinfo:
        speech._synthesize_piper("你好", "no-such-model")
    assert "模型没装" in str(excinfo.value)


def test_classify_question_covers_kid_talk():
    script = "春天来了，小兔子，带风筝，草地，跑。"
    assert classify_question("小兔子为什么在草地上跑呀？", script) == "answerable"
    assert classify_question("小兔子能变成超人吗？", script) == "imaginative"
    assert classify_question("汽车为什么会在马路上跑？", script) == "off_topic"
    assert classify_question("小兔子被杀死了吗？", script) == "unsafe"


def test_imaginative_question_is_tagged_and_counted(monkeypatch, teacher):
    """孩子问了个天马行空的问题：答案照给，但档案里标成“奇思妙想”。"""
    import app.services.llm as llm_module

    class _FakeLLM:
        enabled = True

        def chat_json(self, system, user, temperature=0.0):
            return {"kind": "imaginative", "answer": "它可能在想魔法呢"}, {"provider": "fake"}

    monkeypatch.setattr(llm_module, "LocalLLM", _FakeLLM)
    client = teacher
    started, child = _start(client)
    session_id, token = started["session_id"], started["token"]
    captured = client.post(
        f"/api/device/{session_id}/page",
        data={"page_no": 1, "token": token},
        files={"file": ("page.jpg", page_jpeg(), "image/jpeg")},
    )
    assert captured.status_code == 200, captured.text

    asked = client.post(
        f"/api/device/{session_id}/free",
        json={"token": token, "text": "小兔子能变成超人去追风筝吗？"},
    )
    assert asked.status_code == 200, asked.text
    body = asked.json()
    assert body["kind"] == "imaginative"
    assert body["kind_label"] == "奇思妙想"
    assert body["answer"]

    profile = client.get(f"/api/teacher/reading/{child['id']}").json()
    assert profile["curious_questions"] >= 1
    item = next(item for item in profile["recent_questions"] if item["question"] == body["question"])
    assert item["kind"] == "imaginative"


def test_device_listen_accepts_wav_upload(teacher):
    """开发板把麦克风 WAV 直接 POST 上来，服务端转写并回应。"""
    client = teacher
    started, _child = _start(client)
    session_id, token = started["session_id"], started["token"]
    captured = client.post(
        f"/api/device/{session_id}/page",
        data={"page_no": 1, "token": token},
        files={"file": ("page.jpg", page_jpeg(), "image/jpeg")},
    )
    assert captured.status_code == 200, captured.text

    reply = client.post(
        f"/api/device/{session_id}/listen",
        data={"token": token},
        files={"file": ("voice.wav", _tone_wav(), "audio/wav")},
    )
    assert reply.status_code == 200, reply.text
    body = reply.json()
    assert body["ok"] is True
    assert body["asr"]["mode"] == "stub"  # 测试环境锁定 stub，真实部署用本机 whisper
    assert body["reply"]
