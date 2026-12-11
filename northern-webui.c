/* Northern 的 WebView2 界面层（2026-11-19，参照 LM Studio 的界面风格）。
   整个客户区就是一个 WebView2，HTML/CSS 画界面、CSS transition 做动画；
   C 这边继续做模型服务、SSE 流式、会话存取、模型切换和云端配置。
   文字段（ChatAppendRun）转成 JSON 推给网页，网页按样式追加 span。 */
#define NORTHERN_WEB_UI
#include "nalang-gui.c"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#pragma GCC diagnostic ignored "-Wattributes"
#include <WebView2.h>       /* SDK 头文件自己的 pragma/selectany 警告屏蔽掉 */
#pragma GCC diagnostic pop
#include <stdio.h>
#include <stdarg.h>
#include <dwmapi.h>

static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler g_envHandler;
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler g_ctrlHandler;

static void WebInitLog(const char *tag, long code);

static HWND g_splash;
static int g_splashDots;

void WebUiShowSplash(HWND hwnd)
{
    if (g_splash) return;
    g_splash = CreateWindowExW(0, L"STATIC", L"",
                               WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE,
                               0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
    if (!g_splash) return;
    SendMessageW(g_splash, WM_SETFONT, (WPARAM)g_fontChatTitle, TRUE);
    g_splashDots = 0;
    WebUiTickSplash();
    SetTimer(hwnd, 4711, 350, NULL);   /* TIMER_SPLASH */
}

void WebUiTickSplash(void)
{
    if (!g_splash) return;
    static const WCHAR *dots[] = { L"", L".", L"..", L"..." };
    WCHAR txt[64];
    StringCchPrintfW(txt, 64, L"Northern · 正在启动%ls", dots[g_splashDots & 3]);
    g_splashDots++;
    SetWindowTextW(g_splash, txt);
}

void WebUiHideSplash(HWND hwnd)
{
    if (hwnd) KillTimer(hwnd, 4711);
    if (g_splash) {
        DestroyWindow(g_splash);
        g_splash = NULL;
    }
}

static ICoreWebView2Controller *g_wvCtrl;
static ICoreWebView2 *g_wv;
static HWND g_wvHost;
static BOOL g_wvReady;

/* 网页还没加载完时先把消息攒起来，NavigationCompleted 后按顺序补发 */
typedef struct WebMsg { char *json; struct WebMsg *next; } WebMsg;
static WebMsg *g_qHead, *g_qTail;

/* ---------------- 小工具 ---------------- */

static void JsonEscape(const WCHAR *w, char *out, size_t cap)
{
    /* UTF-16 → UTF-8 再做 JSON 转义。out 容量由调用方按 6 倍留足。 */
    size_t n = 0;
    for (size_t i = 0; w && w[i]; i++) {
        WCHAR c = w[i];
        if (n + 8 >= cap) break;
        if (c == L'"') { out[n++] = '\\'; out[n++] = '"'; }
        else if (c == L'\\') { out[n++] = '\\'; out[n++] = '\\'; }
        else if (c == L'\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == L'\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == L'\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c < 0x20) { n += (size_t)sprintf(out + n, "\\u%04x", (unsigned)c); }
        else {
            /* 手工 UTF-8 编码，避免依赖代码页 */
            unsigned cp = (unsigned)c;
            if (cp >= 0xD800 && cp <= 0xDBFF && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + ((unsigned)w[i + 1] - 0xDC00);
                i++;
            }
            if (cp < 0x80) out[n++] = (char)cp;
            else if (cp < 0x800) {
                out[n++] = (char)(0xC0 | (cp >> 6));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                out[n++] = (char)(0xE0 | (cp >> 12));
                out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[n++] = (char)(0xF0 | (cp >> 18));
                out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            }
        }
    }
    out[n] = 0;
}

static char *JsonStr(const WCHAR *w)
{
    size_t cap = (wcslen(w) * 6 + 32);
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    JsonEscape(w, buf, cap);
    return buf;
}

static void WebLog(const char *json)
{
#ifdef NORTHERN_TEST_HOOKS
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) > 0 && dir[0]) {
        WCHAR path[MAX_PATH];
        StringCchPrintfW(path, MAX_PATH, L"%ls\\webui_msg.log", dir);
        FILE *f = _wfopen(path, L"a");
        if (f) { fprintf(f, "%s\n", json); fclose(f); }
    }
#else
    (void)json;
#endif
}

static void PostRaw(const char *json)
{
    WebLog(json);
    if (g_wvReady && g_wv) {
        WCHAR *w = NULL;
        int n = MultiByteToWideChar(CP_UTF8, 0, json, -1, NULL, 0);
        if (n > 0) {
            w = (WCHAR *)malloc((size_t)n * sizeof(WCHAR));
            if (w) MultiByteToWideChar(CP_UTF8, 0, json, -1, w, n);
        }
        if (w) {
            g_wv->lpVtbl->PostWebMessageAsJson(g_wv, w);
            free(w);
        }
        return;
    }
    WebMsg *m = (WebMsg *)calloc(1, sizeof(WebMsg));
    if (!m) return;
    m->json = _strdup(json);
    if (g_qTail) g_qTail->next = m; else g_qHead = m;
    g_qTail = m;
}

