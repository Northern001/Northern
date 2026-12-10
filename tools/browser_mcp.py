#!/usr/bin/env python3
# Northern 内置浏览器 MCP 服务器（stdio JSON-RPC）。
# 用本机 Chrome/Edge 的 CDP 驱动一个 headless 实例，不碰你正在用的浏览器窗口。
import base64
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

try:
    import websocket  # websocket-client
except Exception:
    sys.stderr.write("missing websocket-client: pip install websocket-client\n")
    sys.exit(1)

sys.stdin.reconfigure(encoding="utf-8", errors="replace")
sys.stdout.reconfigure(encoding="utf-8")

CREATE_NO_WINDOW = 0x08000000

TOOLS = [
    {"name": "browser_open", "description": "用无头浏览器打开网址，返回标题、地址和正文摘录",
     "inputSchema": {"type": "object", "properties": {"url": {"type": "string"}}, "required": ["url"]}},
    {"name": "browser_text", "description": "读取当前页面标题和正文",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "browser_click", "description": "点击页面上文字包含 query 的链接/按钮（或 CSS 选择器）",
     "inputSchema": {"type": "object", "properties": {"query": {"type": "string"}}, "required": ["query"]}},
    {"name": "browser_fill", "description": "往输入框填文字（selector 为 CSS 选择器）",
     "inputSchema": {"type": "object", "properties": {"selector": {"type": "string"}, "text": {"type": "string"}},
                     "required": ["selector", "text"]}},
    {"name": "browser_eval", "description": "在当前页面执行一段 JS 并返回结果",
     "inputSchema": {"type": "object", "properties": {"script": {"type": "string"}}, "required": ["script"]}},
    {"name": "browser_back", "description": "后退一页", "inputSchema": {"type": "object", "properties": {}}},
    {"name": "browser_screenshot", "description": "截图存成 PNG，返回文件路径",
     "inputSchema": {"type": "object", "properties": {}}},
]


def find_browser():
    cands = [
        r"C:\Program Files\Google\Chrome\Application\chrome.exe",
        r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
        r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
        r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
    ]
    for c in cands:
        if os.path.exists(c):
            return c
    return None


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class CDP:
    def __init__(self, url):
        self.ws = websocket.create_connection(url, timeout=30, suppress_origin=True)
        self.n = 0

    def send(self, method, params=None):
        self.n += 1
        mid = self.n
        self.ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("id") == mid:
                if "error" in msg:
                    raise RuntimeError(str(msg["error"]))
                return msg.get("result", {})


