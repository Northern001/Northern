# Northern（v0.13-demo 演示版）

一个跑在 Windows 上的本地 / 云端 AI 聊天前端。界面用 WebView2 真网页渲染，后端是单文件 Win32 C：不套 Electron，不用 Python 壳，双击就进聊天窗，关掉即退出。

![预览](docs/preview.png)

> 这是 0.x 演示版，接口和界面还会继续演进。

## 功能

**对话**
- SSE 流式输出，逐字出现；回答收完自动按 Markdown 重排（标题、列表、粗斜体、代码块）
- 代码块带语言标签和「复制」按钮
- 停止生成、对最后一条回复「重新生成」、复制单条消息、删除单条消息（删除后不再进上下文）
- 上下文条数可调（全部 / 最近 50 / 20 / 10 / 5 条），单条消息可删

**模型**
- 本地模式：读取 `models.txt` 里配置的 GGUF 模型，启动 `llama-server` 推理，支持多模型切换（后台回收，不卡界面）
- 模型参数里写了 `-rea` / `--reasoning` / `--reasoning-effort` 时原样透传，不再追加默认的 `-rea off`（例如 Muse Glimmer 1.5 的 `-rea on --reasoning-effort xhigh`）；思考内容只走状态行，不混进正文
- 自动发现 `model\` 目录会跳过 `mmproj*.gguf` 视觉投影文件，不会当成聊天模型列出来
- 云端模式：任意 OpenAI 兼容的 `/v1/chat/completions` 接口（填接口地址、密钥、模型名即可）
- 模型下拉在输入框工具栏；本地 / 云端在侧栏齿轮里切换

**联网与读网页**
- 工具栏地球按钮：开关联网搜索（必应 RSS，免密钥），注入前 5 条结果的标题 / 链接 / 摘要，并抓取前两条结果的正文摘录
- 消息里带 `http(s)` 链接时自动抓正文（去掉脚本 / 样式，最多两个链接），再让模型回答

**公式与符号**
- 本地 KaTeX（随程序附带，离线可用）：`$…$`、`$$…$$`、`\(…\)`、`\[…\]` 都会渲染成真正的数学排版
- 字体栈补了 Cambria Math / Segoe UI Symbol：Unicode 上下标（x²、H₂O）、积分号、希腊字母等不会再缺字形
- 行间公式自动横向滚动，不会撑破气泡

**与 TurboGet 联动**
- `/get <链接>`：直接把链接交给 TurboGet 多连接分段下载
- 模型工具（扳手开启后，三种协议都可用）：`turboget_download`（url/filename/referer）与 `turboget_tasks`（看进度）
- 默认连 `http://127.0.0.1:8765`，配置在 `data	urboget.txt`（`url=` / `token=` / `exe=`）；TurboGet 没开时会尝试用 `exe` 拉起
- 在 TurboGet 设置里启用 API（可选 API 令牌，填到 token）；大文件/视频用它下完，再用 Northern 读文件继续分析

**并行会话与搜索**
- 最多两个会话可以同时生成：切到别的会话继续聊，后台会话的流式内容不会串到当前界面，完成后自动写回它自己的记录并提示
- 侧栏会话行右侧有黑色小圆点＝该会话正在生成；切过去发送键会变成停止键
- 会话内搜索：右上「搜索」或 Ctrl+F，回车下一个、Shift+Enter 上一个、Esc 关闭；命中处黄色高亮，会跳过公式渲染和按钮

**下一步选项**
- 回答末尾如果模型给出「【可选】」块，界面会把它渲染成几个小按钮，点一下就等于把这句话发出去
- 没有自然的下一步时不会硬凑选项；标记本身不会显示，也不会写进历史

**图片**
- 直接粘贴截图或把图片拖进窗口；本地先缩到 1400px 的 JPEG 再发送
- 以多模态消息（文字 + image_url）带给模型，历史里保留，下一轮还能接着问
- 需要模型支持视觉：云端选视觉模型；本地要在启动参数里加 `--mmproj` 指向视觉投影文件

**附件与文件**
- `+` 按钮或直接把文件拖进窗口
- 支持：纯文本 / 代码、PDF、DOCX、PPTX（含备注）、XLSX（所有工作表）
- 单附件最多 12000 字，超出截断并提示；长附件在聊天里只显示摘要，全文留在上下文
- PDF 需要本机安装 PyMuPDF（`py -3 -m pip install pymupdf`），扫描版图片 PDF 不 OCR

**工具调用（agent 雏形）**
- 工具栏扳手按钮开启后，模型可以在回答前调用工具，C 执行完把结果带回去再继续答（最多 5 轮）
- 工具：`search_web`（必应搜索）、`fetch_url`（抓网页正文）、`read_file`（读文本/PDF/DOCX/PPTX/XLSX）、`list_dir`、`write_file`（只能写程序目录下的 `outbox`）、`open_url`、`open_app`、`time_now`
- 需要模型支持 function calling：云端选支持 tools 的模型；本地 llama.cpp 取决于模型模板，多数本地模型不会真的发起调用
- 打开网页/程序会真正执行；写文件被限制在 `outbox` 文件夹