static void FlushQueue(void)
{
    WebMsg *m = g_qHead;
    g_qHead = g_qTail = NULL;
    while (m) {
        WebMsg *nx = m->next;
        PostRaw(m->json);
        free(m->json);
        free(m);
        m = nx;
    }
}

/* ---------------- COM 回调样板 ---------------- */

static HRESULT STDMETHODCALLTYPE H_QueryInterface(void *self, REFIID riid, void **ppv)
{
    (void)riid;
    if (!ppv) return E_POINTER;
    *ppv = self;
    return S_OK;
}
static ULONG STDMETHODCALLTYPE H_AddRef(void *self) { (void)self; return 2; }
static ULONG STDMETHODCALLTYPE H_Release(void *self) { (void)self; return 1; }

static void WebInitLog(const char *tag, long code)
{
#ifdef NORTHERN_TEST_HOOKS
    FILE *f = fopen("web_init.log", "a");
    if (f) { fprintf(f, "%s %ld\n", tag, code); fclose(f); }
#else
    (void)tag;
    (void)code;
#endif
}

static HRESULT STDMETHODCALLTYPE Env_Invoke(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self,
                                            HRESULT hr, ICoreWebView2Environment *env)
{
    (void)self;
    WebInitLog("env", (long)hr);
    if (FAILED(hr) || !env) return hr;
    return env->lpVtbl->CreateCoreWebView2Controller(env, g_wvHost,
        (ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *)&g_ctrlHandler);
}

/* ---------------- 网页 → C 的消息 ---------------- */

static BOOL JsonField(const WCHAR *json, const WCHAR *key, WCHAR *out, int cap)
{
    /* 找 "key":"value"（字符串）或 "key":123（数字），够用就行，不做完整 JSON 解析 */
    WCHAR pat[64];
    StringCchPrintfW(pat, 64, L"\"%ls\"", key);
    const WCHAR *p = wcsstr(json, pat);
    if (!p) return FALSE;
    p += wcslen(pat);
    while (*p == L' ' || *p == L'\t' || *p == L':') p++;
    if (*p == L'"') {
        p++;
        int n = 0;
        while (*p && *p != L'"' && n < cap - 1) {
            if (*p == L'\\' && p[1]) {
                p++;
                WCHAR c = *p;
                if (c == L'n') out[n++] = L'\n';
                else if (c == L'r') out[n++] = L'\r';
                else if (c == L't') out[n++] = L'\t';
                else out[n++] = c;
                p++;
            } else {
                out[n++] = *p++;
            }
        }
        out[n] = 0;
        return TRUE;
    }
    /* 数字 / true / false */
    int n = 0;
    while (*p && *p != L',' && *p != L'}' && n < cap - 1) out[n++] = *p++;
    out[n] = 0;
    return TRUE;
}

/* 网页要是把 JSON 序列化成字符串发过来，get_WebMessageAsJson 会多包一层引号
   并且把内部的引号转义成 \"。这里先剥壳还原成正常的 JSON 文本。 */
static const WCHAR *UnwrapJsonString(const WCHAR *json, WCHAR *buf, int cap)
{
    if (!json || json[0] != L'"') return json;
    int n = 0;
    for (const WCHAR *p = json + 1; *p && *p != L'"' && n < cap - 1; p++) {
        if (*p == (WCHAR)92 && p[1]) {          /* 92 = 反斜杠 */
            p++;
            if (*p == L'n') buf[n++] = (WCHAR)10;
            else if (*p == L'r') buf[n++] = (WCHAR)13;
            else if (*p == L't') buf[n++] = (WCHAR)9;
            else buf[n++] = *p;
        } else {
            buf[n++] = *p;
        }
    }
    buf[n] = 0;
    return buf;
}

