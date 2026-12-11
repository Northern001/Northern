# 更新日志

## v0.9-demo（2026-12-11）

- 协议适配层：在 OpenAI 兼容之外，支持 Anthropic `/v1/messages` 与 Gemini `streamGenerateContent` 原生协议（按接口地址自动识别）
- Anthropic：x-api-key + anthropic-version 鉴权、system 字段、文本/图片内容块、content_block_delta 流式解析
- Gemini：x-goog-api-key 鉴权、systemInstruction、contents/parts、inlineData 图片、candidates 流式解析
- 获取模型列表按协议走 /v1/models、/v1beta/models
- 小风险修复：最新一条超长消息不再被 24k 预算整条丢掉；输入超过 2.4 万字符直接提示（不再静默截断）；`$5` 这类金额不再被 KaTeX 当公式
- 版本资源 0.9.0.0

## v0.8-demo（2026-12-11）

- 推理模型 reasoning_content 状态提示；HTTP 400/422 按图片/工具提示
- 云端模型下拉显示云端模型；复制公式还原 TeX；导出剥离图片 base64/附件长文本
- 版本资源 0.8.0.0

## v0.7-demo（2026-12-11）

- 本地 KaTeX 公式渲染；Cambria Math / Segoe UI Symbol 字体回退
- 页面通过虚拟站点加载本地资源
- 版本资源 0.7.0.0

## v0.6-demo（2026-12-11）

- 「【可选】」块渲染为可点按钮；系统提示轻量化
- 版本资源 0.6.0.0

## v0.5-demo（2026-12-11）

- MCP 客户端 + 内置浏览器自动化 MCP 服务器
- 版本资源 0.5.0.0

## v0.4-demo（2026-12-11）

- 工具调用（agent 雏形）
- 版本资源 0.4.0.0

## v0.3-demo（2026-12-11）

- 图片输入；/open /read /search 指令
- 版本资源 0.3.0.0

## v0.2-demo（2026-12-10）

- 搜索抓正文；PPTX 备注；XLSX 全部工作表；PDF 错误分类
- 版本资源 0.2.0.0

## v0.1-demo（2026-12-10）

首个公开演示版。