**MCP 客户端（浏览器自动化）**
- 自带一个浏览器 MCP 服务器（`tools/browser_mcp.py`）：用本机 Chrome/Edge 起一个 headless 实例，通过 CDP 执行浏览器操作，不碰你正在用的窗口
- 工具：`browser_open`（打开网址并返回正文）、`browser_text`、`browser_click`、`browser_fill`、`browser_eval`、`browser_back`、`browser_screenshot`（存 PNG 返回路径）
- 和普通工具共用一个扳手开关：打开后模型可以自己选「搜索/读文件/开程序/浏览器操作」
- `data\mcp.txt` 可以接任意 **stdio** MCP 服务器，每行 `名字 | 启动命令`，`${APP}` 会替换成程序目录；不写就用默认的浏览器服务
- 浏览器服务依赖：`py -3 -m pip install websocket-client`
- 安全：headless 实例用独立的临时 profile；MCP 子进程挂在 Windows Job 上，程序退出一起回收

**指令（不经过模型，直接执行）**
- `/open <网址或程序>`：用系统默认程序打开（网址可省略 https://）
- `/read <路径>`：把本地文件读成附件（支持文本/代码、PDF、DOCX、PPTX、XLSX）
- `/search <关键词>`：在默认浏览器里打开必应搜索

**会话**
- 本地历史列表，自动保存，可恢复、删除、清空
- 导出当前对话为 Markdown

**云端协议适配**
- 设置里「协议」一行可以手选：自动 / OpenAI / Anthropic / Gemini；手选用 `data\proto.txt` 记住，优先级高于按地址自动识别（网关地址里带 anthropic/gemini 字样时也能强制走 OpenAI）
- OpenAI 兼容接口（默认）
- Anthropic 原生协议：地址填 `https://api.anthropic.com`，自动走 `/v1/messages`，用 `x-api-key` + `anthropic-version` 鉴权，流式解析 `content_block_delta`，图片按 `image` 块发送
- Gemini 原生协议：地址填 `https://generativelanguage.googleapis.com`，自动走 `/v1beta/models/<模型>:streamGenerateContent?alt=sse`，`x-goog-api-key` 鉴权，图片按 `inlineData` 发送
- 「获取」模型列表也按协议走：Anthropic `/v1/models`、Gemini `/v1beta/models`
- 原生协议也支持工具调用：Anthropic 用 `tools`(input_schema) + `tool_use`/`tool_result`，Gemini 用 `functionDeclarations` + `functionCall`/`functionResponse`，扳手开着才会发

**换模型 / 换服务商时的兼容处理**
- 云端只要求 OpenAI 兼容的 `/v1/chat/completions`；模型名在设置里填，输入框下方的模型下拉会显示当前云端模型（点它直接打开设置）
- 推理模型（DeepSeek-R1 一类）的思考流不会显示在正文，状态行会从「正在思考…」切到「正在生成…」
- HTTP 400/422 时会按情况提示：带图请求提示可能不支持视觉；开着工具提示可能不支持 function calling，并告诉你怎么关
- 复制带公式的回答时，KaTeX 节点会还原成 `$…$` 的 TeX 源，粘到别处还能用
- 导出 Markdown 时图片只留「（图片）」占位、附件只留文件名，不会把 base64 和上万字正文塞进文件

**隐私**
- 本地模式不联网（联网搜索/链接抓取除外，且只在打开或消息含链接时触发）
- 会话、配置都存在程序目录的 `data\` 下，不上传

![联网搜索](docs/preview-search.png)

![图片输入](docs/preview-image.png)

![工具调用](docs/preview-tools.png)

![公式渲染](docs/preview-math.png)

![协议选择](docs/preview-proto.png)

![并行与搜索](docs/preview-parallel.png)

## 构建

需要：

1. **MinGW-w64**（推荐 [w64devkit](https://github.com/skeeto/w64devkit)）
2. **WebView2 SDK 头文件**：仓库自带 `wv2inc/`（`WebView2.h` 等）
3. **WebView2Loader.dll**：从 Microsoft.Web.WebView2 的 NuGet 包 `build/native/x64/` 里取，放到 exe 同目录
4. 运行时还需要你自己准备 `engine\llama-server.exe` 和 `model\*.gguf`

```bash
# 资源
windres app.rc -O coff -o app_res.o