/* 以 / 开头的确定性指令：不进模型，直接由 C 执行 */
static BOOL ChatRunSlash(const WCHAR *text)
{
    while (*text == L' ' || *text == L'\t') text++;
    if (text[0] != L'/') return FALSE;
    if (!wcsncmp(text, L"/open ", 6)) {
        WCHAR target[1024];
        StringCchCopyW(target, 1024, text + 6);
        size_t n = wcslen(target);
        while (n && (target[n - 1] == L' ' || target[n - 1] == L'\t')) target[--n] = 0;
        if (!target[0]) return FALSE;
        if (!wcsstr(target, L"://") && wcschr(target, L'.') && !wcschr(target, L'\\') &&
            !wcschr(target, L':')) {
            WCHAR tmp[1200];
            StringCchPrintfW(tmp, 1200, L"https://%ls", target);
            StringCchCopyW(target, 1024, tmp);
        }
#ifdef NORTHERN_TEST_HOOKS
        ChatAppendSystem(L"（测试模式）已识别打开指令，未真正启动。");
#else
        HINSTANCE h = ShellExecuteW(NULL, L"open", target, NULL, NULL, SW_SHOWNORMAL);
        if ((INT_PTR)h > 32) ChatAppendSystem(L"已交给系统打开。");
        else ChatAppendSystem(L"打开失败，检查一下路径或网址。");
#endif
        return TRUE;
    }
    if (!wcsncmp(text, L"/read ", 6)) {
        WCHAR path[MAX_PATH];
        StringCchCopyW(path, MAX_PATH, text + 6);
        size_t n = wcslen(path);
        while (n && (path[n - 1] == L' ' || path[n - 1] == L'\t')) path[--n] = 0;
        if (!path[0]) return FALSE;
        ChatPickFileAt(path);
        return TRUE;
    }
    if (!wcsncmp(text, L"/get ", 5)) {
        WCHAR url[2048];
        StringCchCopyW(url, 2048, text + 5);
        size_t n = wcslen(url);
        while (n && (url[n - 1] == L' ' || url[n - 1] == L'	')) url[--n] = 0;
        if (!url[0]) return FALSE;
        WCHAR *res = TgDownload(url, NULL, NULL);
        if (res) {
            ChatAppendSystem(res);
            free(res);
        }
        return TRUE;
    }
    if (!wcsncmp(text, L"/search ", 8)) {
        const WCHAR *q = text + 8;
        char *u8 = WideToUtf8(q);
        if (!u8) return TRUE;
        Buf enc;
        BufInit(&enc);
        UrlEncodeToBuf(u8, &enc);
        free(u8);
        if (enc.data && enc.len) {
            WCHAR url[1024];
            WCHAR *pw = Utf8ToWide(enc.data);
            if (pw) {
                StringCchPrintfW(url, 1024, L"https://cn.bing.com/search?q=%ls", pw);
                free(pw);
#ifdef NORTHERN_TEST_HOOKS
                ChatAppendSystem(L"（测试模式）已识别搜索指令，未真正启动。");
#else
                ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL);
                ChatAppendSystem(L"已在浏览器里打开搜索。");
#endif
            }
        }
        BufFree(&enc);
        return TRUE;
    }
    return FALSE;
}

/* 按 key 取字符串字段，长度不设上限（malloc）；发送大段粘贴用 */
static WCHAR *JsonFieldDup(const WCHAR *json, const WCHAR *key)
{
    if (!json || !key) return NULL;
    WCHAR pat[64];
    StringCchPrintfW(pat, 64, L"\"%ls\"", key);
    const WCHAR *p = wcsstr(json, pat);
    if (!p) return NULL;
    p += wcslen(pat);
    while (*p == L' ' || *p == L'\t' || *p == L':') p++;
    if (*p != L'"') return NULL;
    p++;
    size_t n = 0;
    const WCHAR *q = p;
    while (*q && *q != L'"') {
        if (*q == (WCHAR)92 && q[1]) q++;
        q++;
        n++;
    }
    WCHAR *out = (WCHAR *)malloc((n + 1) * sizeof(WCHAR));
    if (!out) return NULL;
    size_t k = 0;
    while (*p && *p != L'"') {
        if (*p == (WCHAR)92 && p[1]) {
            p++;
            WCHAR c = *p;
            if (c == L'n') out[k++] = L'\n';
            else if (c == L'r') out[k++] = L'\r';
            else if (c == L't') out[k++] = L'\t';
            else out[k++] = c;
            p++;
        } else {
            out[k++] = *p++;
        }
    }
    out[k] = 0;
    return out;
}