class Browser:
    def __init__(self):
        self.proc = None
        self.port = None
        self.cdp = None
        self.target = None

    def ensure(self):
        if self.cdp:
            return
        exe = find_browser()
        if not exe:
            raise RuntimeError("本机没找到 Chrome/Edge")
        self.port = free_port()
        self.profdir = tempfile.mkdtemp(prefix="northern_mcp_")
        prof = self.profdir
        self.proc = subprocess.Popen([
            exe, "--headless=new", "--disable-gpu", "--no-first-run",
            "--no-default-browser-check", "--disable-extensions", "--mute-audio",
            "--window-size=1280,900",
            "--user-data-dir=" + prof,
            "--remote-debugging-port=%d" % self.port,
            "about:blank",
        ], creationflags=CREATE_NO_WINDOW)
        base = "http://127.0.0.1:%d" % self.port
        for _ in range(150):
            try:
                urllib.request.urlopen(base + "/json/version", timeout=1).read()
                break
            except Exception:
                time.sleep(0.1)
        else:
            raise RuntimeError("浏览器没起来（CDP 端口没响应）")
        pages = json.loads(urllib.request.urlopen(base + "/json/list", timeout=3).read())
        page = next((p for p in pages if p.get("type") == "page"), None)
        if page is None:
            req = urllib.request.Request(base + "/json/new?about:blank", method="PUT")
            page = json.loads(urllib.request.urlopen(req, timeout=3).read())
        self.target = page
        self.cdp = CDP(page["webSocketDebuggerUrl"])
        self.cdp.send("Page.enable")
        self.cdp.send("Runtime.enable")

    def close(self):
        try:
            if self.proc:
                self.proc.terminate()
                self.proc.wait(timeout=5)
        except Exception:
            pass
        self.proc = None
        self.cdp = None
        if getattr(self, "profdir", None):
            shutil.rmtree(self.profdir, ignore_errors=True)
            self.profdir = None

    def js(self, expr):
        r = self.cdp.send("Runtime.evaluate", {"expression": expr, "returnByValue": True,
                                               "awaitPromise": True})
        return r.get("result", {}).get("value")

    def page_info(self, limit=6000):
        title = self.js("document.title") or ""
        url = self.js("location.href") or ""
        text = self.js("(document.body ? document.body.innerText : '').slice(0, %d)" % limit) or ""
        return "标题：%s\n地址：%s\n\n%s" % (title, url, text)

    def open(self, url):
        self.ensure()
        self.cdp.send("Page.navigate", {"url": url})
        for _ in range(120):
            time.sleep(0.15)
            try:
                if self.js("document.readyState") == "complete":
                    break
            except Exception:
                pass
        time.sleep(0.3)
        return self.page_info()

    def click(self, query):
        self.ensure()
        q = json.dumps(query, ensure_ascii=False)
        expr = ("(function(){var q=%s;var sel=null;try{sel=document.querySelector(q);}catch(e){}"
                "if(sel){sel.click();return 'clicked-selector';}"
                "var els=Array.from(document.querySelectorAll('a,button,input,[role=button]'));"
                "var el=els.find(function(e){return (e.innerText||e.value||'').indexOf(q)>=0;});"
                "if(el){el.click();return 'clicked-text';}return 'not-found';})()" % q)
        res = self.js(expr)
        time.sleep(0.6)
        return "点击结果：%s\n%s" % (res, self.page_info(3000))

    def fill(self, selector, text):
        self.ensure()
        s = json.dumps(selector, ensure_ascii=False)
        t = json.dumps(text, ensure_ascii=False)
        expr = ("(function(){var el=document.querySelector(%s);if(!el)return 'not-found';"
                "el.focus();el.value=%s;el.dispatchEvent(new Event('input',{bubbles:true}));"
                "el.dispatchEvent(new Event('change',{bubbles:true}));return 'filled';})()" % (s, t))
        return "填写结果：%s" % self.js(expr)

    def evaljs(self, script):
        self.ensure()
        v = self.js(script)
        return json.dumps(v, ensure_ascii=False)[:6000]

    def back(self):
        self.ensure()
        self.js("history.back()")
        time.sleep(0.8)
        return self.page_info(3000)

    def screenshot(self):
        self.ensure()
        data = self.cdp.send("Page.captureScreenshot", {"format": "png"}).get("data", "")
        path = os.path.join(tempfile.gettempdir(), "northern_shot_%d.png" % int(time.time()))
        with open(path, "wb") as f:
            f.write(base64.b64decode(data))
        return "截图已保存：%s" % path


BROWSER = Browser()


def call_tool(name, args):
    if name == "browser_open":
        return BROWSER.open(args.get("url", ""))
    if name == "browser_text":
        BROWSER.ensure()
        return BROWSER.page_info()
    if name == "browser_click":
        return BROWSER.click(args.get("query", ""))
    if name == "browser_fill":
        return BROWSER.fill(args.get("selector", ""), args.get("text", ""))
    if name == "browser_eval":
        return BROWSER.evaljs(args.get("script", ""))
    if name == "browser_back":
        return BROWSER.back()
    if name == "browser_screenshot":
        return BROWSER.screenshot()
    raise RuntimeError("unknown tool")


def send(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except Exception:
            continue
        method = msg.get("method", "")
        mid = msg.get("id")
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": "2024-11-05",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "northern-browser", "version": "0.1"}}})
        elif method == "notifications/initialized":
            pass
        elif method == "tools/list":
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            params = msg.get("params", {})
            name = params.get("name", "")
            args = params.get("arguments", {}) or {}
            try:
                text = call_tool(name, args)
                send({"jsonrpc": "2.0", "id": mid,
                      "result": {"content": [{"type": "text", "text": text}]}})
            except Exception as e:
                send({"jsonrpc": "2.0", "id": mid,
                      "result": {"isError": True,
                                 "content": [{"type": "text", "text": "工具出错：%s" % e}]}})
        elif mid is not None:
            send({"jsonrpc": "2.0", "id": mid,
                  "error": {"code": -32601, "message": "method not found"}})


if __name__ == "__main__":
    try:
        main()
    finally:
        BROWSER.close()