# WebView2 界面版（发布用）
gcc -O2 -municode -mwindows -std=gnu17 -Wall -Wextra \
    -finput-charset=UTF-8 -fexec-charset=UTF-8 \
    -isystem wv2inc \
    -o Northern.exe northern-webui.c app_res.o \
    -lcomctl32 -lcomdlg32 -lshlwapi -lole32 -luuid -lshell32 -luser32 -lgdi32 \
    -ladvapi32 -lwinhttp -limm32 -lws2_32 -liphlpapi -static -s

# 纯 GDI 版（备用，不需要 WebView2）
gcc -O2 -municode -mwindows -std=gnu17 -Wall -Wextra \
    -finput-charset=UTF-8 -fexec-charset=UTF-8 \
    -o Northern_gdi.exe nalang-gui.c app_res.o \
    -lcomctl32 -lcomdlg32 -lshlwapi -lole32 -luuid -lshell32 -luser32 -lgdi32 \
    -ladvapi32 -lwinhttp -limm32 -lws2_32 -liphlpapi -static -s
```

`build.sh` 里是同样的命令，设好 `W64DEVKIT` 路径即可用。

## 运行目录

```
Northern\
  Northern.exe
  WebView2Loader.dll
  webui.html          # 界面（HTML/CSS/JS，改样式不用重编 exe）
  engine\llama-server.exe
  model\*.gguf
  data\               # 会话、配置（自动生成）
```

`models.txt` 每行一个模型：`显示名 | 路径 | 启动参数`。
参数原样传给 `llama-server`；只要写了 `-rea` / `--reasoning` / `--reasoning-effort`，就不再追加默认的 `-rea off`。

Muse Glimmer 1.5 30B（IQ4_XS + BF16 视觉投影，xhigh 思考强度）示例，12GB 显存档位：

```
Muse Glimmer 1.5 30B | model\Muse-Glimmer-1.5-30B-Uncensored-IQ4_XS.gguf | -c 32768 -ngl 33 -fa on -ctk f16 -ctv f16 --mmproj ..\model\mmproj-Muse-Glimmer-1.5-30B-Uncensored-BF16-mg.gguf --no-mmproj-offload -rea on --reasoning-effort xhigh
```

- `--mmproj` 由引擎自己打开，工作目录是 `engine\`，相对路径要写 `..\model\...`；视觉投影放 CPU（`--no-mmproj-offload`）时 `-ngl 33` 左右最稳，再高会掉进共享显存反而变慢；KV 用 f16 比 q8_0 快约四成
- Muse Glimmer 1.5 的 mmproj 投影类型是 `muse-glimmer-1.5`，自带引擎的 mtmd 只认 `muse-glimmer`：需要一份把 `clip.vision.projector_type` 改成 `muse-glimmer` 的兼容副本（示例里文件名带 `-mg`，可用 `py -3 tools\patch_mmproj.py <原 mmproj> <新 mmproj>` 生成），或者换更新的引擎
- xhigh 思考在 12GB 显存 + 32GB 内存的机器上大约 3–4 字/秒，思考阶段只显示状态行，正文在思考结束后才开始出字

## 已知限制（演示版）

- 仅 Windows（WebView2 运行时需要 Win10/11 自带的 Edge WebView2）
- 联网搜索走必应 RSS：摘要 + 前两条结果正文摘录；搜索词直接用你的原话
- XLSX 读所有工作表（文字和数值，不计算公式、不含图表）；PPTX 抽文字和备注，不含图片
- 图片需要模型支持视觉；本地没配 `--mmproj` 时带图请求会失败，错误会显示在聊天里
- 图片以 base64 存在会话记录里，一张图会让会话文件变大约 200–500KB
- 公式只认 `$…$` 这类定界符；正文里裸写的 `x^2` 不会自动变上标（写作 `$x^2$` 即可）
- `/open` `/search` 只是交给系统打开，不会替你点击页面或登录
- 工具调用只是函数级操作（读文件、开网页、浏览器点击等），**没有屏幕截图+鼠标键盘自动化**，不能像 computer-use 那样替你玩游戏或点整个桌面
- MCP 目前只支持 stdio 传输，只取 text 内容（图片类结果不会变成模型能看懂的输入）
- 浏览器 MCP 是独立的 headless 实例，不带你的登录态；要登录的站点得在它自己的会话里完成（或后续接有头模式）
- 工具开关默认关闭；打开程序是真实动作，被网页内容带偏的风险由使用者把关
- PDF 抽文字依赖本机 PyMuPDF；扫描版（没有文字层）需要 OCR，未实现，会提示原因
- 原生协议的工具调用依赖各服务端是否启用/支持（模型侧不支持时不会返回 tool_use/functionCall，回答会变成纯文本）
- 超长单条输入上限 2.4 万字符，超出会提示拆分或改用附件

## 许可

MIT。见 [LICENSE](LICENSE)。代码源自作者之前的 NaLang Bot 实验项目。
