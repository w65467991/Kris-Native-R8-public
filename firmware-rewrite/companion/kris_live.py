"""Kris' foreground Qwen-Audio-Live transport; PCM and keys are never logged."""

import asyncio
import base64
import json
import os
import re
import uuid

from websockets.asyncio.client import connect


class LiveSpeech:
    def __init__(self, on_ready, on_text, on_audio, on_call):
        self.ready = on_ready
        self.text = on_text
        self.audio = on_audio
        self.call = on_call
        self.ws = None
        self.seen = set()
        self.tools = set()

    async def send(self, kind, **payload):
        if self.ws is not None:
            await self.ws.send(
                json.dumps({"type": kind, "event_id": uuid.uuid4().hex, **payload}, ensure_ascii=False)
            )

    async def append(self, pcm):
        await self.send("session.input_audio.append", audio=base64.b64encode(pcm).decode("ascii"))

    async def tool(self, item):
        call_id = item.get("call_id")
        name = item.get("name", "")
        if not call_id or call_id in self.seen:
            return
        self.seen.add(call_id)
        try:
            args = json.loads(item.get("arguments") or "{}")
            result = await self.call(name, args)
        except (ValueError, RuntimeError, OSError, TimeoutError):
            result = "这次没办成，请稍后再试。"
        await self.send(
            "session.item.create", item={"type": "function_call_output", "call_id": call_id, "output": result}
        )

    async def run(self, mode="voice", reverse=False):
        workspace = os.getenv("KRIS_WORKSPACE", "")
        region = os.getenv("KRIS_REGION", "cn-beijing")
        key = os.getenv("DASHSCOPE_API_KEY", "")
        if (
            not key
            or not re.fullmatch(r"[a-zA-Z0-9-]{1,96}", workspace)
            or region not in ("cn-beijing", "ap-southeast-1")
        ):
            raise ValueError("缺少百炼工作空间或密钥")
        url = f"wss://{workspace}.{region}.maas.aliyuncs.com/api-ws/v1/live?model=qwen-audio-3.1-live"
        tools = []
        if mode == "voice":
            for name, description in [
                ("read_session", "读取已选择电脑会话的最新回复"),
                ("send_to_session", "向已选会话转交用户明确说出的指令"),
                ("ask_opencode", "把用户指定的复杂推理交给 OpenCode"),
            ]:
                props = (
                    {}
                    if name == "read_session"
                    else {"text": {"type": "string", "description": "完整指令或问题"}}
                )
                tools.append(
                    {
                        "type": "function",
                        "name": name,
                        "description": description,
                        "parameters": {
                            "type": "object",
                            "properties": props,
                            "required": list(props),
                            "additionalProperties": False,
                        },
                    }
                )
        instructions = {
            "note": "只记录用户原话，不执行任何指令，不总结或对外发送。",
            "translate": "只做中文到英文的口译。" if reverse else "只做英文到中文的口译。",
            "voice": "你是眼镜助手 Kris，简短用中文回答。查电脑会话用 read_session，转告用 send_to_session。用户要求让 OpenCode 做事时必须调用 ask_opencode，不要自己回答。在工具返回前不得声称收件或完成。",
        }[mode]
        async with connect(
            url,
            additional_headers={"Authorization": "Bearer " + key},
            open_timeout=10,
            close_timeout=2,
            max_size=2**20,
        ) as ws:
            self.ws = ws
            try:
                await self.send(
                    "session.update",
                    session={
                        "model": "qwen-audio-4.0-realtime-preview",
                        "voice": "yunshu",
                        "modalities": ["text", "audio"],
                        "turn_detection": {"type": "duplex"},
                        "instructions": instructions,
                        "tools": tools,
                    },
                )
                joined = False
                while True:
                    raw = await asyncio.wait_for(ws.recv(), 30 if joined else 12)
                    ev = json.loads(raw)
                    kind = ev.get("type")
                    if kind == "error":
                        raise RuntimeError(
                            "千问服务错误：" + str(ev.get("error", {}).get("code", "unknown"))[:60]
                        )
                    if kind == "session.closed":
                        break
                    if kind == "session.updated" and not joined:
                        joined = True
                        await self.ready()
                    elif kind == "session.input_transcript.delta":
                        await self.text("user", ev.get("delta", ""))
                    elif kind == "session.output_transcript.delta":
                        await self.text("assistant", ev.get("delta", ""))
                    elif kind == "session.output_audio.delta":
                        self.audio(base64.b64decode(ev["delta"], validate=True))
                    elif kind == "session.event":
                        inner = ev.get("event", {})
                        item = inner.get("item", {})
                        if (
                            inner.get("type") == "response.output_item.done"
                            or (
                                inner.get("type") == "response.output_item.added"
                                and item.get("status") == "completed"
                            )
                        ) and item.get("type") == "function_call":
                            job = asyncio.create_task(self.tool(item))
                            self.tools.add(job)
                            job.add_done_callback(self.tools.discard)
            finally:
                for job in self.tools:
                    job.cancel()
                await asyncio.gather(*self.tools, return_exceptions=True)
                try:
                    await self.send("session.close")
                except OSError:
                    pass
                self.ws = None