void WebUiOnJsMessage(const WCHAR *json)
{
    static WCHAR unwrapped[2600000];
    json = UnwrapJsonString(json, unwrapped, 2600000);
    WCHAR cmd[64], which[32];
    static WCHAR text[32768];   /* 大段粘贴/拖文件要走这里，别放栈上 */
    if (!JsonField(json, L"cmd", cmd, 64)) return;
    HWND hwnd = g_wvHost;
    if (!wcscmp(cmd, L"send")) {
        WCHAR *txt = JsonFieldDup(json, L"text");
        if (txt) {
            if (wcslen(txt) > 24000)
                ChatAppendSystem(L"这条消息太长了（超过 2.4 万字符）；先拆成几段发，或者存成文件用 + 附加。");
            else if (!ChatRunSlash(txt))
                WebUiSendText(txt);
            free(txt);
        }
    } else if (!wcscmp(cmd, L"new")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_CHAT_NEW, 0);
    } else if (!wcscmp(cmd, L"del")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_CHAT_DELETE, 0);
    } else if (!wcscmp(cmd, L"clearall")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_CHAT_CLEARALL, 0);
    } else if (!wcscmp(cmd, L"chip")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_CHAT_MODECHIP, 0);
    } else if (!wcscmp(cmd, L"local")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_PM_LOCAL, 0);
        WebUiPushModels();
    } else if (!wcscmp(cmd, L"cloud")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_PM_CLOUD, 0);
        WebUiPushModels();
    } else if (!wcscmp(cmd, L"save")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_PM_SAVE, 0);
        WebUiPushModels();
    } else if (!wcscmp(cmd, L"fetch")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_PM_FETCH, 0);
        WebUiPushModels();
    } else if (!wcscmp(cmd, L"start")) {
        SendMessageW(hwnd, WM_COMMAND, IDC_CHAT_START, 0);
    } else if (!wcscmp(cmd, L"model")) {
        WCHAR num[16];
        if (JsonField(json, L"i", num, 16)) ChatSwitchModel(_wtoi(num));
    } else if (!wcscmp(cmd, L"history")) {
        WCHAR num[16];
        if (JsonField(json, L"i", num, 16)) {
            int i = _wtoi(num);
            if (i >= 0 && i < g_sessionCount) {
                ChatLoadSession(g_sessions[i].id);
                BOOL busy = JobBusyFor(g_chatSession);
                WebUiBusy(busy);
                g_streamActive = busy;
                g_streamHeadDone = FALSE;
                if (busy) WebUiSetStat(L"正在生成…");
                WebUiPushSessions();
            }
        }
    } else if (!wcscmp(cmd, L"stop")) {
        ChatStopGeneration();
    } else if (!wcscmp(cmd, L"websearch")) {
        SaveWebSearch(!g_webSearch);
    } else if (!wcscmp(cmd, L"proto")) {
        WCHAR num[16];
        if (JsonField(json, L"n", num, 16)) SaveProto(_wtoi(num));
    } else if (!wcscmp(cmd, L"tools")) {
        SaveTools(!g_toolsOn);
        if (g_toolsOn) McpStartAsync();
    } else if (!wcscmp(cmd, L"sys")) {
        ChatAppendSystem(text);
    } else if (!wcscmp(cmd, L"attach")) {
        ChatPickFile();
    } else if (!wcscmp(cmd, L"attachclear")) {
        ChatClearAttachment();
    } else if (!wcscmp(cmd, L"attachtext")) {
        WCHAR *txt = (WCHAR *)malloc(32768 * sizeof(WCHAR));
        if (txt && JsonField(json, L"text", txt, 32768)) {
            WCHAR name[260] = L"";
            JsonField(json, L"name", name, 260);
            ChatAttachText(name, txt);      /* 接管所有权 */
        } else {
            free(txt);
        }
    } else if (!wcscmp(cmd, L"attachimage")) {
        WCHAR *img = (WCHAR *)malloc(2000000 * sizeof(WCHAR));
        if (img && JsonField(json, L"url", img, 2000000)) {
            ChatAttachImage(img);
            free(img);
        } else {
            free(img);
        }
    } else if (!wcscmp(cmd, L"clearimage")) {
        if (g_pendingImage) { free(g_pendingImage); g_pendingImage = NULL; }
        WebUiPushImageClear();
#ifdef NORTHERN_TEST_HOOKS
    } else if (!wcscmp(cmd, L"attachfile")) {
        WCHAR path[MAX_PATH];
        if (JsonField(json, L"path", path, MAX_PATH)) ChatPickFileAt(path);
#endif
    } else if (!wcscmp(cmd, L"export")) {
        ChatExportMarkdown();
    } else if (!wcscmp(cmd, L"regen")) {
        WCHAR num[16];
        int i = JsonField(json, L"i", num, 16) ? _wtoi(num) : -1;
        if (i >= 0 && i == g_chatMsgCount - 1 &&
            !wcscmp(g_chatMsgs[i].role, L"assistant"))
            ChatRegenerate();
        else
            ChatAppendSystem(L"只能重新生成最后一条回复。");
    } else if (!wcscmp(cmd, L"ctx")) {
        WCHAR num[16];
        if (JsonField(json, L"n", num, 16)) SaveCtxLimit(_wtoi(num));
    } else if (!wcscmp(cmd, L"delmsg")) {
        WCHAR num[16];
        if (JsonField(json, L"i", num, 16)) ChatDeleteMsg(_wtoi(num));
    } else if (!wcscmp(cmd, L"field")) {
        if (JsonField(json, L"which", which, 32) && JsonField(json, L"text", text, 32768)) {
            if (!wcscmp(which, L"url")) StringCchCopyW(g_cloudUrl, 512, text);
            else if (!wcscmp(which, L"key")) StringCchCopyW(g_cloudKey, 512, text);
            else if (!wcscmp(which, L"model")) StringCchCopyW(g_cloudModel, 128, text);
        }
    }
}

static HRESULT STDMETHODCALLTYPE Msg_Invoke(ICoreWebView2WebMessageReceivedEventHandler *self,
                                            ICoreWebView2 *sender,
                                            ICoreWebView2WebMessageReceivedEventArgs *args)
{
    (void)self;
    (void)sender;
    WCHAR *json = NULL;
    if (SUCCEEDED(args->lpVtbl->get_WebMessageAsJson(args, &json)) && json) {
        WebUiOnJsMessage(json);
        CoTaskMemFree(json);
    }
    return S_OK;
}

/* ---------------- 初始化回调 ---------------- */

