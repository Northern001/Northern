# 更新日志

## v0.5-demo（2026-12-11）

- MCP 客户端（stdio JSON-RPC）：启动、tools/list、tools/call 全链路；MCP 工具自动并进模型的 tools 定义
- 内置浏览器自动化 MCP 服务器 `tools/browser_mcp.py`：headless Chrome/Edge + CDP，提供 open/text/click/fill/eval/back/screenshot
- `data\mcp.txt` 支持自定义 stdio MCP 服务器（`名字 | 命令`，`${APP}` 占位）
- MCP 子进程挂在 Windows Job 上，退出时连同浏览器一起回收；浏览器使用独立临时 profile
- 版本资源 0.5.0.0

## v0.4-demo（2026-12-11）

- 工具调用（agent 雏形）：扳手开关打开后，模型可调用 search_web / fetch_url / read_file / list_dir / write_file / open_url / open_app / time_now，C 执行结果回带，最多 5 轮
- 工具调用采用 OpenAI tools 协议，流式增量里解析 tool_calls；工具往返消息不写进会话历史
- write_file 限制在程序目录的 outbox；open_url/open_app 走系统默认程序
- 版本资源 0.4.0.0

## v0.3-demo（2026-12-11）

- 图片输入：粘贴截图或拖拽图片，自动缩到 1400px JPEG，以多模态消息发送；历史保留，气泡内直接显示
- 指令：`/open`、`/read`、`/search`，不经过模型、直接执行
- 版本资源 0.3.0.0

## v0.2-demo（2026-12-10）

- 联网搜索增强：前 5 条结果之外，再抓前两条结果的网页正文摘录一起注入；抓取失败不影响回答
- PPTX：同时抽取演讲者备注；XLSX：读取所有工作表
- PDF：读不出文字时区分「没装 PyMuPDF」和「扫描件没有文字层」
- 版本资源改为 0.2.0.0

## v0.1-demo（2026-12-10）

首个公开演示版。

- WebView2 聊天界面（Codex 风布局）：流式输出、Markdown 与代码卡复制、停止生成、重新生成、复制/删除单条消息
- 本地 GGUF 模型多配置与切换；云端 OpenAI 兼容接口
- 会话历史：自动保存、恢复、删除、清空，导出 Markdown
- 联网搜索开关（必应 RSS 摘要注入）；消息里的链接自动抓正文
- 附件：拖拽或选择文件，支持文本/代码、PDF、DOCX、PPTX、XLSX，单附件 12000 字
- 上下文条数限制；启动画面；窗口动画
