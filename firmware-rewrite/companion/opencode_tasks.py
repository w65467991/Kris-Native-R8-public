"""Local OpenCode V2 client. Only the explicitly selected computer session
is addressable from the lens. New reasoning jobs use a separate session.
"""

import asyncio
import json
import os
import re
import uuid
from contextlib import suppress

MODEL = {
    "providerID": os.getenv("KRIS_OPENCODE_PROVIDER", ""),
    "id": os.getenv("KRIS_OPENCODE_MODEL", ""),
}
if os.getenv("KRIS_OPENCODE_VARIANT"):
    MODEL["variant"] = os.environ["KRIS_OPENCODE_VARIANT"]


class OpenCodeTasks:
    def __init__(self, selected=None):
        if selected and not re.fullmatch(r"ses[a-zA-Z0-9_-]{1,96}", selected):
            raise ValueError("invalid selected OpenCode session ID")
        self.selected = selected

    async def request(self, method, path, payload=None, timeout=35):
        cmd = [os.getenv("KRIS_OPENCODE", "opencode"), "api", method, path]
        if payload is not None:
            cmd += ["--data", json.dumps(payload, ensure_ascii=False, separators=(",", ":"))]
        env = dict(os.environ)
        for key in ("DASHSCOPE_API_KEY", "KRIS_LIVE_KEY", "OPENCODE_SESSION_ID"):
            env.pop(key, None)
        proc = await asyncio.create_subprocess_exec(
            *cmd,
            stdin=asyncio.subprocess.DEVNULL,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.DEVNULL,
            env=env,
        )
        try:
            out, _ = await asyncio.wait_for(proc.communicate(), timeout)
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()
        if proc.returncode:
            raise RuntimeError("OpenCode 请求未成功")
        return json.loads(out)["data"] if out.strip() else None

    async def read_selected(self):
        if not self.selected:
            return "未选择可查询的电脑会话。"
        info = await self.request("GET", f"/api/session/{self.selected}")
        msgs = await self.request(
            "GET", f"/api/session/{self.selected}/message?type=assistant&order=desc&limit=1"
        )
        excerpt = "".join(
            p.get("text", "") for m in msgs for p in m.get("content", []) if p["type"] == "text"
        )
        return (info.get("title", "已选会话") + "：" + (excerpt or "尚无文本回复"))[:700]

    async def send_selected(self, text):
        if not self.selected:
            return "未选择接收指令的会话，没有发送。"
        mid = "msg_" + uuid.uuid4().hex
        await self.request("POST", f"/api/session/{self.selected}/prompt", {"text": text, "id": mid})
        return "电脑会话已收件，尚不代表执行完成。"

    async def reason(self, text):
        if not MODEL["providerID"] or not MODEL["id"]:
            raise RuntimeError("请先设置 KRIS_OPENCODE_PROVIDER 和 KRIS_OPENCODE_MODEL")
        session = await self.request(
            "POST",
            "/api/session",
            {
                "title": "Kris · 镜片任务",
                "model": MODEL,
                "permissions": [{"action": "*", "resource": "*", "effect": "deny"}],
            },
        )
        sid = session["id"]
        try:
            await self.request(
                "POST", f"/api/session/{sid}/prompt", {"text": text, "id": "msg_" + uuid.uuid4().hex}
            )
            await self.request("POST", f"/api/experimental/session/{sid}/wait", timeout=150)
            msgs = await self.request("GET", f"/api/session/{sid}/message?type=assistant&order=desc&limit=1")
            if not msgs or msgs[0].get("error") or msgs[0].get("finish") != "stop":
                raise RuntimeError("OpenCode 没有完成本轮")
            if msgs[0].get("model") != MODEL:
                raise RuntimeError("OpenCode 模型不匹配")
            answer = "".join(p["text"] for p in msgs[0]["content"] if p["type"] == "text").strip()
            if not answer:
                raise RuntimeError("OpenCode 无文字结果")
            return answer[:900]
        except BaseException:
            # Only interrupt the worker we created, never the wearer's selected session.
            with suppress(OSError, ValueError, RuntimeError, TimeoutError):
                await self.request("POST", f"/api/session/{sid}/interrupt", timeout=5)
            raise