/* 页面加载完才补发：太早 PostWebMessageAsJson 会被丢弃，启动时的欢迎语会丢 */
static HRESULT STDMETHODCALLTYPE Nav_Invoke(ICoreWebView2NavigationCompletedEventHandler *self,
                                            ICoreWebView2 *sender,
                                            ICoreWebView2NavigationCompletedEventArgs *args)
{
    (void)self;
    (void)sender;
    (void)args;
    WebUiHideSplash(g_wvHost);
    g_wvReady = TRUE;
    FlushQueue();
    WebUiPushSessions();
    WebUiPushModels();
    WebUiPushPanel();
    WebUiPushCtx();
    WebUiPushWebSearch();
    WebUiPushTools();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE Ctrl_Invoke(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self,
                                             HRESULT hr, ICoreWebView2Controller *ctrl)
{
    (void)self;
    WebInitLog("ctrl", (long)hr);
    if (FAILED(hr) || !ctrl) return hr;
    g_wvCtrl = ctrl;
    g_wvCtrl->lpVtbl->AddRef(g_wvCtrl);
    ICoreWebView2 *wv = NULL;
    if (FAILED(g_wvCtrl->lpVtbl->get_CoreWebView2(g_wvCtrl, &wv)) || !wv) return E_FAIL;
    g_wv = wv;
    g_wv->lpVtbl->AddRef(g_wv);


    ICoreWebView2Settings *settings = NULL;
    if (SUCCEEDED(g_wv->lpVtbl->get_Settings(g_wv, &settings)) && settings) {
        settings->lpVtbl->put_AreDefaultContextMenusEnabled(settings, FALSE);
        settings->lpVtbl->put_AreDevToolsEnabled(settings, FALSE);
        settings->lpVtbl->Release(settings);
    }
    WebUiOnSize(g_wvHost);

    static ICoreWebView2WebMessageReceivedEventHandlerVtbl msgVtbl;
    static ICoreWebView2WebMessageReceivedEventHandler msgHandler;
    msgVtbl.QueryInterface = (void *)H_QueryInterface;
    msgVtbl.AddRef = (void *)H_AddRef;
    msgVtbl.Release = (void *)H_Release;
    msgVtbl.Invoke = Msg_Invoke;
    msgHandler.lpVtbl = &msgVtbl;
    EventRegistrationToken msgTok = {0};
    g_wv->lpVtbl->add_WebMessageReceived(g_wv, &msgHandler, &msgTok);

    /* 页面：把程序目录映射成虚拟站点（https://northern.local/），
       这样相对路径能加载 katex 等本地资源；映射失败再退回内嵌文本 */
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\webui.html", g_appDir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (raw) {
        free(raw);
        BOOL navigated = FALSE;
        ICoreWebView2_3 *wv3 = NULL;
        if (SUCCEEDED(g_wv->lpVtbl->QueryInterface(g_wv, &IID_ICoreWebView2_3,
                                                   (void **)&wv3)) && wv3) {
            if (SUCCEEDED(wv3->lpVtbl->SetVirtualHostNameToFolderMapping(
                    wv3, L"northern.local", g_appDir,
                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW))) {
                navigated = SUCCEEDED(g_wv->lpVtbl->Navigate(
                    g_wv, L"https://northern.local/webui.html"));
            }
            wv3->lpVtbl->Release(wv3);
        }
        if (!navigated) {
            WCHAR *html = NULL;
            DWORD n2 = 0;
            char *raw2 = ReadAllBytes(path, &n2);
            if (raw2) {
                html = Utf8ToWide(raw2);
                free(raw2);
            }
            g_wv->lpVtbl->NavigateToString(g_wv,
                html ? html : (LPWSTR)L"<html><body>webui.html 读取失败</body></html>");
            free(html);
        }
    } else {
        g_wv->lpVtbl->NavigateToString(g_wv, (LPWSTR)L"<html><body>webui.html 缺失</body></html>");
    }
    /* 启动时的内容等页面加载完成再补发（add_NavigationCompleted 里 flush） */
    static ICoreWebView2NavigationCompletedEventHandlerVtbl navVtbl;
    static ICoreWebView2NavigationCompletedEventHandler navHandler;
    navVtbl.QueryInterface = (void *)H_QueryInterface;
    navVtbl.AddRef = (void *)H_AddRef;
    navVtbl.Release = (void *)H_Release;
    navVtbl.Invoke = Nav_Invoke;
    navHandler.lpVtbl = &navVtbl;
    EventRegistrationToken navTok = { 0 };
    g_wv->lpVtbl->add_NavigationCompleted(g_wv, &navHandler, &navTok);
    return S_OK;
}

/* 两个静态 handler 对象：虚表在函数里填一次 */
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl g_envVtbl;
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl g_ctrlVtbl;

