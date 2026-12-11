# 更新日志

## v0.6-demo（2026-12-11）

- 追问方式重做：模型有自然下一步时在末尾输出「【可选】」+ 短选项，界面渲染成可点按钮，点击即发送；标记不显示、不进历史
- 系统提示改成轻量引导：没内容就直接收尾，不再每条回答都硬塞编号列表
- 版本资源 0.6.0.0

## v0.5-demo（2026-12-11）

- MCP 客户端（stdio JSON-RPC）：启动、tools/list、tools/call 全链路；MCP 工具自动并进模型的 tools 定义
- 内置浏览器自动化 MCP 服务器 `tools/browser_mcp.py`：headless Chrome/Edge + CDP，提供 open/text/click/fill/eval/back/screenshot
- `data\mcp.txt` 支持自定义 stdio MCP 服务器（`名字 | 命令`，`${APP}` 占位）
- MCP 子进程挂在 Windows Job 上，退出时连同浏览器一起回收；浏览器使用独立临时 profile
- 版本资源 0.5.0.0

## v0.4-demo（2026-12-11）

- 工具调用（agent 雏形）：扳手开关打开后，模型可调用 search_web / fetch_url / read_file / list_dir / write_file / open_url / open_app / time_now
- OpenAI tools 协议，流式解析 tool_calls，最多 5 轮；工具往返不进会话历史
- write_file 限制在 outbox；版本资源 0.4.0.0

## v0.3-demo（2026-12-11）

- 图片输入：粘贴/拖拽，多模态发送，历史保留、气泡内显示
- 指令：`/open`、`/read`、`/search` 直接执行
- 版本资源 0.3.0.0

## v0.2-demo（2026-12-10）

- 联网搜索抓前两条结果正文；PPTX 备注；XLSX 全部工作表；PDF 错误分类提示
- 版本资源 0.2.0.0

## v0.1-demo（2026-12-10）

首个公开演示版：WebView2 聊天界面、流式输出、模型切换、会话历史、联网搜索、附件、导出。
