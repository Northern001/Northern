# 更新日志

## v0.11-demo（2026-12-11）

- 原生协议支持工具调用：
  - Anthropic：请求带 `tools`（`input_schema`），流式解析 `tool_use` + `input_json_delta`；回带 assistant `tool_use` 与 user `tool_result`
  - Gemini：请求带 `tools.functionDeclarations`，解析 `functionCall`（args 对象）；回带 model `functionCall` 与 user `functionResponse`
- 扳手开关决定是否向 Anthropic/Gemini 发送工具定义；本地原生工具与 MCP 工具都会出现在定义里
- 工具往返消息按协议注入（ChatJsonWithTail 使用各协议自己的锚点）
- 版本资源 0.11.0.0

## v0.10-demo（2026-12-11）

- 协议手选：自动/OpenAI/Anthropic/Gemini，记忆于 data\proto.txt
- 版本资源 0.10.0.0

## v0.9-demo（2026-12-11）

- 协议适配层：Anthropic /v1/messages、Gemini streamGenerateContent
- 版本资源 0.9.0.0

## v0.8-demo（2026-12-11）

- 推理模型状态、400/422 提示、云端模型下拉、TeX 复制、导出瘦身
- 版本资源 0.8.0.0

## v0.7-demo（2026-12-11）

- 本地 KaTeX、数学字体、虚拟站点
- 版本资源 0.7.0.0

## v0.6-demo（2026-12-11）

- 【可选】按钮追问
- 版本资源 0.6.0.0

## v0.5-demo（2026-12-11）

- MCP 客户端 + 浏览器自动化
- 版本资源 0.5.0.0

## v0.4-demo（2026-12-11）

- 工具调用（agent 雏形）
- 版本资源 0.4.0.0

## v0.3-demo（2026-12-11）

- 图片输入；/open /read /search
- 版本资源 0.3.0.0

## v0.2-demo（2026-12-10）

- 搜索抓正文；PPTX 备注；XLSX 全部工作表；PDF 错误分类
- 版本资源 0.2.0.0

## v0.1-demo（2026-12-10）

首个公开演示版。