void WebUiCreate(HWND hwnd)
{
    g_wvHost = hwnd;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    g_envVtbl.QueryInterface = (void *)H_QueryInterface;
    g_envVtbl.AddRef = (void *)H_AddRef;
    g_envVtbl.Release = (void *)H_Release;
    g_envVtbl.Invoke = Env_Invoke;
    g_envHandler.lpVtbl = &g_envVtbl;

    g_ctrlVtbl.QueryInterface = (void *)H_QueryInterface;
    g_ctrlVtbl.AddRef = (void *)H_AddRef;
    g_ctrlVtbl.Release = (void *)H_Release;
    g_ctrlVtbl.Invoke = Ctrl_Invoke;
    g_ctrlHandler.lpVtbl = &g_ctrlVtbl;

    WCHAR userDir[MAX_PATH];
    StringCchPrintfW(userDir, MAX_PATH, L"%ls\\webview2", g_appDir);
    /* 动态加载 loader：exe 旁边放 WebView2Loader.dll 即可，不需要链接 .lib */
    HMODULE lib = LoadLibraryW(L"WebView2Loader.dll");
    WebInitLog("loadlib", (long)(lib ? 1 : 0));
    if (!lib) {
        MessageBoxW(hwnd, L"没找到 WebView2Loader.dll，请把它放在 Northern.exe 旁边。",
                    L"Northern", MB_ICONERROR);
        return;
    }
    typedef HRESULT (STDAPICALLTYPE *CreateEnvFn)(PCWSTR, PCWSTR, PCWSTR, void *);
    CreateEnvFn create = (CreateEnvFn)(void *)GetProcAddress(
        lib, "CreateCoreWebView2EnvironmentWithOptions");
    if (!create) {
        MessageBoxW(hwnd, L"WebView2Loader.dll 版本不对，缺少创建接口。",
                    L"Northern", MB_ICONERROR);
        return;
    }
    HRESULT hrCreate = create(NULL, userDir, NULL, &g_envHandler);
    WebInitLog("create", (long)hrCreate);
}

void WebUiOnSize(HWND hwnd)
{
    if (g_splash) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        MoveWindow(g_splash, 0, 0, rc.right, rc.bottom, TRUE);
        /* 盖在 WebView2 上面，页面没加载完之前一直挡着 */
        SetWindowPos(g_splash, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (!g_wvCtrl) return;
    RECT rc;
    GetClientRect(hwnd, &rc);
    g_wvCtrl->lpVtbl->put_Bounds(g_wvCtrl, rc);
    g_wvCtrl->lpVtbl->put_IsVisible(g_wvCtrl, TRUE);
}

/* ---------------- C → 网页 ---------------- */

void WebUiAppendRun(const WCHAR *s, int len, COLORREF color, BOOL bold,
                    BOOL italic, BOOL code, int pt)
{
    WCHAR *tmp = (WCHAR *)malloc(((size_t)len + 1) * sizeof(WCHAR));
    if (!tmp) return;
    wmemcpy(tmp, s, (size_t)len);
    tmp[len] = 0;
    char *esc = JsonStr(tmp);
    free(tmp);
    if (!esc) return;
    char buf[64];
    sprintf(buf, "#%02x%02x%02x", GetRValue(color), GetGValue(color), GetBValue(color));
    size_t need = strlen(esc) + 160;
    char *json = (char *)malloc(need);
    if (json) {
        _snprintf(json, need - 1,
                  "{\"t\":\"run\",\"text\":\"%s\",\"color\":\"%s\",\"b\":%d,\"i\":%d,\"c\":%d,\"pt\":%d}",
                  esc, buf, bold ? 1 : 0, italic ? 1 : 0, code ? 1 : 0, pt);
        json[need - 1] = 0;
        PostRaw(json);
        free(json);
    }
    free(esc);
}

void WebUiSetStat(const WCHAR *s)
{
    char *esc = JsonStr(s);
    if (!esc) return;
    char *json = (char *)malloc(strlen(esc) + 64);
    if (json) {
        sprintf(json, "{\"t\":\"stat\",\"text\":\"%s\"}", esc);
        PostRaw(json);
        free(json);
    }
    free(esc);
}

void WebUiClear(void) { PostRaw("{\"t\":\"clear\"}"); }

void WebUiClearInput(void) { PostRaw("{\"t\":\"inputClear\"}"); }

void WebUiStreamReset(void) { PostRaw("{\"t\":\"streamReset\"}"); }

void WebUiPushSessions(void)
{
    /* 会话列表 + 当前高亮 + 侧栏开合 */
    size_t cap = 65536;
    char *json = (char *)malloc(cap);
    if (!json) return;
    int n = sprintf(json, "{\"t\":\"sessions\",\"open\":%s,\"cur\":%d,\"items\":[",
                    g_sideVisible ? "true" : "false", -1);
    int cur = -1;
    for (int i = 0; i < g_sessionCount; i++)
        if (g_chatSession[0] && !wcscmp(g_sessions[i].id, g_chatSession)) cur = i;
    n = sprintf(json, "{\"t\":\"sessions\",\"open\":%s,\"cur\":%d,\"items\":[",
                g_sideVisible ? "true" : "false", cur);
    for (int i = 0; i < g_sessionCount; i++) {
        WCHAR dir[MAX_PATH], chats[MAX_PATH];
        ChatsPath(chats, MAX_PATH);
        StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, g_sessions[i].id);
        int cnt = CountMsgFiles(dir);
        WCHAR label[200];
        if (cnt > 0)
            StringCchPrintfW(label, 200, L"%ls  ·  %d 条", g_sessions[i].title, cnt);
        else if (HasChatRecord(dir))
            StringCchPrintfW(label, 200, L"%ls  ·  有记录", g_sessions[i].title);
        else
            StringCchPrintfW(label, 200, L"%ls  ·  空", g_sessions[i].title);
        char *esc = JsonStr(label);
        if (!esc) continue;
        size_t need = strlen(esc) + 64;
        if ((size_t)n + need + 40 < cap) {
            n += sprintf(json + n, "%s{\"label\":\"%s\",\"busy\":%s}",
                         i ? "," : "", esc,
                         JobBusyFor(g_sessions[i].id) ? "true" : "false");
        }
        free(esc);
    }
    n += sprintf(json + n, "]}");
    PostRaw(json);
    free(json);
}

