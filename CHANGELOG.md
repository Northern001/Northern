# 更新日志

## v0.14-demo（2026-12-20）

- 本地模型参数支持思考开关/强度：`models.txt` 的参数里写了 `-rea` / `--reasoning` / `--reasoning-effort` 时，Northern 不再追加默认的 `-rea off`，原样透传给 llama-server（例如 Muse Glimmer 1.5 的 `-rea on --reasoning-effort xhigh`）；没写时行为不变
- 自动发现 `model\` 目录时跳过 `mmproj*.gguf` 视觉投影文件，不再把它当成聊天模型列出来
- 适配 Meta Muse Glimmer 1.5 30B（多模态 + 思考强度）：`--mmproj` 视觉投影与 `xhigh` 思考强度实测可用；README 附 12GB 显存档位的 `models.txt` 示例（`-ngl 33 -ctk f16 -ctv f16`，视觉投影放 CPU）
- 新增 `tools/patch_mmproj.py`：把 Muse Glimmer 1.5 mmproj 的投影类型 `muse-glimmer-1.5` 改名为旧引擎认识的 `muse-glimmer`，生成可被现有 mtmd 加载的兼容副本
- 版本资源 0.14.0.0

## v0.13-demo（2026-12-11）

- 与 TurboGet 联动：`/get <链接>` 直接创建多连接下载任务；模型工具 `turboget_download` / `turboget_tasks` 在 OpenAI / Anthropic / Gemini 三种协议下都可用
- 配置 `data\turboget.txt`：url/token/exe；TurboGet 未运行时会尝试自动拉起 GUI，再重试本地 API
- API 支持 output 文件名、Referer 头、token 查询参数；错误/离线都有中文提示
- 版本资源 0.13.0.0

## v0.12-demo（2026-12-11）

- 并行会话（≤2）＋会话内搜索；修复 use-after-free
- 版本资源 0.12.0.0

## v0.11-demo（2026-12-11）

- 原生协议工具调用（Anthropic / Gemini）
- 版本资源 0.11.0.0

## v0.10-demo（2026-12-11）

- 协议手选
- 版本资源 0.10.0.0

## v0.9-demo（2026-12-11）

- 协议适配层
- 版本资源 0.9.0.0

## v0.8-demo（2026-12-11）

- 推理模型状态、400 提示、云端模型下拉、TeX 复制、导出瘦身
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