void WebUiPushModels(void)
{
    if (g_cloudMode) {
        /* 云端：下拉只显示当前云端模型，换模型去设置里改 */
        char *esc = JsonStr(g_cloudModel[0] ? g_cloudModel : L"云端模型未配置");
        if (!esc) return;
        size_t need = strlen(esc) + 96;
        char *json = (char *)malloc(need);
        if (json) {
            _snprintf(json, need - 1,
                      "{\"t\":\"models\",\"cloud\":true,\"sel\":0,\"items\":[\"%s\"]}", esc);
            json[need - 1] = 0;
            PostRaw(json);
            free(json);
        }
        free(esc);
        return;
    }
    size_t cap = 2048 + g_modelCount * 96;
    char *json = (char *)malloc(cap);
    if (!json) return;
    int n = sprintf(json, "{\"t\":\"models\",\"cloud\":false,\"sel\":%d,\"items\":[", g_modelSel);
    for (int i = 0; i < g_modelCount; i++) {
        char *esc = JsonStr(g_models[i].name);
        if (!esc) continue;
        n += sprintf(json + n, "%s\"%s\"", i ? "," : "", esc);
        free(esc);
    }
    n += sprintf(json + n, "]}");
    PostRaw(json);
    free(json);
}

void WebUiPushPanel(void)
{
    char *url = JsonStr(g_cloudUrl), *key = JsonStr(g_cloudKey), *model = JsonStr(g_cloudModel);
    if (!url || !key || !model) { free(url); free(key); free(model); return; }
    size_t need = strlen(url) + strlen(key) + strlen(model) + 160;
    char *json = (char *)malloc(need);
    if (json) {
        _snprintf(json, need - 1,
                  "{\"t\":\"panel\",\"open\":%s,\"cloud\":%s,\"url\":\"%s\",\"key\":\"%s\",\"model\":\"%s\",\"proto\":%d}",
                  g_modePanelOpen ? "true" : "false", g_cloudMode ? "true" : "false",
                  url, key, model, g_protoSel);
        json[need - 1] = 0;
        PostRaw(json);
        free(json);
    }
    free(url);
    free(key);
    free(model);
}

void WebUiBusy(BOOL on)
{
    PostRaw(on ? "{\"t\":\"busy\",\"on\":true}" : "{\"t\":\"busy\",\"on\":false}");
}

void WebUiCodeFence(BOOL begin, const WCHAR *lang)
{
    if (begin) {
        char *esc = JsonStr(lang);
        if (!esc) return;
        char *json = (char *)malloc(strlen(esc) + 64);
        if (json) {
            sprintf(json, "{\"t\":\"codeStart\",\"lang\":\"%s\"}", esc);
            PostRaw(json);
            free(json);
        }
        free(esc);
    } else {
        PostRaw("{\"t\":\"codeEnd\"}");
    }
}

void WebUiPushCtx(void)
{
    char buf[96];
    _snprintf(buf, sizeof(buf) - 1, "{\"t\":\"ctx\",\"n\":%d,\"count\":%d}",
              g_ctxLimit, g_chatMsgCount);
    PostRaw(buf);
}

void WebUiPushWebSearch(void)
{
    PostRaw(g_webSearch ? "{\"t\":\"websearch\",\"on\":true}"
                        : "{\"t\":\"websearch\",\"on\":false}");
}

void WebUiPushTools(void)
{
    PostRaw(g_toolsOn ? "{\"t\":\"tools\",\"on\":true}"
                      : "{\"t\":\"tools\",\"on\":false}");
}

void WebUiPushAttach(void)
{
    char *esc = JsonStr(g_attachName);
    if (!esc) return;
    size_t need = strlen(esc) + 64;
    char *json = (char *)malloc(need);
    if (json) {
        _snprintf(json, need - 1, "{\"t\":\"attach\",\"name\":\"%s\"}", esc);
        json[need - 1] = 0;
        PostRaw(json);
        free(json);
    }
    free(esc);
}

/* 往当前消息块里插一张图（dataURL；base64 里没有需要转义的字符） */
void WebUiAppendImage(const WCHAR *url)
{
    if (!url || !url[0]) return;
    char *u8 = WideToUtf8(url);
    if (!u8) return;
    size_t need = strlen(u8) + 48;
    char *json = (char *)malloc(need);
    if (json) {
        _snprintf(json, need - 1, "{\"t\":\"image\",\"url\":\"%s\"}", u8);
        json[need - 1] = 0;
        PostRaw(json);
        free(json);
    }
    free(u8);
}

void WebUiPushImageClear(void) { PostRaw("{\"t\":\"imageclear\"}"); }

void WebUiAppendOptions(int n, WCHAR opts[][80])
{
    if (n <= 0) return;
    Buf b;
    BufInit(&b);
    BufAddStr(&b, "{\"t\":\"options\",\"items\":[");
    for (int i = 0; i < n; i++) {
        char *esc = JsonStr(opts[i]);
        if (!esc) continue;
        BufAddStr(&b, i ? "," : "");
        BufAddStr(&b, "\"");
        BufAddStr(&b, esc);
        BufAddStr(&b, "\"");
        free(esc);
    }
    BufAddStr(&b, "]}");
    PostRaw(b.data ? b.data : "{\"t\":\"options\",\"items\":[]}");
    BufFree(&b);
}

/* 删消息/换会话后，按 g_chatMsgs 重排整个正文 */
void WebUiRefreshTranscript(void)
{
    WebUiClear();
    for (int i = 0; i < g_chatMsgCount; i++) {
        if (!wcscmp(g_chatMsgs[i].role, L"user")) {
            WCHAR *disp = UserDisplayText(g_chatMsgs[i].content);
            ChatAppendUser(disp ? disp : g_chatMsgs[i].content);
            free(disp);
            const WCHAR *im = wcsstr(g_chatMsgs[i].content, L"\n\n【图片】data:image/");
            if (im) WebUiAppendImage(im + 6);
        } else {
            ChatAppendAI(g_chatMsgs[i].content);
        }
    }
}

void WebUiSendText(const WCHAR *text)
{
    /* 长度不设上限（重新生成会把整条历史消息原样再发一次） */
    size_t n = wcslen(text);
    WCHAR *buf = (WCHAR *)malloc((n + 1) * sizeof(WCHAR));
    if (!buf) return;
    wmemcpy(buf, text, n + 1);
    g_webPendingText = buf;
    SendMessageW(g_wvHost, WM_COMMAND, IDC_CHAT_SEND, 0);
    g_webPendingText = NULL;
    free(buf);
}


#ifdef NORTHERN_TEST_HOOKS
/* 测试用：把 NORTHERN_TIMING_DIR\js_cmd.json 的内容当成一条网页消息执行，
   这样不需要在屏幕上点也能走完整条「JS → C」链路。 */
void WebUiTestJsCmd(void)
{
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) <= 0 || !dir[0]) return;
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\js_cmd.json", dir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    WCHAR *j = Utf8ToWide(raw);
    free(raw);
    if (j) {
        WebUiOnJsMessage(j);
        free(j);
    }
}
#endif


#ifdef NORTHERN_TEST_HOOKS
/* 把页面真实 DOM 文字读回来（不看屏幕也能验证网页上到底显示了什么） */
static HRESULT STDMETHODCALLTYPE Dom_Invoke(ICoreWebView2ExecuteScriptCompletedHandler *self,
                                            HRESULT hr, LPCWSTR json)
{
    (void)self;
    (void)hr;
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) <= 0 || !dir[0]) return S_OK;
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\dom.txt", dir);
    FILE *f = _wfopen(path, L"w");
    if (f) {
        if (json) {
            int n = WideCharToMultiByte(CP_UTF8, 0, json, -1, NULL, 0, NULL, NULL);
            if (n > 0) {
                char *u8 = (char *)malloc((size_t)n);
                if (u8) {
                    WideCharToMultiByte(CP_UTF8, 0, json, -1, u8, n, NULL, NULL);
                    fwrite(u8, 1, (size_t)n - 1, f);
                    free(u8);
                }
            }
        }
        fclose(f);
    }
    return S_OK;
}

void WebUiDumpDom(void)
{
    if (!g_wv) return;
    static ICoreWebView2ExecuteScriptCompletedHandlerVtbl domVtbl;
    static ICoreWebView2ExecuteScriptCompletedHandler domHandler;
    domVtbl.QueryInterface = (void *)H_QueryInterface;
    domVtbl.AddRef = (void *)H_AddRef;
    domVtbl.Release = (void *)H_Release;
    domVtbl.Invoke = Dom_Invoke;
    domHandler.lpVtbl = &domVtbl;
    g_wv->lpVtbl->ExecuteScript(g_wv,
        L"document.body.innerHTML",
        &domHandler);
}
#endif


#ifdef NORTHERN_TEST_HOOKS
/* 测试用：执行 NORTHERN_TIMING_DIR\js_run.js 里的脚本，结果写 dom.txt */
void WebUiRunJsFile(void)
{
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) <= 0 || !dir[0]) return;
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\js_run.js", dir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    WCHAR *js = Utf8ToWide(raw);
    free(raw);
    if (!js) return;
    static ICoreWebView2ExecuteScriptCompletedHandlerVtbl runVtbl;
    static ICoreWebView2ExecuteScriptCompletedHandler runHandler;
    runVtbl.QueryInterface = (void *)H_QueryInterface;
    runVtbl.AddRef = (void *)H_AddRef;
    runVtbl.Release = (void *)H_Release;
    runVtbl.Invoke = Dom_Invoke;
    runHandler.lpVtbl = &runVtbl;
    if (g_wv) g_wv->lpVtbl->ExecuteScript(g_wv, js, &runHandler);
    free(js);
}
#endif
