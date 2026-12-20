/*
 * NaLang Bot 控制台（Win32 / C）
 * 功能：读写 .env、启动前自检、启动/停止 Node 机器人、实时日志、快捷操作。
 * 编译：build_gui.bat（w64devkit gcc，静态链接，单文件 exe）
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0601

/* 本地端口探测要用 winsock2，按惯例放在 windows.h 前面，
   这样 windows.h 里那个老的 winsock.h 就不会被拉进来 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <richedit.h>
#include <winhttp.h>
#include <imm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <process.h>

#ifndef BS_OWNERDRAW
#define BS_OWNERDRAW 0x0000000BL
#endif

#define WM_APP_LOG  (WM_APP + 1)
#define WM_APP_DONE (WM_APP + 2)
#define WM_APP_CHAT_REPLY (WM_APP + 3)
#define WM_APP_CHAT_MODEL (WM_APP + 4)
#define WM_APP_MODEL_START (WM_APP + 5)
#define WM_APP_CHAT_DELTA (WM_APP + 6)

/* 只给隔离测试版用的入口（-DNORTHERN_TEST_HOOKS）：
   跨进程 SendMessage 的 CB_SETCURSEL 在这台机上静默失效，测不了「用户改下拉选择」，
   所以让测试直接指名要切哪个模型，走的还是 ChatSwitchModel 这条路。
   正式构建不定义这个宏，消息处理里也就没有这一段。 */
#ifdef NORTHERN_TEST_HOOKS
#define WM_APP_TEST_SELMODEL (WM_APP + 41)
#define WM_APP_TEST_FLUSH (WM_APP + 42)

/* 测试版专用：记下切换过程中每一步的时刻，等测试发 WM_APP_TEST_FLUSH 再一次性写盘。
   一定要攒着——每步都 fopen 写文件的话，这点 I/O 本身就能抖出几百毫秒，
   测出来的「卡」就分不清是程序卡的还是探针卡的。正式构建里没有这段。 */
typedef struct { double ms; char what[40]; } TestRec;
static TestRec g_testRecs[64];
static int g_testRecN = 0;
static LARGE_INTEGER g_testT0, g_testFreq;

static void TestStage(const char *what)
{
    if (!g_testFreq.QuadPart) {
        QueryPerformanceFrequency(&g_testFreq);
        QueryPerformanceCounter(&g_testT0);
    }
    if (g_testRecN >= (int)(sizeof(g_testRecs) / sizeof(g_testRecs[0]))) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    TestRec *r = &g_testRecs[g_testRecN++];
    r->ms = 1000.0 * (double)(now.QuadPart - g_testT0.QuadPart) / (double)g_testFreq.QuadPart;
    StringCchCopyA(r->what, sizeof(r->what), what);
}

static void TestFlush(HWND hwnd)
{
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) <= 0 || !dir[0])
        return;
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\switch_timing.txt", dir);
    FILE *fp = _wfopen(path, L"w");
    if (!fp) return;
    fprintf(fp, "%.1f\tflush\n", 0.0);
    for (int i = 0; i < g_testRecN; i++)
        fprintf(fp, "%.1f\t%s\n", g_testRecs[i].ms, g_testRecs[i].what);
    fclose(fp);
    (void)hwnd;
}

/* ---------------- 动画帧探针（只给隔离测试版） ----------------
   历史面板开合「不丝滑」有两种可能：帧太少（每帧太贵，掉帧）或者
   帧间距忽长忽短。光看截图分不出来，所以让程序自己把每一帧的
   起止时刻、ChatLayout 耗时、这期间画了几次 WM_PAINT 记下来。
   正式构建里没有这段，一个字节都不会多。 */
#define WM_APP_TEST_ANIMRESET (WM_APP + 43)
#define WM_APP_TEST_ANIMDUMP  (WM_APP + 44)
#define WM_APP_TEST_CARDS     (WM_APP + 45)
#define WM_APP_TEST_ANIMHOLD  (WM_APP + 46)
#define WM_APP_TEST_TRANSPAINT (WM_APP + 47)   /* 0＝清零正文控件的 WM_PAINT 计数，其它＝读回 */

#define DBG_SEG_MAX 24

typedef struct {
    double t;        /* 这一帧起点（相对进程启动，ms） */
    double gap;      /* 距上一帧多久（理想 ≈ 15） */
    double layout;   /* ChatLayout 本身耗时 */
    double paint;    /* 上一帧之后所有 WM_PAINT 加起来耗时 */
    int paints;      /* 画了几次，多于 1 次说明有重复重绘 */
    float side;      /* 历史面板进度 0..1 */
    int tx;          /* 正文卡左边缘像素 */
    double part[DBG_SEG_MAX]; /* 布局／绘制各段耗时，见下面 DBG_* 槽位 */
    int box[4][4];   /* 每次 WM_PAINT 的更新区，看是不是把整窗又刷了一遍 */
    int boxR[4];     /* 那块更新区由几个矩形组成（GDI+ 在复杂裁剪区上极慢） */
    int boxN;
} AnimRec;

/* ChatLayout 里分段计时的槽位 */
enum {
    DBG_MOVE_HEAD = 0,   /* 标题行那几个控件 */
    DBG_PANEL,           /* 模式面板分支 */
    DBG_LINES,           /* 算输入框要几行（取文本＋DrawText 量尺寸） */
    DBG_MOVE_SIDE,       /* 历史卡里的控件 */
    DBG_MOVE_MAIN,       /* 正文／输入框／发送／模型下拉 */
    DBG_GHOST,           /* 新旧矩形一起失效 */
    DBG_REDRAW,          /* 收尾的 RedrawWindow */
    DBG_TR,              /* 单独：搬正文框（RichEdit 重排＋重画） */
    DBG_INP,             /* 单独：搬输入框＋占位文字 */
    DBG_LIST,            /* 单独：搬历史列表 */
    DBG_SIDE_N,          /* 单独：搬历史卡里那几个按钮 */
    DBG_REST,            /* 单独：搬发送键＋模型下拉 */
    DBG_LAYOUT_N,        /* ——以上属于布局，以下属于 WM_PAINT—— */
    DBG_P_BEGIN = DBG_LAYOUT_N, /* BeginPaint 本身 */
    DBG_P_END,           /* EndPaint 本身（把画好的东西交出去） */
    DBG_P_FILL,          /* 刷背景 */
    DBG_P_CARD,          /* 画那几张圆角卡 */
    DBG_P_OTHER,         /* 取客户区／高亮框等零头 */
    DBG_P_SIDE,          /* 单独：历史卡 */
    DBG_P_TRANS,         /* 单独：正文卡 */
    DBG_P_INPUT,         /* 单独：输入卡 */
    DBG_P_PANEL,         /* 单独：模式面板卡 */
    DBG_SEG_N
};
static const char *g_dbgSegName[DBG_SEG_N] = {
    "moveHead", "panel", "calcLines", "moveSide", "moveMain", "ghost", "redraw",
    "transcript", "inputBox", "histList", "histBtns", "rest",
    "pBegin", "pEnd", "pFill", "pCard", "pOther",
    "pSide", "pTrans", "pInput", "pPanel"
};

static AnimRec g_animRecs[240];
static int g_animRecN = 0;
/* 分段槽位要是超出 part[] 的容量，编译就该失败，别等越界 */
enum { DBG_SEG_FITS = 1 / (int)(DBG_SEG_MAX >= DBG_SEG_N) };
static double g_animPrevT = -1.0;
static double g_paintMsAcc = 0.0;
static int g_paintCnt = 0;
static int g_dbgTx = 0;
static int g_dbgBox[4][4], g_dbgBoxN = 0;
static int g_dbgBoxR[4];   /* 每次 WM_PAINT 的更新区由几个矩形拼成 */

static LARGE_INTEGER g_perfFreq;

static double PerfMs(void)
{
    if (!g_perfFreq.QuadPart) QueryPerformanceFrequency(&g_perfFreq);
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    return 1000.0 * (double)n.QuadPart / (double)g_perfFreq.QuadPart;
}

static double g_dbgTick[DBG_SEG_N], g_dbgAcc[DBG_SEG_N];
static int g_dbgCur = -1;

static double DbgSegStop(void)
{
    double now = PerfMs();
    if (g_dbgCur >= 0 && g_dbgCur < DBG_SEG_N)
        g_dbgAcc[g_dbgCur] += now - g_dbgTick[g_dbgCur];
    return now;
}

#define DBG_ON(i)  do { DbgSegStop(); g_dbgCur = (i); g_dbgTick[g_dbgCur] = PerfMs(); } while (0)
#define DBG_OFF()  do { DbgSegStop(); g_dbgCur = -1; } while (0)

/* 一帧的「画」发生在这一帧布局之后、下一帧之前，所以每帧开头才把上一帧
   的账结掉。之前在这里就地取 paint，取到的永远是 0，白跑了一轮实测。 */
static int g_animCur = -1;

static void AnimClosePending(void)
{
    if (g_animCur < 0) return;
    AnimRec *r = &g_animRecs[g_animCur];
    r->paint = g_paintMsAcc;
    r->paints = g_paintCnt;
    for (int q = DBG_LAYOUT_N; q < DBG_SEG_N; q++) r->part[q] = g_dbgAcc[q];
    r->boxN = g_dbgBoxN < 4 ? g_dbgBoxN : 4;
    for (int b = 0; b < r->boxN; b++) {
        for (int q = 0; q < 4; q++) r->box[b][q] = g_dbgBox[b][q];
        r->boxR[b] = g_dbgBoxR[b];
    }
    g_paintMsAcc = 0.0;
    g_paintCnt = 0;
    g_dbgBoxN = 0;
    for (int q = DBG_LAYOUT_N; q < DBG_SEG_N; q++) g_dbgAcc[q] = 0.0;
    g_animCur = -1;
    g_animRecN++;
}

static void AnimDump(HWND hwnd)
{
    AnimClosePending();
    WCHAR dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) <= 0 || !dir[0])
        return;
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\anim_frames.txt", dir);
    FILE *fp = _wfopen(path, L"w");
    if (!fp) return;
    fprintf(fp, "t\tgap\tlayout\tpaint\tpaints\tside\ttx");
    for (int s = 0; s < DBG_SEG_N; s++) fprintf(fp, "\t%s", g_dbgSegName[s]);
    fprintf(fp, "\tpaintBoxes\n");
    for (int i = 0; i < g_animRecN; i++) {
        fprintf(fp, "%.1f\t%.1f\t%.1f\t%.1f\t%d\t%.4f\t%d",
                g_animRecs[i].t, g_animRecs[i].gap, g_animRecs[i].layout,
                g_animRecs[i].paint, g_animRecs[i].paints,
                g_animRecs[i].side, g_animRecs[i].tx);
        for (int s = 0; s < DBG_SEG_N; s++) fprintf(fp, "\t%.1f", g_animRecs[i].part[s]);
        fprintf(fp, "\t");
        for (int b = 0; b < g_animRecs[i].boxN; b++)
            fprintf(fp, "%s(%d,%d,%d,%d)x%d", b ? " " : "",
                    g_animRecs[i].box[b][0], g_animRecs[i].box[b][1],
                    g_animRecs[i].box[b][2], g_animRecs[i].box[b][3],
                    g_animRecs[i].boxR[b]);
        fprintf(fp, "\n");
    }
    fclose(fp);
    (void)hwnd;
}
#endif

#ifndef NORTHERN_TEST_HOOKS
#define DBG_ON(i)  ((void)0)
#define DBG_OFF()  ((void)0)
#endif

/* 切到云端后，本地服务再空转这么久就自动释放显存 */
#define TIMER_LOCAL_IDLE 4701
#define LOCAL_IDLE_MS (5 * 60 * 1000)

/* 界面变换的补间动画：折叠历史、展开设置面板、输入卡长高都走这个定时器 */
#define TIMER_LAYOUT_ANIM 4702
#define ANIM_TICK_MS 15

/* 2026-11-19 起参照 LM Studio（lmstudio.ai 的 Bionic 交互示例）取色：
   主区纯白、侧栏浅灰 243、文字三级灰（15 / 108 / 163）、选中与强调用 #106AFD。
   原来的配色偏蓝灰（245,246,248 / 232,234,238），现在统一成中性灰。 */
#define COL_BG          RGB(243, 243, 243)
#define COL_CARD        RGB(255, 255, 255)
#define COL_SIDE_CARD   RGB(243, 243, 243)   /* LM Studio 侧栏比主区深一档 */
#define COL_TEXT        RGB(15, 15, 15)
#define COL_MUTED       RGB(108, 108, 108)
#define COL_FAINT       RGB(163, 163, 163)
#define COL_LINE        RGB(235, 235, 235)
#define COL_FIELD_LINE  RGB(209, 213, 219)
#define COL_FIELD_BG    RGB(247, 247, 247)
#define COL_ACCENT      RGB(16, 106, 253)
#define COL_ACCENT_DARK RGB(10, 88, 220)
#define COL_RED         RGB(220, 38, 38)
#define COL_LOG_BG      RGB(15, 23, 42)

#define LOG_CHAR_LIMIT 300000

enum {
    IDC_TITLE = 1001, IDC_SUBTITLE, IDC_STATUS,
    IDC_LBL_SECTION,
    IDC_LBL_TOKEN, IDC_ED_TOKEN,
    IDC_LBL_PROXY, IDC_ED_PROXY,
    IDC_LBL_URL, IDC_ED_URL,
    IDC_LBL_KEYS, IDC_ED_KEYS,
    IDC_LBL_ADMIN, IDC_ED_ADMIN,
    IDC_LBL_MXL, IDC_ED_MXL,
    IDC_LBL_MTB, IDC_ED_MTB,
    IDC_CHK_SHOW, IDC_LBL_HINT,
    IDC_BTN_SAVE, IDC_BTN_CHECK, IDC_BTN_TG,
    IDC_BTN_STOP, IDC_BTN_START,
    IDC_LBL_LOG, IDC_BTN_GUIDE, IDC_BTN_DIR, IDC_BTN_CLEAR,
    IDC_LOG, IDC_FOOTER, IDC_CHK_LOCAL, IDC_BTN_CHAT,
    IDC_BTN_MODEL, IDC_LBL_MODEL1, IDC_LBL_MODEL2,
    IDC_CHAT_TITLE = 1200, IDC_CHAT_INFO, IDC_CHAT_TRANSCRIPT,
    IDC_CHAT_INPUT, IDC_CHAT_HINT, IDC_CHAT_SEND, IDC_CHAT_NEW,
    IDC_CHAT_START, IDC_CHAT_MODE, IDC_CHAT_HISTLABEL, IDC_CHAT_LIST,
    IDC_CHAT_DELETE, IDC_CHAT_CLEARALL, IDC_CHAT_MODEL,
    IDC_CHAT_LOCALMODE, IDC_CHAT_CLOUDMODE, IDC_CHAT_CLOUDSET,
    IDC_CW_URL, IDC_CW_KEY, IDC_CW_MODEL, IDC_CW_SHOW, IDC_CW_SAVE, IDC_CW_CANCEL,
    IDC_CW_FETCH, IDC_CHAT_MODECHIP, IDC_PM_LOCAL, IDC_PM_CLOUD, IDC_PM_URL,
    IDC_PM_KEY, IDC_PM_MODEL, IDC_PM_SHOW, IDC_PM_FETCH, IDC_PM_SAVE,
    IDC_CHAT_SIDEBAR
};

typedef enum {
    STATUS_IDLE, STATUS_BUSY, STATUS_RUN, STATUS_ERROR
} StatusKind;

typedef struct {
    WCHAR token[512];
    WCHAR proxy[256];
    WCHAR url[512];
    WCHAR keys[4096];
    WCHAR modelXl[128];
    WCHAR modelTurbo[128];
    WCHAR admin[512];
    WCHAR db[512];
} AppConfig;

typedef struct {
    HANDLE pipe;
    HANDLE process;
    BOOL isCheck;
} ReaderArgs;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static HINSTANCE g_hInst;
static HWND g_hMain;
static int g_dpi = 96;
static int g_port = 8080;

static HFONT g_fontTitle, g_fontSub, g_fontSection, g_fontBase, g_fontLog, g_fontPill;
static HFONT g_fontChatTitle, g_fontChatText, g_fontSmall;
static HBRUSH g_brushBg, g_brushCard, g_brushSide, g_brushDark, g_brushField;
static BOOL g_rich = FALSE;
static BOOL g_chatClassOk = FALSE;

static HWND g_title, g_sub, g_status;
static WCHAR g_statusText[64] = L"本地模式";
static RECT g_statusRect;
static HWND g_lblSection;
static HWND g_lblToken, g_edToken;
static HWND g_lblProxy, g_edProxy;
static HWND g_lblUrl, g_edUrl;
static HWND g_lblKeys, g_edKeys;
static HWND g_lblAdmin, g_edAdmin;
static HWND g_lblMxl, g_edMxl;
static HWND g_lblMtb, g_edMtb;
static HWND g_chkShow, g_chkLocal, g_lblHint;
static HWND g_btnSave, g_btnCheck, g_btnTg, g_btnStop, g_btnStart, g_btnChat, g_btnModel;
static HWND g_lblModel1, g_lblModel2;
static HWND g_lblLog, g_btnGuide, g_btnDir, g_btnClear;
static HWND g_log, g_footer;
static HWND g_edits[7];

static RECT g_card1, g_card2;
static int g_mainLayW = -1, g_mainLayH = -1;
static StatusKind g_statusKind = STATUS_IDLE;

static AppConfig g_cfg;
static WCHAR g_appDir[MAX_PATH];
static WCHAR g_envPath[MAX_PATH];
static WCHAR g_guidePath[MAX_PATH];
static WCHAR g_botUser[64];

static HANDLE g_botProc = NULL;
static HANDLE g_botJob = NULL;
static HANDLE g_checkProc = NULL;
static HANDLE g_checkJob = NULL;
static BOOL g_running = FALSE;
static BOOL g_checking = FALSE;
static BOOL g_stopping = FALSE;

static HANDLE g_modelProc = NULL;
static HANDLE g_modelJob = NULL;
static BOOL g_modelOwned = FALSE;
/* 引擎的 stdout/stderr 接到这里。以前直接丢掉，出问题时界面只能说「90 秒没就绪」，
   到底是显存不够、模型文件坏了还是 -dev 不存在，全靠猜。 */
static WCHAR g_engineLog[MAX_PATH] = L"";
static WCHAR g_savedCloudKeys[4096];

/* 本地聊天窗口 */
static HWND g_chatWnd, g_chatTitle, g_chatInfo, g_chatTranscript;
static HWND g_chatInput, g_chatHint, g_chatSend, g_chatNew, g_chatStart;
static HWND g_chatSideToggle;
static HWND g_chatHistLabel, g_chatList, g_chatDelete, g_chatClearAll;
static HWND g_chatModel;
static HWND g_chatPlaceholder;
static HWND g_chatModeChip, g_panelLocal, g_panelCloud;
static HWND g_panelUrl, g_panelKey, g_panelShow, g_panelModel;
static HWND g_panelFetch, g_panelSave, g_panelHint;
static HWND g_panelLabels[3];
static BOOL g_modePanelOpen = FALSE;
static int g_listHover = -1;
static RECT g_modePanelRect;
static RECT g_chipRect;
static RECT g_pUrlRect, g_pKeyRect, g_pModelRect;
static BOOL g_cloudMode = FALSE;
static int g_protoSel = 0;          /* 0=自动 1=OpenAI 2=Anthropic 3=Gemini（data\proto.txt） */
static WCHAR g_cloudUrl[512] = L"";
static WCHAR g_cloudKey[512] = L"";
static WCHAR g_cloudModel[128] = L"";
static WCHAR g_cloudModels[64][128];
static int g_cloudModelCount = 0;
static BOOL g_chatBusy = FALSE;
static volatile BOOL g_chatWaitActive = FALSE;

/* 并行会话：最多两个在跑的请求，各带自己的停止标记 */
typedef struct {
    WCHAR session[64];
    volatile LONG stop;
    BOOL used;
} ChatJob;
static ChatJob g_jobs[2];
static volatile BOOL g_chatStop = FALSE;

static ChatJob *JobFind(const WCHAR *sid)
{
    for (int i = 0; i < 2; i++)
        if (g_jobs[i].used && sid && !wcscmp(g_jobs[i].session, sid))
            return &g_jobs[i];
    return NULL;
}
static int JobCount(void)
{
    int n = 0;
    for (int i = 0; i < 2; i++) if (g_jobs[i].used) n++;
    return n;
}
static ChatJob *JobAdd(const WCHAR *sid)
{
    for (int i = 0; i < 2; i++) {
        if (!g_jobs[i].used) {
            g_jobs[i].used = TRUE;
            InterlockedExchange(&g_jobs[i].stop, 0);
            StringCchCopyW(g_jobs[i].session, 64, sid ? sid : L"");
            g_chatBusy = TRUE;
            return &g_jobs[i];
        }
    }
    return NULL;
}
static void JobRemove(const WCHAR *sid)
{
    ChatJob *j = JobFind(sid);
    if (j) { j->used = FALSE; j->session[0] = 0; }
    g_chatBusy = JobCount() > 0;
}
static BOOL JobBusyFor(const WCHAR *sid)
{
    return JobFind(sid) != NULL;
}
/* 流式输出：正文先按纯文本即时落字，收完再整段按 markdown 重排 */
static BOOL g_streamActive = FALSE;      /* 这轮回答正在流式接收 */
static BOOL g_streamHeadDone = FALSE;    /* 已经打过「AI：」前缀 */
static int g_streamStart = 0;            /* 正文在富文本里的起始字符下标 */
static int g_streamChars = 0;            /* 已收到的字数 */
static DWORD g_streamT0 = 0, g_streamTFirst = 0;
/* 界面自适应：左侧历史卡片可折叠，输入卡按内容长高 */
static BOOL g_sideVisible = TRUE;
static BOOL g_sideUserSet = FALSE;
static int g_inputLines = 1;
static int g_inputTextW = 0;
typedef struct { WCHAR *role; WCHAR *content; } ChatMsg;
static ChatMsg g_chatMsgs[64];
static int g_chatMsgCount = 0;
static WCHAR g_chatSession[32];
typedef struct { WCHAR id[32]; WCHAR title[96]; } ChatSessionItem;
static ChatSessionItem g_sessions[100];
static int g_sessionCount = 0;
static BOOL g_scrollToEnd = TRUE;
static RECT g_chatSideRect;
static int g_chatLayW = -1, g_chatLayH = -1;
static void ChatRefreshList(void);
static void ChatLayout(HWND hwnd);
static void UpdateSideToggle(void);
static void ChatShowSideControls(BOOL show);
static void ChatSyncComposerHeight(HWND hwnd);
static void ChatAnimStart(HWND hwnd);
static void ChatSideAnimBegin(HWND hwnd);
static int ChatDesiredInputLines(HWND ed, int availW);
static void ChatWaitModel(void);
static BOOL ChatNearBottom(void);
static void ChatAppendRun(const WCHAR *s, int len, COLORREF color, BOOL bold, BOOL italic, BOOL code, int pt);
static void ChatAppendSystem(const WCHAR *text);
static LRESULT CALLBACK ChatListProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
static LRESULT CALLBACK PanelFieldProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
static int FontTextHeight(HFONT font);
static void ChatListContextMenu(HWND listHwnd, POINT screenPt);
static void ChatDeleteSessionAt(int idx);
#define CTX_OPEN  9101
#define CTX_DEL   9102
#define CTX_FILE  9103

#ifdef NORTHERN_WEB_UI
/* WebView2 界面层（northern-webui.c）：C 只管模型服务、流式、会话和配置，
   界面由 HTML/CSS 画，动画走浏览器的 CSS transition，不再用 GDI 逐帧刷控件。 */
void WebUiCreate(HWND hwnd);
void WebUiOnSize(HWND hwnd);
void WebUiAppendRun(const WCHAR *s, int len, COLORREF color, BOOL bold,
                    BOOL italic, BOOL code, int pt);
void WebUiSetStat(const WCHAR *s);
void WebUiClear(void);
void WebUiClearInput(void);
void WebUiStreamReset(void);
void WebUiPushSessions(void);
void WebUiPushModels(void);
void WebUiPushPanel(void);
void WebUiPushCtx(void);
void WebUiPushWebSearch(void);
void WebUiPushTools(void);
void WebUiRefreshTranscript(void);
void WebUiBusy(BOOL on);
void WebUiCodeFence(BOOL begin, const WCHAR *lang);
void WebUiSendText(const WCHAR *text);
void WebUiOnJsMessage(const WCHAR *json);
void WebUiTestJsCmd(void);
void ChatStopGeneration(void);
void ChatPickFile(void);
void ChatClearAttachment(void);
void ChatExportMarkdown(void);
void ChatRegenerate(void);
void WebUiPushAttach(void);
void WebUiAppendImage(const WCHAR *url);
void WebUiPushImageClear(void);
void WebUiAppendOptions(int n, WCHAR opts[][80]);
void ChatAttachImage(const WCHAR *url);
void WebUiDumpDom(void);
void WebUiRunJsFile(void);
void WebUiShowSplash(HWND hwnd);
void WebUiHideSplash(HWND hwnd);
void WebUiTickSplash(void);
#endif

static const char *g_keys[] = {
    "TELEGRAM_TOKEN", "TELEGRAM_PROXY",
    "NALANG_API_KEYS", "NALANG_API_URL",
    "NALANG_MODEL_XL", "NALANG_MODEL_TURBO",
    "ADMIN_IDS", "DATABASE_PATH"
};
#define KEY_COUNT ((int)(sizeof(g_keys) / sizeof(g_keys[0])))

static int S(int v) { return MulDiv(v, g_dpi, 96); }

/* 前向声明：聊天窗口先于这些界面工具使用 */
static HFONT MakeFont(int pt, int weight, const WCHAR *face);
static HWND MakeLabel(HWND parent, int id, const WCHAR *text, HFONT font);
static HWND MakeButton(HWND parent, int id, const WCHAR *text);
static HWND MakeEdit(HWND parent, int id, const WCHAR *text, DWORD extraStyle, HFONT font);
static void DrawRoundRect(HDC hdc, RECT *rc, int radius, COLORREF fill, COLORREF border);
#ifndef NORTHERN_OLDPAINT   /* 这个宏只给 A/B 实测用：定义了就走老的整条路径抗锯齿 */
static void DrawRoundRectLite(HDC hdc, const RECT *rc, int radius, COLORREF fill,
                              COLORREF border);
#endif
static void DrawButtonItem(const DRAWITEMSTRUCT *dis);
static void DrawChatListItem(const DRAWITEMSTRUCT *dis);
static LRESULT CALLBACK ChatPlaceholderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);

/* ---------------- UTF-8 / 文件 ---------------- */

static WCHAR *Utf8ToWide(const char *s)
{
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    WCHAR *w = (WCHAR *)malloc((size_t)n * sizeof(WCHAR));
    if (!w) return NULL;
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n))
        MultiByteToWideChar(CP_ACP, 0, s, -1, w, n);
    return w;
}

static char *WideToUtf8(const WCHAR *w)
{
    if (!w) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = (char *)malloc((size_t)n);
    if (!s) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static char *ReadAllBytes(const WCHAR *path, DWORD *outLen)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;

    DWORD size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE || size > 4 * 1024 * 1024) {
        CloseHandle(h);
        return NULL;
    }
    char *data = (char *)malloc((size_t)size + 1);
    if (!data) { CloseHandle(h); return NULL; }

    DWORD got = 0;
    if (!ReadFile(h, data, size, &got, NULL)) {
        free(data);
        CloseHandle(h);
        return NULL;
    }
    CloseHandle(h);
    data[got] = 0;
    if (outLen) *outLen = got;
    return data;
}

static BOOL WriteAllBytes(const WCHAR *path, const char *data, size_t len)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    DWORD written = 0;
    BOOL ok = WriteFile(h, data, (DWORD)len, &written, NULL) && written == (DWORD)len;
    CloseHandle(h);
    return ok;
}

/* 先写临时文件再替换，断电/崩溃时旧记录不会被截成空文件 */
static BOOL WriteAllBytesAtomic(const WCHAR *path, const char *data, size_t len)
{
    WCHAR tmp[MAX_PATH + 8];
    StringCchPrintfW(tmp, MAX_PATH + 8, L"%ls.tmp", path);
    if (!WriteAllBytes(tmp, data, len)) {
        DeleteFileW(tmp);
        return FALSE;
    }
    if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return FALSE;
    }
    return TRUE;
}

/* ---------------- 缓冲区 ---------------- */

static void BufInit(Buf *b)
{
    b->cap = 4096;
    b->len = 0;
    b->data = (char *)malloc(b->cap);
    if (b->data) b->data[0] = 0;
}

static void BufAdd(Buf *b, const char *s, size_t n)
{
    /* 没初始化过的 Buf 以前会静默丢掉内容，这里补一次分配，
       免得多一个用法就少一段莫名其妙的文本 */
    if (!b->data) BufInit(b);
    if (!b->data) return;
    while (b->len + n + 1 > b->cap) {
        size_t nc = b->cap * 2;
        char *np = (char *)realloc(b->data, nc);
        if (!np) return;
        b->data = np;
        b->cap = nc;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void BufAddStr(Buf *b, const char *s) { BufAdd(b, s, strlen(s)); }

static void BufFree(Buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* 隐藏窗口跑一条命令（解压 docx 之类），超时就杀掉 */
static BOOL RunHidden(const WCHAR *cmdline, DWORD timeoutMs)
{
    WCHAR *mut = _wcsdup(cmdline);
    if (!mut) return FALSE;
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(NULL, mut, NULL, NULL, FALSE,
                             CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(mut);
    if (!ok) return FALSE;
    BOOL done = FALSE;
    if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_OBJECT_0) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        done = (code == 0);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return done;
}

/* 跑一条命令并把 stdout+stderr 收回来（PDF 抽文本用），返回 malloc 的字节，调用方 free */
static char *RunCapture(const WCHAR *cmdline, DWORD timeoutMs, DWORD *outLen)
{
    if (outLen) *outLen = 0;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return NULL;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;
    WCHAR *mut = _wcsdup(cmdline);
    PROCESS_INFORMATION pi;
    BOOL ok = mut && CreateProcessW(NULL, mut, NULL, NULL, TRUE,
                                    CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(mut);
    CloseHandle(wr);                    /* 父进程关写端，子进程退出后才能读到 EOF */
    if (!ok) { CloseHandle(rd); return NULL; }

    Buf b;
    BufInit(&b);
    DWORD start = GetTickCount();
    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            char tmp[4096];
            DWORD want = avail > sizeof(tmp) ? sizeof(tmp) : avail;
            DWORD got = 0;
            if (ReadFile(rd, tmp, want, &got, NULL) && got)
                BufAdd(&b, tmp, got);
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
            for (;;) {
                char tmp[4096];
                DWORD got = 0;
                if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) || avail == 0) break;
                DWORD want = avail > sizeof(tmp) ? sizeof(tmp) : avail;
                if (!ReadFile(rd, tmp, want, &got, NULL) || !got) break;
                BufAdd(&b, tmp, got);
            }
            break;
        }
        if (GetTickCount() - start > timeoutMs) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    if (code != 0) { BufFree(&b); return NULL; }    /* 失败时别把 traceback 当成正文 */
    if (outLen) *outLen = (DWORD)b.len;
    return b.data;
}


/* ---------------- 配置 ---------------- */

static void CopyW(WCHAR *dst, size_t cap, const WCHAR *src)
{
    if (cap == 0) return;
    StringCchCopyW(dst, cap, src ? src : L"");
}

static void InitDefaults(void)
{
    CopyW(g_cfg.token, 512, L"");
    CopyW(g_cfg.proxy, 256, L"http://127.0.0.1:7897");
    CopyW(g_cfg.url, 512, L"http://127.0.0.1:8080/v1/chat/completions");
    CopyW(g_cfg.keys, 4096, L"ollama");
    CopyW(g_cfg.modelXl, 128, L"northern");
    CopyW(g_cfg.modelTurbo, 128, L"northern");
    CopyW(g_cfg.admin, 512, L"");
    CopyW(g_cfg.db, 512, L"./data/bot.db");
}

static WCHAR *FieldFor(const char *key, size_t klen, size_t *cap)
{
#define KEY_IS(s) (klen == strlen(s) && strncmp(key, s, klen) == 0)
    if (KEY_IS("TELEGRAM_TOKEN")) { if (cap) *cap = 512; return g_cfg.token; }
    if (KEY_IS("TELEGRAM_PROXY")) { if (cap) *cap = 256; return g_cfg.proxy; }
    if (KEY_IS("NALANG_API_KEYS")) { if (cap) *cap = 4096; return g_cfg.keys; }
    if (KEY_IS("NALANG_API_URL")) { if (cap) *cap = 512; return g_cfg.url; }
    if (KEY_IS("NALANG_MODEL_XL")) { if (cap) *cap = 128; return g_cfg.modelXl; }
    if (KEY_IS("NALANG_MODEL_TURBO")) { if (cap) *cap = 128; return g_cfg.modelTurbo; }
    if (KEY_IS("ADMIN_IDS")) { if (cap) *cap = 512; return g_cfg.admin; }
    if (KEY_IS("DATABASE_PATH")) { if (cap) *cap = 512; return g_cfg.db; }
#undef KEY_IS
    return NULL;
}

static void ParseEnv(const char *text)
{
    const char *p = text;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF)
        p += 3;

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;

        size_t start = 0;
        while (start < len && (p[start] == ' ' || p[start] == '\t')) start++;
        if (start < len && p[start] != '#') {
            const char *eq = (const char *)memchr(p + start, '=', len - start);
            if (eq) {
                size_t klen = (size_t)(eq - (p + start));
                while (klen && (p[start + klen - 1] == ' ' || p[start + klen - 1] == '\t'))
                    klen--;
                const char *val = eq + 1;
                size_t vlen = len - (size_t)(val - p);
                while (vlen && (*val == ' ' || *val == '\t')) { val++; vlen--; }
                while (vlen && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;

                size_t cap = 0;
                WCHAR *field = FieldFor(p + start, klen, &cap);
                if (field && cap) {
                    char *tmp = (char *)malloc(vlen + 1);
                    if (tmp) {
                        memcpy(tmp, val, vlen);
                        tmp[vlen] = 0;
                        WCHAR *w = Utf8ToWide(tmp);
                        if (w) {
                            CopyW(field, cap, w);
                            free(w);
                        }
                        free(tmp);
                    }
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static void LoadConfig(void)
{
    InitDefaults();
    DWORD len = 0;
    char *text = ReadAllBytes(g_envPath, &len);
    if (text) {
        ParseEnv(text);
        free(text);
    }
}

static BOOL SaveConfig(void)
{
    DWORD len = 0;
    char *orig = ReadAllBytes(g_envPath, &len);
    Buf out;
    BufInit(&out);
    if (!out.data) { free(orig); return FALSE; }

    BOOL seen[KEY_COUNT];
    memset(seen, 0, sizeof(seen));

    const char *p = orig ? orig : "";
    if (orig) {
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
            (unsigned char)p[2] == 0xBF)
            p += 3;
    }

    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        size_t clean = llen;
        if (clean && p[clean - 1] == '\r') clean--;

        size_t start = 0;
        while (start < clean && (p[start] == ' ' || p[start] == '\t')) start++;

        BOOL replaced = FALSE;
        if (start < clean && p[start] != '#') {
            const char *eq = (const char *)memchr(p + start, '=', clean - start);
            if (eq) {
                size_t klen = (size_t)(eq - (p + start));
                while (klen && (p[start + klen - 1] == ' ' || p[start + klen - 1] == '\t'))
                    klen--;
                for (int i = 0; i < KEY_COUNT; i++) {
                    if (klen == strlen(g_keys[i]) && !strncmp(p + start, g_keys[i], klen)) {
                        WCHAR *field = FieldFor(g_keys[i], klen, NULL);
                        char *val = WideToUtf8(field);
                        BufAddStr(&out, g_keys[i]);
                        BufAddStr(&out, "=");
                        BufAddStr(&out, val ? val : "");
                        BufAddStr(&out, "\n");
                        free(val);
                        seen[i] = TRUE;
                        replaced = TRUE;
                        break;
                    }
                }
            }
        }
        if (!replaced) {
            BufAdd(&out, p, clean);
            BufAddStr(&out, "\n");
        }
        if (!eol) break;
        p = eol + 1;
    }

    for (int i = 0; i < KEY_COUNT; i++) {
        if (!seen[i]) {
            WCHAR *field = FieldFor(g_keys[i], strlen(g_keys[i]), NULL);
            char *val = WideToUtf8(field);
            BufAddStr(&out, g_keys[i]);
            BufAddStr(&out, "=");
            BufAddStr(&out, val ? val : "");
            BufAddStr(&out, "\n");
            free(val);
        }
    }

    BOOL ok = WriteAllBytes(g_envPath, out.data, out.len);
    BufFree(&out);
    free(orig);
    return ok;
}

/* ---------------- 日志 ---------------- */

static void StripAnsi(WCHAR *s)
{
    WCHAR *r = s, *w = s;
    while (*r) {
        if (r[0] == 0x1B && r[1] == L'[') {
            r += 2;
            while (*r && ((*r >= L'0' && *r <= L'9') || *r == L';' || *r == L'?'))
                r++;
            if (*r) r++;
            continue;
        }
        *w++ = *r++;
    }
    *w = 0;
}

static COLORREF ColorForText(const WCHAR *msg)
{
    if (wcsstr(msg, L"[错误]") || wcsstr(msg, L"[失败]") ||
        wcsstr(msg, L"ERROR") || wcsstr(msg, L"Error") ||
        wcsstr(msg, L"error"))
        return RGB(252, 165, 165);
    if (wcsstr(msg, L"[警告]") || wcsstr(msg, L"WARN") || wcsstr(msg, L"warn"))
        return RGB(251, 191, 36);
    if (wcsstr(msg, L"[通过]") || wcsstr(msg, L"成功") ||
        wcsstr(msg, L"started successfully"))
        return RGB(110, 231, 183);
    if (!wcsncmp(msg, L"[系统]", 4) || !wcsncmp(msg, L"[自检]", 4))
        return RGB(147, 197, 253);
    return RGB(215, 222, 233);
}

static void DetectBotUser(const WCHAR *msg)
{
    const WCHAR *p = wcsstr(msg, L"Telegram 机器人：@");
    if (!p) return;
    p += wcslen(L"Telegram 机器人：@");
    int n = 0;
    while (p[n] && ((p[n] >= L'0' && p[n] <= L'9') ||
                    (p[n] >= L'a' && p[n] <= L'z') ||
                    (p[n] >= L'A' && p[n] <= L'Z') || p[n] == L'_') && n < 63) {
        g_botUser[n] = p[n];
        n++;
    }
    g_botUser[n] = 0;
    if (n > 0 && g_btnTg) EnableWindow(g_btnTg, TRUE);
}

static void AppendLog(const WCHAR *msg)
{
    if (!g_log || !IsWindow(g_log) || !msg) return;

    WCHAR *copy = _wcsdup(msg);
    if (!copy) return;
    StripAnsi(copy);
    DetectBotUser(copy);

    SYSTEMTIME st;
    GetLocalTime(&st);
    WCHAR stamp[24];
    StringCchPrintfW(stamp, 24, L"%02d:%02d:%02d  ", st.wHour, st.wMinute, st.wSecond);

    WCHAR *line = (WCHAR *)malloc((wcslen(stamp) + wcslen(copy) + 4) * sizeof(WCHAR));
    if (!line) { free(copy); return; }
    StringCchCopyW(line, wcslen(stamp) + 1, stamp);
    StringCchCatW(line, wcslen(stamp) + wcslen(copy) + 4, copy);
    StringCchCatW(line, wcslen(stamp) + wcslen(copy) + 4, L"\r\n");

    LONG total = (LONG)SendMessageW(g_log, WM_GETTEXTLENGTH, 0, 0);
    if (total > LOG_CHAR_LIMIT) {
        SendMessageW(g_log, EM_SETSEL, 0, total / 5);
        SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
    }

    SendMessageW(g_log, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
    if (g_rich) {
        CHARFORMATW cf;
        memset(&cf, 0, sizeof(cf));
        cf.cbSize = sizeof(cf);
        cf.dwMask = CFM_COLOR;
        cf.crTextColor = ColorForText(copy);
        SendMessageW(g_log, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    }
    SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)line);
    SendMessageW(g_log, EM_SCROLLCARET, 0, 0);

    free(line);
    free(copy);
}

static void PostLogUtf8(const char *text)
{
    WCHAR *w = Utf8ToWide(text);
    if (!w) return;
    if (g_hMain && IsWindow(g_hMain))
        PostMessageW(g_hMain, WM_APP_LOG, 0, (LPARAM)w);
    else
        free(w);
}

/* ---------------- 进程 ---------------- */

static BOOL FindNode(WCHAR *out, size_t cap)
{
    const WCHAR *cands[] = {
        L"D:\\Programs\\node20\\node.exe",
        L"D:\\Programs\\node\\node.exe"
    };
    for (int i = 0; i < 2; i++) {
        if (GetFileAttributesW(cands[i]) != INVALID_FILE_ATTRIBUTES) {
            CopyW(out, cap, cands[i]);
            return TRUE;
        }
    }
    WCHAR found[MAX_PATH];
    if (SearchPathW(NULL, L"node.exe", NULL, MAX_PATH, found, NULL)) {
        CopyW(out, cap, found);
        return TRUE;
    }
    return FALSE;
}

static DWORD WINAPI ReaderThread(LPVOID param)
{
    ReaderArgs *a = (ReaderArgs *)param;
    char chunk[4096];
    char *line = (char *)malloc(16384);
    size_t len = 0;

    if (line) {
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(a->pipe, chunk, sizeof(chunk), &got, NULL) || got == 0)
                break;
            for (DWORD i = 0; i < got; i++) {
                char c = chunk[i];
                if (c == '\n') {
                    if (len && line[len - 1] == '\r') len--;
                    line[len] = 0;
                    if (len) PostLogUtf8(line);
                    len = 0;
                } else if (len < 16000) {
                    line[len++] = c;
                }
            }
        }
        if (len) {
            if (line[len - 1] == '\r') len--;
            line[len] = 0;
            if (len) PostLogUtf8(line);
        }
        free(line);
    }

    CloseHandle(a->pipe);
    WaitForSingleObject(a->process, 5000);
    DWORD code = 1;
    GetExitCodeProcess(a->process, &code);
    BOOL isCheck = a->isCheck;
    free(a);

    if (g_hMain && IsWindow(g_hMain))
        PostMessageW(g_hMain, WM_APP_DONE, (WPARAM)isCheck, (LPARAM)code);
    return 0;
}

static BOOL SpawnNode(const WCHAR *script, BOOL isCheck)
{
    WCHAR node[MAX_PATH];
    if (!FindNode(node, MAX_PATH)) {
        MessageBoxW(g_hMain,
            L"找不到 Node.js。\n\n预期位置：D:\\Programs\\node20\\node.exe\n"
            L"请确认便携版 Node 还在，或把 node.exe 放进 PATH。",
            L"缺少 Node.js", MB_ICONERROR);
        return FALSE;
    }

    WCHAR cmd[2048];
    StringCchPrintfW(cmd, 2048, L"\"%ls\" \"%ls\"", node, script);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = NULL, wr = NULL, nul = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return FALSE;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      &sa, OPEN_EXISTING, 0, NULL);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessW(node, cmd, NULL, NULL, TRUE,
                             CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                             NULL, g_appDir, &si, &pi);
    CloseHandle(wr);
    if (nul) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        WCHAR msg[256];
        StringCchPrintfW(msg, 256, L"启动 Node 失败（错误码 %lu）。", GetLastError());
        MessageBoxW(g_hMain, msg, L"启动失败", MB_ICONERROR);
        return FALSE;
    }

    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(job, pi.hProcess);
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    if (isCheck) {
        g_checkProc = pi.hProcess;
        g_checkJob = job;
    } else {
        g_botProc = pi.hProcess;
        g_botJob = job;
    }

    ReaderArgs *ra = (ReaderArgs *)malloc(sizeof(ReaderArgs));
    if (!ra) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(rd);
        return FALSE;
    }
    ra->pipe = rd;
    ra->process = pi.hProcess;
    ra->isCheck = isCheck;

    HANDLE th = CreateThread(NULL, 0, ReaderThread, ra, 0, NULL);
    if (th) CloseHandle(th);
    return TRUE;
}

static void TerminateBot(void)
{
    if (g_botJob) TerminateJobObject(g_botJob, 1);
    else if (g_botProc) TerminateProcess(g_botProc, 1);
}

static void TerminateCheck(void)
{
    if (g_checkJob) TerminateJobObject(g_checkJob, 1);
    else if (g_checkProc) TerminateProcess(g_checkProc, 1);
}

/* ---------------- 本地模型服务 ---------------- */

static BOOL IsLocalUrl(const WCHAR *url)
{
    if (!url) return FALSE;
    WCHAR pat[64];
    StringCchPrintfW(pat, 64, L"127.0.0.1:%d", g_port);
    if (wcsstr(url, pat)) return TRUE;
    StringCchPrintfW(pat, 64, L"localhost:%d", g_port);
    return wcsstr(url, pat) != NULL;
}

/* 本地服务健康检查。
   旧写法每次都要拉起一个 curl.exe 并等它最多 1.6 秒，切换一次模式要在
   UI 线程上连查好几回，窗口就僵在那里。现在分两步：先查系统 TCP 表（瞬间），
   端口真在听才发一次 /health；结果再缓存 0.5 秒，避免同一次点击里反复探测。 */
typedef struct {
    DWORD tick;
    BOOL  alive;
    BOOL  valid;
} LocalProbeCache;

static LocalProbeCache g_localProbe;

/* 第一步：查系统 TCP 表，看这个端口有没有人在听。0.1 毫秒，不用真发包——
   这台机器上"连一个没人听的端口"会被网络栈拖到两秒，绝对不能在界面上做。 */
static BOOL LocalPortIsListening(void)
{
    ULONG size = 0;
    ULONG e = GetTcpTable(NULL, &size, FALSE);
    if (e != ERROR_INSUFFICIENT_BUFFER && e != NO_ERROR) return FALSE;
    if (size < sizeof(MIB_TCPTABLE)) return FALSE;
    PMIB_TCPTABLE tab = (PMIB_TCPTABLE)malloc(size);
    if (!tab) return FALSE;
    BOOL found = FALSE;
    if (GetTcpTable(tab, &size, FALSE) == NO_ERROR) {
        for (DWORD i = 0; i < tab->dwNumEntries; i++) {
            PMIB_TCPROW r = &tab->table[i];
            if (r->dwState != MIB_TCP_STATE_LISTEN) continue;
            if (r->dwLocalAddr != 0 && r->dwLocalAddr != 0x0100007F) continue;
            if ((int)ntohs((u_short)r->dwLocalPort) == g_port) { found = TRUE; break; }
        }
    }
    free(tab);
    return found;
}

/* 第二步：端口在听，再要一次 /health，分清"已经能问"还是"模型还在加载" */
static BOOL LocalHealthReply(void)
{
    BOOL ready = FALSE;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return FALSE;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)g_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    connect(s, (struct sockaddr *)&a, sizeof a);

    fd_set wf;
    FD_ZERO(&wf);
    FD_SET(s, &wf);
    TIMEVAL tv;
    tv.tv_sec = 0;
    tv.tv_usec = 150000;                 /* 连上最多等 150ms */
    if (select(0, NULL, &wf, NULL, &tv) == 1) {
        int err = 0, len = sizeof err;
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
        if (err == 0) {
            nb = 0;
            ioctlsocket(s, FIONBIO, &nb);
            DWORD ms = 250;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&ms, sizeof ms);
            static const char req[] =
                "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            if (send(s, req, (int)(sizeof(req) - 1), 0) > 0) {
                char buf[128];
                int n = recv(s, buf, (int)sizeof(buf) - 1, 0);
                if (n >= 12 && strncmp(buf, "HTTP/1.", 7) == 0) {
                    int first = buf[9] - '0';    /* "HTTP/1.1 200 OK" 的第一位 */
                    ready = (first >= 2 && first < 4);
                }
            }
        }
    }
    closesocket(s);
    return ready;
}

static BOOL LocalServerProbe(void)
{
    if (!LocalPortIsListening()) return FALSE;
    return LocalHealthReply();
}

static void InvalidateLocalProbe(void)
{
    g_localProbe.valid = FALSE;
    g_localProbe.alive = FALSE;
}

static BOOL LocalServerRunning(void)
{
    DWORD now = GetTickCount();
    /* 活着的答案可以多信一会儿（我们自己停服务时会主动作废）；
       判死的答案只留 0.3 秒，模型刚起来就能马上被发现。 */
    DWORD ttl = g_localProbe.alive ? 2000 : 300;
    if (g_localProbe.valid && now - g_localProbe.tick < ttl)
        return g_localProbe.alive;
    BOOL alive = LocalServerProbe();
    g_localProbe.tick = now;
    g_localProbe.alive = alive;
    g_localProbe.valid = TRUE;
    return alive;
}

static void PostWideLog(const WCHAR *text)
{
    if (!text || !g_hMain || !IsWindow(g_hMain)) return;
    WCHAR *copy = _wcsdup(text);
    if (copy) PostMessageW(g_hMain, WM_APP_LOG, 0, (LPARAM)copy);
}

/* 给观察线程用的引擎进程句柄副本。g_modelProc 随时可能被切换/关闭流程回收，
   所以复制一份自己拿着，谁拿到谁负责关。 */
static HANDLE EngineProcHandleForWatcher(void)
{
    if (!g_modelProc) return NULL;
    HANDLE dup = NULL;
    DuplicateHandle(GetCurrentProcess(), g_modelProc, GetCurrentProcess(), &dup,
                    SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0);
    return dup;
}

static const WCHAR *EngineLogNote(void)
{
    return g_engineLog[0] ? g_engineLog : L"data\\engine.log";
}

/* 等引擎能用。返回 TRUE=就绪；*died=TRUE 表示引擎自己退出了，*exitCode 是它的退出码。
   proc 是交给我们接手的进程句柄副本，本函数负责关掉它。 */
static BOOL ModelReadyWait(HANDLE proc, int ticks, BOOL *died, DWORD *exitCode)
{
    BOOL ready = FALSE;
    for (int i = 0; i < ticks; i++) {
        Sleep(700);
        InvalidateLocalProbe();
        if (LocalServerRunning()) { ready = TRUE; break; }
        /* 端口一直没通有两种可能：模型还在慢慢装，或者引擎已经退了。
           以前这两种都得空等到超时，后者其实当场就能说。 */
        if (proc && WaitForSingleObject(proc, 0) != WAIT_TIMEOUT) {
            if (g_modelOwned) {                    /* 我们自己停掉的不算出事（切模型、切云端） */
                *died = TRUE;
                GetExitCodeProcess(proc, exitCode);
            }
            break;
        }
    }
    if (proc) CloseHandle(proc);
    return ready;
}

static DWORD WINAPI ModelWaitThread(LPVOID param)
{
    BOOL died = FALSE;
    DWORD code = 0;
    if (ModelReadyWait((HANDLE)param, 130, &died, &code)) {
        WCHAR okmsg[96];
        StringCchPrintfW(okmsg, 96, L"[本地] 模型服务已就绪（http://127.0.0.1:%d）。", g_port);
        PostWideLog(okmsg);
        return 0;
    }
    WCHAR err[320];
    if (died) {
        StringCchPrintfW(err, 320, L"[错误] 模型服务刚启动就退出了（退出码 %lu）。日志：%ls",
                         (unsigned long)code, EngineLogNote());
    } else {
        StringCchPrintfW(err, 320, L"[错误] 本地模型服务 90 秒内没有就绪，请检查模型文件和显存占用。");
    }
    PostWideLog(err);
    return 0;
}

/* ---------------- 云端配置 ---------------- */
static void TrimW(WCHAR *s);
static void SetStatus(StatusKind kind, const WCHAR *text);
static void ShowModePanel(BOOL show);
static void UpdateModePanel(void);

static void CloudDataPath(const WCHAR *name, WCHAR *out, size_t cap)
{
    WCHAR data[MAX_PATH];
    StringCchPrintfW(data, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(data, NULL);
    StringCchPrintfW(out, cap, L"%ls\\%ls", data, name);
}

static void LoadCloudConfig(void)
{
    WCHAR path[MAX_PATH];
    CloudDataPath(L"cloud.txt", path, MAX_PATH);
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    if (!b) return;
    WCHAR *w = Utf8ToWide(b);
    free(b);
    if (!w) return;
    WCHAR *line = w;
    WCHAR *fields[3] = { g_cloudUrl, g_cloudKey, g_cloudModel };
    size_t caps[3] = { 512, 512, 128 };
    for (int i = 0; i < 3 && line; i++) {
        WCHAR *nl = wcschr(line, L'\n');
        if (nl) *nl = 0;
        TrimW(line);
        if (line[0]) StringCchCopyW(fields[i], caps[i], line);
        line = nl ? nl + 1 : NULL;
    }
    free(w);

    CloudDataPath(L"mode.txt", path, MAX_PATH);
    b = ReadAllBytes(path, &len);
    if (b) {
        g_cloudMode = (b[0] == 'c');
        free(b);
    }

    g_cloudModelCount = 0;
    CloudDataPath(L"cloud-models.txt", path, MAX_PATH);
    b = ReadAllBytes(path, &len);
    if (b) {
        WCHAR *mw = Utf8ToWide(b);
        free(b);
        WCHAR *line = mw;
        while (line && *line && g_cloudModelCount < 64) {
            WCHAR *nl = wcschr(line, L'\n');
            if (nl) *nl = 0;
            TrimW(line);
            if (line[0]) {
                StringCchCopyW(g_cloudModels[g_cloudModelCount], 128, line);
                g_cloudModelCount++;
            }
            line = nl ? nl + 1 : NULL;
        }
        free(mw);
    }
}

static void SaveCloudModels(void)
{
    Buf b;
    BufInit(&b);
    for (int i = 0; i < g_cloudModelCount; i++) {
        char *u = WideToUtf8(g_cloudModels[i]);
        if (u) { BufAddStr(&b, u); free(u); }
        BufAddStr(&b, "\n");
    }
    WCHAR path[MAX_PATH];
    CloudDataPath(L"cloud-models.txt", path, MAX_PATH);
    WriteAllBytesAtomic(path, b.data ? b.data : "", b.len);
    BufFree(&b);
}

static void SaveCloudConfig(void)
{
    Buf b;
    BufInit(&b);
    char *u = WideToUtf8(g_cloudUrl);
    char *k = WideToUtf8(g_cloudKey);
    char *m = WideToUtf8(g_cloudModel);
    if (u) { BufAddStr(&b, u); free(u); }
    BufAddStr(&b, "\n");
    if (k) { BufAddStr(&b, k); free(k); }
    BufAddStr(&b, "\n");
    if (m) { BufAddStr(&b, m); free(m); }
    WCHAR path[MAX_PATH];
    CloudDataPath(L"cloud.txt", path, MAX_PATH);
    WriteAllBytesAtomic(path, b.data ? b.data : "", b.len);
    BufFree(&b);
}

static void SaveCloudMode(void)
{
    WCHAR path[MAX_PATH];
    CloudDataPath(L"mode.txt", path, MAX_PATH);
    WriteAllBytesAtomic(path, g_cloudMode ? "cloud" : "local",
                        g_cloudMode ? 5 : 5);
}

static BOOL ParseEndpoint(const WCHAR *url, WCHAR *host, size_t hcap,
                          int *port, BOOL *https, WCHAR *path, size_t pcap)
{
    if (!url || !url[0]) return FALSE;
    BOOL tls = FALSE;
    const WCHAR *p = url;
    if (!_wcsnicmp(p, L"https://", 8)) { tls = TRUE; p += 8; }
    else if (!_wcsnicmp(p, L"http://", 7)) { p += 7; }
    else return FALSE;

    const WCHAR *slash = wcschr(p, L'/');
    const WCHAR *hend = slash ? slash : p + wcslen(p);
    const WCHAR *colon = NULL;
    for (const WCHAR *t = p; t < hend; t++)
        if (*t == L':') colon = t;

    size_t hlen = (size_t)((colon ? colon : hend) - p);
    if (hlen == 0 || hlen >= hcap) return FALSE;
    wmemcpy(host, p, hlen);
    host[hlen] = 0;

    int pn = tls ? 443 : 80;
    if (colon) pn = _wtoi(colon + 1);
    if (pn <= 0 || pn > 65535) pn = tls ? 443 : 80;

    if (slash && slash[0]) StringCchCopyW(path, pcap, slash);
    else StringCchCopyW(path, pcap, L"/v1/chat/completions");

    *port = pn;
    *https = tls;
    return TRUE;
}

static BOOL HttpGetToBufP(const WCHAR *url, const WCHAR *key, int proto,
                          Buf *out, DWORD *statusOut)
{
    WCHAR host[256], path[512];
    int port = 0;
    BOOL tls = FALSE;
    if (!ParseEndpoint(url, host, 256, &port, &tls, path, 512)) return FALSE;

    BOOL ok = FALSE;
    HINTERNET ses = WinHttpOpen(L"Northern/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return FALSE;
    WinHttpSetTimeouts(ses, 8000, 8000, 8000, 15000);
    HINTERNET con = WinHttpConnect(ses, host, (INTERNET_PORT)port, 0);
    HINTERNET rq = NULL;
    if (con)
        rq = WinHttpOpenRequest(con, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0);
    if (rq) {
        if (key && key[0]) {
            WCHAR auth[600];
            StringCchPrintfW(auth, 600, L"Authorization: Bearer %ls\r\n", key);
            WinHttpAddRequestHeaders(rq, auth, -1L, WINHTTP_ADDREQ_FLAG_ADD);
        }
        if (WinHttpSendRequest(rq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) &&
            WinHttpReceiveResponse(rq, NULL)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(rq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            if (statusOut) *statusOut = status;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(rq, &avail) || avail == 0) break;
                char *tmp = (char *)malloc(avail + 1);
                if (!tmp) break;
                DWORD got = 0;
                if (!WinHttpReadData(rq, tmp, avail, &got) || got == 0) { free(tmp); break; }
                BufAdd(out, tmp, got);
                free(tmp);
            }
            ok = (status == 200);
        }
    }
    if (rq) WinHttpCloseHandle(rq);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

static BOOL HttpGetToBuf(const WCHAR *url, const WCHAR *key, Buf *out, DWORD *statusOut)
{
    return HttpGetToBufP(url, key, 0, out, statusOut);
}

static int ParseModelIds(const char *json, WCHAR models[][128], int max)
{
    if (!json) return 0;
    int n = 0;
    const char *p = json;
    while (n < max && (p = strstr(p, "\"id\"")) != NULL) {
        p = strchr(p, ':');
        if (!p) break;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') break;
        p++;
        const char *e = p;
        while (*e && *e != '"') e++;
        size_t len = (size_t)(e - p);
        if (len > 0 && len < 127) {
            char id[128];
            memcpy(id, p, len);
            id[len] = 0;
            WCHAR *w = Utf8ToWide(id);
            if (w && w[0]) {
                BOOL dup = FALSE;
                for (int i = 0; i < n; i++)
                    if (!_wcsicmp(models[i], w)) { dup = TRUE; break; }
                if (!dup) {
                    StringCchCopyW(models[n], 128, w);
                    n++;
                }
            }
            free(w);
        }
        p = e;
    }
    return n;
}

/* 拉取 /models；返回模型数，失败返回 -1 并填 err */
static WCHAR *JsonStringValue(const char *body, const char *key, const char **end);

static int ParseGeminiModels(const char *json, WCHAR models[][128], int max)
{
    if (!json) return 0;
    int n = 0;
    const char *p = json;
    while (n < max && (p = strstr(p, "\"name\"")) != NULL) {
        const char *end = NULL;
        WCHAR *v = JsonStringValue(p, "\"name\"", &end);
        p += 6;
        if (!v) continue;
        const WCHAR *id = v;
        if (!wcsncmp(id, L"models/", 7)) id += 7;
        if (id[0]) StringCchCopyW(models[n++], 128, id);
        free(v);
    }
    return n;
}

static int FetchCloudModels(const WCHAR *url, const WCHAR *key, WCHAR *err, size_t errcap)
{
    int proto = 0;
    if (wcsstr(url, L"anthropic") || wcsstr(url, L"/v1/messages")) proto = 1;
    else if (wcsstr(url, L"gemini") || wcsstr(url, L"generativelanguage")) proto = 2;

    WCHAR modelsUrl[512];
    StringCchCopyW(modelsUrl, 512, url);
    WCHAR *p = wcsstr(modelsUrl, L"/chat/completions");
    if (p) {
        StringCchCopyW(p, 512 - (size_t)(p - modelsUrl), L"/models");
    } else {
        size_t L = wcslen(modelsUrl);
        while (L && modelsUrl[L - 1] == L'/') modelsUrl[--L] = 0;
        if (proto == 1) StringCchCatW(modelsUrl, 512, L"/v1/models");
        else if (proto == 2) StringCchCatW(modelsUrl, 512, L"/v1beta/models");
        else StringCchCatW(modelsUrl, 512, L"/models");
    }

    Buf body;
    BufInit(&body);
    DWORD status = 0;
    BOOL ok = HttpGetToBufP(modelsUrl, key, proto, &body, &status);
    int n = 0;
    if (ok) {
        n = (proto == 2) ? ParseGeminiModels(body.data, g_cloudModels, 64)
                         : ParseModelIds(body.data, g_cloudModels, 64);
        g_cloudModelCount = n;
    } else {
        StringCchPrintfW(err, errcap,
            status ? L"获取失败：HTTP %lu" : L"获取失败：连不上或地址不对", status);
    }
    BufFree(&body);
    return ok ? n : -1;
}

/* ---------------- 模型清单与服务启动 ---------------- */

typedef struct {
    WCHAR name[64];
    WCHAR file[MAX_PATH];
    WCHAR args[512];
    BOOL missing;
} ModelProfile;

static ModelProfile g_models[12];
static int g_modelCount = 0;
static int g_modelSel = 0;

static const WCHAR *DefaultModelsText =
    L"# 显示名 | GGUF 文件（相对本目录） | 额外参数\n"
    L"# 切换模型时按这一行的参数重启推理服务；改完保存本文件即可生效。\n"
    L"Gemma 4 26B-A4B | model\\gemma-4-26B-A4B-it-abliterated-UD-Q4_K_M.gguf | -c 32768 -ngl 99 -ncmoe 16 -fa on -ctk q8_0 -ctv q8_0\n"
    L"Gemma 4 12B 稠密 | model\\gemma-4-12B-it-abliterated-uncensored.Q4_K_M.gguf | -c 32768 -ngl 99 -fa on -ctk q8_0 -ctv q8_0\n";

static void TrimW(WCHAR *s)
{
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t' ||
                 s[n - 1] == L'\r' || s[n - 1] == L'\n'))
        s[--n] = 0;
    size_t lead = 0;
    while (s[lead] == L' ' || s[lead] == L'\t') lead++;
    if (lead) memmove(s, s + lead, (n - lead + 1) * sizeof(WCHAR));
}

static BOOL ModelPathOf(int idx, WCHAR *out, size_t cap)
{
    if (idx < 0 || idx >= g_modelCount) return FALSE;
    const WCHAR *f = g_models[idx].file;
    if ((f[0] && f[1] == L':') || f[0] == L'\\')
        StringCchCopyW(out, cap, f);
    else
        StringCchPrintfW(out, cap, L"%ls\\%ls", g_appDir, f);
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

static void AddModelProfile(WCHAR *name, WCHAR *file, WCHAR *args)
{
    TrimW(name);
    TrimW(file);
    TrimW(args);
    if (!name[0] || !file[0]) return;
    if (g_modelCount >= (int)(sizeof(g_models) / sizeof(g_models[0]))) return;
    ModelProfile *m = &g_models[g_modelCount];
    memset(m, 0, sizeof(*m));
    StringCchCopyW(m->name, 64, name);
    StringCchCopyW(m->file, MAX_PATH, file);
    StringCchCopyW(m->args, 512, args[0] ? args :
                   L"-c 16384 -ngl 99 -fa on -ctk q8_0 -ctv q8_0");
    g_modelCount++;
}

static void LoadActiveModel(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\data\\active-model.txt", g_appDir);
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    if (!b) return;
    WCHAR *w = Utf8ToWide(b);
    free(b);
    if (!w) return;
    TrimW(w);
    for (int i = 0; i < g_modelCount; i++) {
        if (!_wcsicmp(g_models[i].name, w) || !_wcsicmp(g_models[i].file, w)) {
            g_modelSel = i;
            break;
        }
    }
    free(w);
}

static void SaveActiveModel(void)
{
    WCHAR data[MAX_PATH], path[MAX_PATH];
    StringCchPrintfW(data, MAX_PATH, L"%ls\\data", g_appDir);
#ifdef NORTHERN_TEST_HOOKS
    TestStage("save:begin");
#endif
    CreateDirectoryW(data, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\active-model.txt", data);
    char *u = WideToUtf8(g_models[g_modelSel].file);
#ifdef NORTHERN_TEST_HOOKS
    TestStage("save:prep");
#endif
    if (u) { WriteAllBytes(path, u, strlen(u)); free(u); }
#ifdef NORTHERN_TEST_HOOKS
    TestStage("save:wrote");
#endif
}

/* ---- 自动发现 model 目录里的 GGUF ---- */
static BOOL ReadExact(HANDLE h, void *buf, DWORD n)
{
    DWORD got = 0;
    return ReadFile(h, buf, n, &got, NULL) && got == n;
}

static BOOL SkipExact(HANDLE h, LONGLONG n)
{
    LARGE_INTEGER li;
    li.QuadPart = n;
    return SetFilePointerEx(h, li, NULL, FILE_CURRENT) != 0;
}

static BOOL SkipGgufValue(HANDLE h, DWORD type)
{
    static const int sz[13] = { 1, 1, 2, 2, 4, 4, 4, 1, 0, 0, 8, 8, 8 };
    if (type < 13 && sz[type] > 0) return SkipExact(h, sz[type]);
    if (type == 8) {
        unsigned long long len = 0;
        if (!ReadExact(h, &len, 8)) return FALSE;
        return SkipExact(h, (LONGLONG)len);
    }
    if (type == 9) {
        DWORD et = 0;
        unsigned long long cnt = 0;
        if (!ReadExact(h, &et, 4) || !ReadExact(h, &cnt, 8)) return FALSE;
        if (cnt > 100000) return FALSE;
        if (et < 13 && sz[et] > 0) return SkipExact(h, (LONGLONG)cnt * sz[et]);
        if (et == 8) {
            for (unsigned long long i = 0; i < cnt; i++) {
                unsigned long long len = 0;
                if (!ReadExact(h, &len, 8)) return FALSE;
                if (len > (1u << 20)) return FALSE;
                if (!SkipExact(h, (LONGLONG)len)) return FALSE;
            }
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

/* 读 GGUF 元数据里的 expert_count；失败返回 0 */
static int GgufExpertCount(const WCHAR *path)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    char magic[4];
    DWORD ver = 0;
    unsigned long long tensors = 0, kvs = 0;
    if (!ReadExact(h, magic, 4) || memcmp(magic, "GGUF", 4) != 0 ||
        !ReadExact(h, &ver, 4) || !ReadExact(h, &tensors, 8) ||
        !ReadExact(h, &kvs, 8) || kvs > 100000) {
        CloseHandle(h);
        return 0;
    }

    int experts = 0;
    for (unsigned long long i = 0; i < kvs; i++) {
        unsigned long long klen = 0;
        if (!ReadExact(h, &klen, 8) || klen == 0 || klen > 512) break;
        char key[513];
        if (!ReadExact(h, key, (DWORD)klen)) break;
        key[klen] = 0;
        DWORD type = 0;
        if (!ReadExact(h, &type, 4)) break;

        if (strstr(key, "expert_count")) {
            if (type == 4) {
                DWORD v = 0;
                if (ReadExact(h, &v, 4)) { experts = (int)v; break; }
            } else if (type == 10) {
                unsigned long long v = 0;
                if (ReadExact(h, &v, 8)) { experts = (int)v; break; }
            }
        }
        if (!SkipGgufValue(h, type)) break;
    }
    CloseHandle(h);
    return experts;
}

static void FriendlyNameOf(const WCHAR *file, WCHAR *out, size_t cap)
{
    StringCchCopyW(out, cap, file);
    WCHAR *dot = wcsrchr(out, L'.');
    if (dot && !_wcsicmp(dot, L".gguf")) *dot = 0;
    dot = wcsrchr(out, L'.');
    if (dot && (dot[1] == L'Q' || dot[1] == L'I' || dot[1] == L'F' || dot[1] == L'B')) {
        BOOL digit = FALSE;
        for (WCHAR *t = dot + 1; *t; t++)
            if (*t >= L'0' && *t <= L'9') { digit = TRUE; break; }
        if (digit) *dot = 0;
    }
}

static void ScanModelDir(void)
{
    WCHAR dir[MAX_PATH], search[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\model", g_appDir);
    StringCchPrintfW(search, MAX_PATH, L"%ls\\*.gguf", dir);

    WCHAR names[200][MAX_PATH];
    int n = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n < 200) StringCchCopyW(names[n++], MAX_PATH, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    for (int i = 0; i < n; i++) {
        /* 视觉投影文件（mmproj-*.gguf）不是能单独聊天的模型，别自动收进列表 */
        BOOL isMmproj = FALSE;
        for (const WCHAR *t = names[i]; *t && *t != L'.'; t++) {
            if (_wcsnicmp(t, L"mmproj", 6) == 0) { isMmproj = TRUE; break; }
        }
        if (isMmproj) continue;
        WCHAR rel[MAX_PATH], full[MAX_PATH];
        StringCchPrintfW(rel, MAX_PATH, L"model\\%ls", names[i]);
        StringCchPrintfW(full, MAX_PATH, L"%ls\\%ls", g_appDir, rel);

        BOOL listed = FALSE;
        for (int j = 0; j < g_modelCount; j++) {
            if (!_wcsicmp(g_models[j].file, rel)) { listed = TRUE; break; }
            WCHAR other[MAX_PATH];
            if (ModelPathOf(j, other, MAX_PATH) && !_wcsicmp(other, full)) {
                listed = TRUE;
                break;
            }
        }
        if (listed) continue;

        WCHAR disp[64], args[512];
        FriendlyNameOf(names[i], disp, 64);
        int experts = GgufExpertCount(full);
        if (experts > 1)
            StringCchCopyW(args, 512, L"-c 32768 -ngl 99 -ncmoe 16 -fa on -ctk q8_0 -ctv q8_0");
        else
            StringCchCopyW(args, 512, L"-c 32768 -ngl 99 -fa on -ctk q8_0 -ctv q8_0");
        AddModelProfile(disp, rel, args);
    }
}

static void LoadModelProfiles(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\models.txt", g_appDir);

    g_modelCount = 0;
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    WCHAR *text = NULL;
    if (b) {
        if (len >= 3 && (unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB &&
            (unsigned char)b[2] == 0xBF)
            text = Utf8ToWide(b + 3);
        else
            text = Utf8ToWide(b);
        free(b);
    }
    if (!text) text = _wcsdup(DefaultModelsText);
    if (!text) return;

    WCHAR *p = text;
    while (p && *p) {
        WCHAR *nl = wcschr(p, L'\n');
        if (nl) *nl = 0;
        if (*p && *p != L'#' && *p != L'\r') {
            WCHAR *bar1 = wcschr(p, L'|');
            if (bar1) {
                *bar1 = 0;
                WCHAR *bar2 = wcschr(bar1 + 1, L'|');
                if (bar2) *bar2 = 0;
                AddModelProfile(p, bar1 + 1, bar2 ? bar2 + 1 : L"");
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    free(text);

    ScanModelDir();

    if (!g_modelCount) {
        WCHAR nm[] = L"默认模型";
        WCHAR fl[] = L"model\\model.gguf";
        WCHAR ar[] = L"";
        AddModelProfile(nm, fl, ar);
    }

    WCHAR resolved[MAX_PATH];
    for (int i = 0; i < g_modelCount; i++)
        g_models[i].missing = !ModelPathOf(i, resolved, MAX_PATH);

    g_modelSel = 0;
    LoadActiveModel();
    if (g_modelSel >= g_modelCount) g_modelSel = 0;
    if (g_models[g_modelSel].missing) {
        for (int i = 0; i < g_modelCount; i++)
            if (!g_models[i].missing) { g_modelSel = i; break; }
    }
}

static void PrepareModelEnv(void)
{
    WCHAR engine[MAX_PATH], vulkanDir[MAX_PATH], vulkanDll[MAX_PATH];
    StringCchPrintfW(engine, MAX_PATH, L"%ls\\engine", g_appDir);
    StringCchPrintfW(vulkanDir, MAX_PATH, L"%ls\\engine\\vulkan", g_appDir);
    StringCchPrintfW(vulkanDll, MAX_PATH, L"%ls\\engine\\vulkan\\ggml-vulkan.dll", g_appDir);

    DWORD oldLen = GetEnvironmentVariableW(L"PATH", NULL, 0);
    WCHAR *oldPath = (WCHAR *)malloc(((size_t)oldLen + 8) * sizeof(WCHAR));
    if (oldPath) GetEnvironmentVariableW(L"PATH", oldPath, oldLen + 8);

    size_t cap = (size_t)MAX_PATH * 2 + (oldPath ? wcslen(oldPath) : 0) + 16;
    WCHAR *pathVal = (WCHAR *)malloc(cap * sizeof(WCHAR));
    if (pathVal) {
        StringCchPrintfW(pathVal, cap, L"%ls;%ls;%ls", engine, vulkanDir,
                         oldPath ? oldPath : L"");
        SetEnvironmentVariableW(L"PATH", pathVal);
        free(pathVal);
    }
    SetEnvironmentVariableW(L"GGML_BACKEND_PATH", vulkanDll);
    free(oldPath);
}

/* 探不到 Vulkan 设备时给引擎传 -dev none（=不做显存 offload，用 CPU 跑）。
   这个标志只用来在界面里提醒一句「这次会很慢」。 */
static volatile BOOL g_vulkanDevMissing = FALSE;

/* --list-devices 正常时长这样：
     Available devices:
       Vulkan0: AMD Radeon(TM) 610M (16479 MiB, 15655 MiB free)
       Vulkan1: NVIDIA GeForce RTX 5070 Ti Laptop GPU (...)
   一个设备都没有时长这样：
     Available devices:
       (none)
   所以：行首那个 VulkanN 就是 -dev 要传的值，冒号后面是显卡名。
   独显（NVIDIA）优先，其次核显（Radeon/AMD），再其次列出来的第一个。 */
static BOOL VulkanPickFromList(const char *buf, DWORD total, WCHAR *out, size_t cap)
{
    char pickNv[32] = "", pickAmd[32] = "", pickAny[32] = "";
    const char *end = buf + total;

    for (const char *p = buf; p < end; ) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t take = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
        char line[200];
        if (take > sizeof(line) - 1) take = sizeof(line) - 1;
        memcpy(line, p, take);
        line[take] = 0;
        p += take;

        char *colon = strchr(line, ':');
        if (!colon) continue;
        char *t = line;
        while (t < colon && (*t == ' ' || *t == '\t')) t++;
        size_t n = (size_t)(colon - t);
        while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '\t')) n--;
        if (n < 7 || n >= sizeof(pickAny) || strncmp(t, "Vulkan", 6) != 0) continue;

        char tok[32];
        memcpy(tok, t, n);
        tok[n] = 0;
        if (!pickAny[0]) StringCchCopyA(pickAny, sizeof(pickAny), tok);
        if (strstr(colon, "NVIDIA")) { if (!pickNv[0]) StringCchCopyA(pickNv, sizeof(pickNv), tok); }
        else if (strstr(colon, "Radeon") || strstr(colon, "AMD")) {
            if (!pickAmd[0]) StringCchCopyA(pickAmd, sizeof(pickAmd), tok);
        }
    }

    const char *chosen = pickNv[0] ? pickNv : (pickAmd[0] ? pickAmd : (pickAny[0] ? pickAny : NULL));
    if (!chosen) return FALSE;
    WCHAR w[32];
    MultiByteToWideChar(CP_UTF8, 0, chosen, -1, w, 32);
    StringCchCopyW(out, cap, w);
    return TRUE;
}

static void DetectVulkanDevice(WCHAR *out, size_t cap)
{
    /* 兜底写 Vulkan0 只在「引擎根本没法问」（llama-server 不在、管道起不来、
       输出一个字都没有）时保留：那种情况维持以前的行为，别把能用的机器改坏。
       问到了、但一个设备都没列出来，就不能再报 Vulkan0 了——那个设备不存在，
       引擎会当场以 invalid device 退出，而界面只会显示「正在加载模型…」空等 90 秒。 */
    StringCchCopyW(out, cap, L"Vulkan0");
    g_vulkanDevMissing = FALSE;

    WCHAR exe[MAX_PATH], engineDir[MAX_PATH], cmd[MAX_PATH + 64];
    StringCchPrintfW(exe, MAX_PATH, L"%ls\\engine\\llama-server.exe", g_appDir);
    StringCchPrintfW(engineDir, MAX_PATH, L"%ls\\engine", g_appDir);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return;
    StringCchPrintfW(cmd, MAX_PATH + 64, L"\"%ls\" --list-devices", exe);

    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = NULL;

    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL,
                        engineDir, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return;
    }
    CloseHandle(wr);

    char buf[8192];
    DWORD total = 0, got = 0;
    while (total < sizeof(buf) - 1 &&
           ReadFile(rd, buf + total, (DWORD)(sizeof(buf) - 1 - total), &got, NULL) && got)
        total += got;
    buf[total] = 0;

    WaitForSingleObject(pi.hProcess, 8000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);

    if (!VulkanPickFromList(buf, total, out, cap) && total > 0) {
        /* 拿到过输出却一个设备都没列出来 = 这台机器现在没有可用的 Vulkan 设备。
           用 none 让引擎退到 CPU 跑，别再用不存在的 Vulkan0 让它当场退出。 */
        StringCchCopyW(out, cap, L"none");
        g_vulkanDevMissing = TRUE;
    }
}

/* 显卡识别结果缓存：llama-server --list-devices 要跑几百毫秒，
   以前每次启动本地服务都在 UI 线程上等它，切到本地模式就卡一下。
   现在程序一启动就在后台探好并缓存，切换时直接用。 */
static WCHAR g_vulkanDev[32] = L"";
static volatile BOOL g_vulkanDone = FALSE;

static DWORD WINAPI VulkanDetectThread(LPVOID param)
{
    (void)param;
    WCHAR dev[32];
    DetectVulkanDevice(dev, 32);
    StringCchCopyW(g_vulkanDev, 32, dev);
    g_vulkanDone = TRUE;
    return 0;
}

static void StartVulkanDetect(void)
{
    HANDLE th = CreateThread(NULL, 0, VulkanDetectThread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

static const WCHAR *VulkanDev(void)
{
    if (!g_vulkanDone) {
        /* 只在程序刚启动的头几百毫秒里可能撞上，就地补一次 */
        DetectVulkanDevice(g_vulkanDev, 32);
        g_vulkanDone = TRUE;
    }
    return g_vulkanDev[0] ? g_vulkanDev : L"Vulkan0";
}

/* 引擎的 stdout/stderr 接到 data\engine.log，每次启动截断重写。
   返回可继承的写句柄；失败返回 NULL（那就照旧不重定向，至少别拦着启动）。 */
static HANDLE EngineLogFileHandle(void)
{
    WCHAR dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(g_engineLog, MAX_PATH, L"%ls\\data\\engine.log", g_appDir);
    HANDLE h = CreateFileW(g_engineLog, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { g_engineLog[0] = 0; return NULL; }
    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    SetEndOfFile(h);
    SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    return h;
}

/* 模型参数里自己写了思考开关/强度（-rea / --reasoning*）时，就别再追加默认的 -rea off */
static BOOL ArgsSpecifyReasoning(const WCHAR *args)
{
    const WCHAR *p = args;
    while (p && *p) {
        while (*p == L' ' || *p == L'\t') p++;
        const WCHAR *s = p;
        while (*p && *p != L' ' && *p != L'\t') p++;
        size_t n = (size_t)(p - s);
        if ((n == 4 && _wcsnicmp(s, L"-rea", 4) == 0) ||
            (n == 11 && _wcsnicmp(s, L"--reasoning", 11) == 0) ||
            (n >= 12 && _wcsnicmp(s, L"--reasoning-", 12) == 0))
            return TRUE;
    }
    return FALSE;
}

static BOOL StartLocalServer(void)
{
    if (g_modelCount <= 0) return FALSE;

    WCHAR exe[MAX_PATH], engineDir[MAX_PATH], modelPath[MAX_PATH], cmd[4096], dev[32];
    StringCchPrintfW(exe, MAX_PATH, L"%ls\\engine\\llama-server.exe", g_appDir);
    StringCchPrintfW(engineDir, MAX_PATH, L"%ls\\engine", g_appDir);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return FALSE;
    if (!ModelPathOf(g_modelSel, modelPath, MAX_PATH)) return FALSE;

    StringCchCopyW(dev, 32, VulkanDev());
    const WCHAR *reaTail = ArgsSpecifyReasoning(g_models[g_modelSel].args) ? L"" : L" -rea off";
    StringCchPrintfW(cmd, 4096,
        L"\"%ls\" -m \"%ls\" -dev %ls %ls --host 127.0.0.1 --port %d --no-ui -a northern%ls",
        exe, modelPath, dev, g_models[g_modelSel].args, g_port, reaTail);

    /* 引擎的报错（显存不够、GGUF 坏了、-dev 不存在）以前直接丢了，
       界面只能说「90 秒没就绪」。现在落到 data\engine.log，出事时有据可查。
       只把这两个句柄交给子进程：程序里还有别的临时管道是可继承的，
       整体放开会让引擎替我们攥着那些管道不放。 */
    HANDLE logFile = EngineLogFileHandle();
    HANDLE nulIn = NULL;
    if (logFile) {
        nulIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
        if (nulIn == INVALID_HANDLE_VALUE) nulIn = NULL;
        else SetHandleInformation(nulIn, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        if (!nulIn) {
            SetHandleInformation(logFile, HANDLE_FLAG_INHERIT, 0);
            CloseHandle(logFile);
            logFile = NULL;
        }
    }

    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    HANDLE keep[2] = { NULL, NULL };
    if (logFile) {
        SIZE_T bytes = 0;
        if (InitializeProcThreadAttributeList(NULL, 1, 0, &bytes) || bytes) {
            attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytes);
        }
        keep[0] = nulIn;
        keep[1] = logFile;
        BOOL ok = attrs &&
                  InitializeProcThreadAttributeList(attrs, 1, 0, &bytes) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                            keep, sizeof(keep), NULL, NULL);
        if (!ok) {
            if (attrs) DeleteProcThreadAttributeList(attrs);
            attrs = NULL;
        }
    }

    STARTUPINFOEXW six;
    PROCESS_INFORMATION pi;
    memset(&six, 0, sizeof(six));
    memset(&pi, 0, sizeof(pi));
    six.StartupInfo.cb = attrs ? sizeof(six) : sizeof(STARTUPINFOW);
    six.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    six.StartupInfo.wShowWindow = SW_HIDE;
    if (attrs) {
        six.lpAttributeList = attrs;
        six.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        six.StartupInfo.hStdInput = nulIn;
        six.StartupInfo.hStdOutput = logFile;
        six.StartupInfo.hStdError = logFile;
    }

    BOOL spawned = CreateProcessW(exe, cmd, NULL, NULL, attrs ? TRUE : FALSE,
                                  CREATE_NO_WINDOW | (attrs ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                  NULL, engineDir, &six.StartupInfo, &pi);
    if (logFile) CloseHandle(logFile);
    if (nulIn) CloseHandle(nulIn);
    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    if (!spawned) return FALSE;

    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(job, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    g_modelProc = pi.hProcess;
    g_modelJob = job;
    g_modelOwned = TRUE;
    return TRUE;
}

static void EnsureLocalServer(void)
{
    if (LocalServerRunning()) {
        AppendLog(L"[本地] 模型服务已在运行。");
        return;
    }
    if (g_modelProc && WaitForSingleObject(g_modelProc, 0) == WAIT_TIMEOUT) {
        AppendLog(L"[本地] 模型服务正在启动中，请稍候…");
        return;
    }
    if (g_modelProc) { CloseHandle(g_modelProc); g_modelProc = NULL; }
    if (g_modelJob) { CloseHandle(g_modelJob); g_modelJob = NULL; }

    if (g_modelCount <= 0) {
        AppendLog(L"[错误] models.txt 里没有可用模型。");
        return;
    }
    if (!StartLocalServer()) {
        AppendLog(L"[错误] 启动本地模型失败：检查 engine 目录、models.txt 里的文件路径和参数。");
        return;
    }

    WCHAR line[192];
    StringCchPrintfW(line, 192, L"[本地] 正在启动模型：%ls（首次加载约 15 秒）…",
                     g_models[g_modelSel].name);
    AppendLog(line);
    if (g_vulkanDevMissing) {
        /* 探不到 Vulkan 设备，这次是 CPU 在跑：慢一个数量级，得让人知道 */
        ChatAppendSystem(L"没探到可用的显卡计算设备（Vulkan），这次只能用 CPU 跑，会慢很多；更新或重装显卡驱动后重启本程序就能用显存。");
        AppendLog(L"[本地] 没探到 Vulkan 设备，已用 -dev none（CPU）启动。");
    }
    /* 观察线程接手这个进程句柄副本；线程没起来就得自己关掉，别攒着 */
    HANDLE dup = EngineProcHandleForWatcher();
    HANDLE th = CreateThread(NULL, 0, ModelWaitThread, dup, 0, NULL);
    if (th) CloseHandle(th);
    else if (dup) CloseHandle(dup);
}

static void StopLocalServerEx(BOOL waitExit)
{
    /* 先把「这是我们自己的服务」这个前提摘掉再动手：就绪观察线程每秒都在看进程有没有退，
       它要是赶在我们 terminate 之后、这里改标志之前醒来，就会把「我们自己停的」误报成
       「模型刚启动就退出了」。顺序不能反。 */
    BOOL owned = g_modelOwned;
    g_modelOwned = FALSE;
    if (owned) {
        if (g_modelJob) TerminateJobObject(g_modelJob, 1);
        else if (g_modelProc) TerminateProcess(g_modelProc, 1);
        AppendLog(L"[本地] 已停止模型服务。");
    }
    if (g_modelProc) {
        /* 只有马上要重启服务时才等进程真退出（端口要释放），
           单纯切到云端不用等，切换才能立刻返回。 */
        if (waitExit) WaitForSingleObject(g_modelProc, 800);
        CloseHandle(g_modelProc);
        g_modelProc = NULL;
    }
    if (g_modelJob) { CloseHandle(g_modelJob); g_modelJob = NULL; }
    InvalidateLocalProbe();
}

static void StopLocalServer(void)
{
    StopLocalServerEx(TRUE);
}

/* 停旧服务这件事本身就不便宜：实测 TerminateProcess 调用要 ~106ms、
   TerminateJobObject ~161ms（目标线程越多越久），真 llama-server 还带着 Vulkan
   显存要回收，等它退出又要几百毫秒。这两步留在 UI 线程里整个窗口就会冻住，
   所以连「终止」带「等退出」一起交给后台线程，做完再发 WM_APP_MODEL_START。 */
static volatile LONG g_modelSwitching = 0;

typedef struct {
    HANDLE job;
    HANDLE proc;
    BOOL restart;      /* 停完之后要不要把新模型拉起来 */
} StopJob;

static DWORD WINAPI ModelSwitchThread(void *arg)
{
    StopJob *sj = (StopJob *)arg;
    if (sj->job) TerminateJobObject(sj->job, 1);
    else if (sj->proc) TerminateProcess(sj->proc, 1);
    if (sj->proc) WaitForSingleObject(sj->proc, 6000);
    AppendLog(L"[本地] 已停止模型服务。");
    if (sj->proc) CloseHandle(sj->proc);
    if (sj->job) CloseHandle(sj->job);
    BOOL restart = sj->restart;
    free(sj);
    InterlockedExchange(&g_modelSwitching, 0);
    if (restart && g_chatWnd && IsWindow(g_chatWnd))
        PostMessageW(g_chatWnd, WM_APP_MODEL_START, 0, 0);
    return 0;
}

/* 句柄所有权移交给后台线程；UI 线程这里只做指针置空，一个等待都不做 */
static void StopLocalServerBackground(BOOL restart)
{
    HANDLE proc = g_modelProc, job = g_modelJob;
    g_modelProc = NULL;
    g_modelJob = NULL;
    BOOL owned = g_modelOwned;
    g_modelOwned = FALSE;
    InvalidateLocalProbe();

    if (!proc && !job) {
        if (restart && g_chatWnd && IsWindow(g_chatWnd))
            PostMessageW(g_chatWnd, WM_APP_MODEL_START, 0, 0);
        return;
    }
    StopJob *sj = (StopJob *)malloc(sizeof(StopJob));
    if (!sj) {
        if (owned && job) TerminateJobObject(job, 1);
        else if (owned && proc) TerminateProcess(proc, 1);
        if (proc) CloseHandle(proc);
        if (job) CloseHandle(job);
        if (restart && g_chatWnd && IsWindow(g_chatWnd))
            PostMessageW(g_chatWnd, WM_APP_MODEL_START, 0, 0);
        return;
    }
    sj->job = job;
    sj->proc = proc;
    sj->restart = restart;
    InterlockedExchange(&g_modelSwitching, 1);
    HANDLE th = CreateThread(NULL, 0, ModelSwitchThread, sj, 0, NULL);
    if (th) {
        CloseHandle(th);
        return;
    }
    /* 开线程失败就退回同步停，至少别把端口占着不管 */
    if (job) TerminateJobObject(job, 1);
    else if (proc) TerminateProcess(proc, 1);
    if (proc) WaitForSingleObject(proc, 800);
    if (proc) CloseHandle(proc);
    if (job) CloseHandle(job);
    free(sj);
    InterlockedExchange(&g_modelSwitching, 0);
    if (restart && g_chatWnd && IsWindow(g_chatWnd))
        PostMessageW(g_chatWnd, WM_APP_MODEL_START, 0, 0);
}

static void StopLocalServerAsync(void)
{
    StopLocalServerBackground(TRUE);
}


/* ---------------- 本地聊天 ---------------- */

static RECT g_chatTransRect, g_chatInputRect;
static RECT g_chatSideRect;

static const WCHAR *ChatSystemPrompt(void)
{
    return L"你是一个中文 AI 助手。回答自然、清楚、直接，先把问题答到位。"
           L"除非用户明确要求简短（比如「一句话」「简短点」），否则默认写充实一点："
           L"先给结论，再把关键理由、做法或原理展开讲清楚，能举例就举例，让用户读完有收获，"
           L"不要一两句话就收尾；但也不灌水，不重复，不堆无关内容。"
           L"如果确实有自然的下一步，可以在回答最后用一行「【可选】」标注，"
           L"然后另起 2–3 行短选项，每行以「- 」开头，每条不超过 15 个字、用用户的口吻、具体可执行；"
           L"没有自然的下一步就直接收尾，不要硬凑选项，也不要在正文里用 1. 2. 3. 罗列下一步。"
           L"不要用开放式反问结尾，不要催用户，也不要替用户做决定。";
}

static void ChatFreeMsgs(void)
{
    for (int i = 0; i < g_chatMsgCount; i++) {
        free(g_chatMsgs[i].role);
        free(g_chatMsgs[i].content);
    }
    g_chatMsgCount = 0;
}

static void ChatAddMsg(const WCHAR *role, const WCHAR *content)
{
    if (!content || !content[0]) return;
    if (g_chatMsgCount >= 63) {
        free(g_chatMsgs[0].role);
        free(g_chatMsgs[0].content);
        memmove(&g_chatMsgs[0], &g_chatMsgs[1], sizeof(ChatMsg) * (g_chatMsgCount - 1));
        g_chatMsgCount--;
    }
    g_chatMsgs[g_chatMsgCount].role = _wcsdup(role);
    g_chatMsgs[g_chatMsgCount].content = _wcsdup(content);
    g_chatMsgCount++;
}

static void ChatAppend(const WCHAR *prefix, const WCHAR *text, COLORREF color)
{
#ifndef NORTHERN_WEB_UI
    if (!g_chatTranscript || !IsWindow(g_chatTranscript)) return;
#endif
    if (!text) return;
#ifdef NORTHERN_WEB_UI
    ChatAppendRun(prefix, (int)wcslen(prefix), color, FALSE, FALSE, FALSE, 11);
    ChatAppendRun(text, (int)wcslen(text), color, FALSE, FALSE, FALSE, 11);
    ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
    return;
#endif
    size_t n = wcslen(prefix) + wcslen(text) + 8;
    WCHAR *line = (WCHAR *)malloc(n * sizeof(WCHAR));
    if (!line) return;
    StringCchPrintfW(line, n, L"%ls%ls\r\n", prefix, text);

    SendMessageW(g_chatTranscript, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
    CHARFORMATW cf;
    memset(&cf, 0, sizeof(cf));
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_COLOR;
    cf.crTextColor = color;
    SendMessageW(g_chatTranscript, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    SendMessageW(g_chatTranscript, EM_REPLACESEL, FALSE, (LPARAM)line);
    if (g_scrollToEnd) SendMessageW(g_chatTranscript, EM_SCROLLCARET, 0, 0);
    free(line);
}

static void ChatAppendUser(const WCHAR *text)
{
#ifndef NORTHERN_WEB_UI
    if (!g_chatTranscript) return;
#endif
    ChatAppendRun(L"你：", 2, COL_ACCENT, TRUE, FALSE, FALSE, 11);
    if (text && text[0])
        ChatAppendRun(text, (int)wcslen(text), COL_TEXT, FALSE, FALSE, FALSE, 11);
    ChatAppendRun(L"\r\n", 2, COL_TEXT, FALSE, FALSE, FALSE, 11);
    if (g_scrollToEnd) SendMessageW(g_chatTranscript, EM_SCROLLCARET, 0, 0);
}

static void ChatAppendRun(const WCHAR *s, int len, COLORREF color, BOOL bold,
                          BOOL italic, BOOL code, int pt)
{
#ifdef NORTHERN_WEB_UI
    /* WebView2 界面：文字段直接转给网页，浏览器负责排版 */
    if (len > 0) WebUiAppendRun(s, len, color, bold, italic, code, pt);
    return;
#endif
    if (len <= 0 || !g_chatTranscript) return;
    WCHAR *tmp = (WCHAR *)malloc(((size_t)len + 1) * sizeof(WCHAR));
    if (!tmp) return;
    wmemcpy(tmp, s, (size_t)len);
    tmp[len] = 0;

    SendMessageW(g_chatTranscript, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
    CHARFORMATW cf;
    memset(&cf, 0, sizeof(cf));
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_COLOR | CFM_BOLD | CFM_ITALIC | CFM_FACE | CFM_SIZE;
    cf.crTextColor = color;
    cf.dwEffects = (bold ? CFE_BOLD : 0) | (italic ? CFE_ITALIC : 0);
    cf.yHeight = pt * 20;
    StringCchCopyW(cf.szFaceName, LF_FACESIZE, code ? L"Consolas" : L"Microsoft YaHei UI");
    SendMessageW(g_chatTranscript, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    SendMessageW(g_chatTranscript, EM_REPLACESEL, FALSE, (LPARAM)tmp);
    free(tmp);
}

/* 正文控件的真实字符下标（和 EM_SETSEL 同一套坐标）。
   WM_GETTEXTLENGTH 会把一行结尾的 \r\n 数成 2 个字符，而内部只占 1 个，
   拿它当 EM_SETSEL 的起点会往后错位——流式重排时就会留下几截重复的字。 */
static int TransEndIndex(void)
{
    if (!g_chatTranscript || !IsWindow(g_chatTranscript)) return 0;
    SendMessageW(g_chatTranscript, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
    CHARRANGE cr = { 0, 0 };
    SendMessageW(g_chatTranscript, EM_EXGETSEL, 0, (LPARAM)&cr);
    return cr.cpMin > 0 ? cr.cpMin : 0;
}

static void MapLatex(const WCHAR *in, WCHAR *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; in[i] && n + 2 < cap; ) {
        if (in[i] == L'\\') {
            size_t j = i + 1;
            while ((in[j] >= L'a' && in[j] <= L'z') ||
                   (in[j] >= L'A' && in[j] <= L'Z')) j++;
            size_t len = j - (i + 1);
            const WCHAR *rep = NULL;
            struct { const WCHAR *cmd; const WCHAR *rep; } map[] = {
                { L"alpha", L"α" }, { L"beta", L"β" }, { L"gamma", L"γ" },
                { L"delta", L"δ" }, { L"Delta", L"Δ" }, { L"epsilon", L"ε" },
                { L"theta", L"θ" }, { L"lambda", L"λ" }, { L"mu", L"μ" },
                { L"pi", L"π" }, { L"rho", L"ρ" }, { L"sigma", L"σ" },
                { L"tau", L"τ" }, { L"phi", L"φ" }, { L"omega", L"ω" },
                { L"rightarrow", L"→" }, { L"to", L"→" },
                { L"leftarrow", L"←" }, { L"times", L"×" },
                { L"cdot", L"·" }, { L"le", L"≤" }, { L"leq", L"≤" },
                { L"ge", L"≥" }, { L"geq", L"≥" }, { L"approx", L"≈" },
                { L"pm", L"±" }, { L"infty", L"∞" }, { L"degree", L"°" },
                { L"text", L"" }
            };
            for (int k = 0; k < (int)(sizeof(map) / sizeof(map[0])); k++) {
                if (wcslen(map[k].cmd) == len && !wcsncmp(in + i + 1, map[k].cmd, len)) {
                    rep = map[k].rep;
                    break;
                }
            }
            if (rep) {
                while (*rep && n + 1 < cap) out[n++] = *rep++;
            } else if (len == 0 && in[j]) {
                out[n++] = in[j++];
            }
            i = j;
            continue;
        }
        if (in[i] == L'^' || in[i] == L'_') {
            WCHAR mode = in[i++];
            if (in[i] == L'{') i++;
            while (in[i] && in[i] != L'}') {
                WCHAR c = in[i];
                WCHAR r = 0;
                if (mode == L'^') {
                    if (c == L'-') r = L'⁻';
                    else if (c >= L'0' && c <= L'9') r = L"⁰¹²³⁴⁵⁶⁷⁸⁹"[c - L'0'];
                } else {
                    if (c >= L'0' && c <= L'9') r = L"₀₁₂₃₄₅₆₇₈₉"[c - L'0'];
                }
                if (r) out[n++] = r;
                else if (c != L'{' && c != L'}') out[n++] = c;
                i++;
                if (n + 2 >= cap) break;
            }
            if (in[i] == L'}') i++;
            continue;
        }
        if (in[i] == L'{' || in[i] == L'}') { i++; continue; }
        out[n++] = in[i++];
    }
    out[n] = 0;
}

static void ChatAppendInline(const WCHAR *s, COLORREF color, int pt,
                             BOOL bold0, BOOL italic0)
{
    if (!s) return;
    size_t cap = wcslen(s) + 1;
    WCHAR *buf = (WCHAR *)malloc(cap * sizeof(WCHAR));
    if (!buf) return;
    size_t n = 0;
    BOOL bold = bold0, italic = italic0, code = FALSE;

#define FLUSH_INLINE() do { \
        if (n) { ChatAppendRun(buf, (int)n, color, bold, italic, code, pt); n = 0; } \
    } while (0)

    for (size_t i = 0; s[i]; i++) {
        WCHAR c = s[i];
        if (c == L'`') {
            FLUSH_INLINE();
            code = !code;
            continue;
        }
        if (c == L'*' && s[i + 1] == L'*') {
            FLUSH_INLINE();
            bold = !bold;
            i++;
            continue;
        }
        if (c == L'*') {
            FLUSH_INLINE();
            italic = !italic;
            continue;
        }
#ifndef NORTHERN_WEB_UI
        /* GDI 版没有公式排版，把 $…$ 粗略转成 Unicode；网页版原样交给 KaTeX */
        if (c == L'$') {
            const WCHAR *e = wcschr(s + i + 1, L'$');
            if (e && e > s + i + 1) {
                WCHAR math[256], conv[512];
                size_t ml = (size_t)(e - (s + i + 1));
                if (ml > 255) ml = 255;
                wmemcpy(math, s + i + 1, ml);
                math[ml] = 0;
                MapLatex(math, conv, 512);
                FLUSH_INLINE();
                ChatAppendRun(conv, (int)wcslen(conv), color, bold, italic, FALSE, pt);
                i = (size_t)(e - s);
                continue;
            }
        }
#endif
        if (c == L'[' && s[i + 1] == L' ' && s[i + 2] == L']') {
            FLUSH_INLINE();
            ChatAppendRun(L"☐", 1, color, bold, italic, FALSE, pt);
            i += 2;
            continue;
        }
        if (c == L'[' && (s[i + 1] == L'x' || s[i + 1] == L'X') && s[i + 2] == L']') {
            FLUSH_INLINE();
            ChatAppendRun(L"☑", 1, color, bold, italic, FALSE, pt);
            i += 2;
            continue;
        }
        if (c == L'[') {
            const WCHAR *close = wcschr(s + i + 1, L']');
            if (close && close[1] == L'(') {
                const WCHAR *endp = wcschr(close + 2, L')');
                if (endp) {
                    FLUSH_INLINE();
                    ChatAppendRun(s + i + 1, (int)(close - (s + i + 1)),
                                  color, bold, italic, code, pt);
                    ChatAppendRun(L" (", 2, COL_MUTED, FALSE, FALSE, FALSE, pt);
                    ChatAppendRun(close + 2, (int)(endp - (close + 2)),
                                  COL_MUTED, FALSE, FALSE, TRUE, pt - 1);
                    ChatAppendRun(L")", 1, COL_MUTED, FALSE, FALSE, FALSE, pt);
                    i = (size_t)(endp - s);
                    continue;
                }
            }
        }
        buf[n++] = c;
    }
    FLUSH_INLINE();
#undef FLUSH_INLINE
    free(buf);
}

static BOOL IsRuleLine(const WCHAR *s, size_t len)
{
    if (len < 3) return FALSE;
    WCHAR c = s[0];
    if (c != L'-' && c != L'*' && c != L'_') return FALSE;
    for (size_t i = 0; i < len; i++) {
        if (s[i] != c && s[i] != L' ') return FALSE;
    }
    return TRUE;
}

static void ChatAppendMarkdown(const WCHAR *prefix, const WCHAR *text, COLORREF color)
{
#ifndef NORTHERN_WEB_UI
    if (!g_chatTranscript) return;
#endif
    if (!text) return;

    /* 「AI：」和「你：」用同一套强调样式，读的时候好分辨谁在说话 */
    ChatAppendRun(prefix, (int)wcslen(prefix), COL_ACCENT, TRUE, FALSE, FALSE, 11);

    const WCHAR *p = text;
    BOOL inCode = FALSE;
    while (p && *p) {
        const WCHAR *nl = wcschr(p, L'\n');
        size_t len = nl ? (size_t)(nl - p) : wcslen(p);
        if (len && p[len - 1] == L'\r') len--;

        WCHAR *line = (WCHAR *)malloc((len + 1) * sizeof(WCHAR));
        if (!line) break;
        wmemcpy(line, p, len);
        line[len] = 0;
        while (len && (line[len - 1] == L' ' || line[len - 1] == L'\t'))
            line[--len] = 0;

        if (len >= 3 && line[0] == L'`' && line[1] == L'`' && line[2] == L'`') {
#ifdef NORTHERN_WEB_UI
            WebUiCodeFence(!inCode, line + 3);
#endif
            inCode = !inCode;
            free(line);
            p = nl ? nl + 1 : NULL;
            continue;
        }

        if (inCode) {
            ChatAppendRun(line, (int)len, RGB(22, 101, 52), FALSE, FALSE, TRUE, 10);
            ChatAppendRun(L"\r\n", 2, RGB(22, 101, 52), FALSE, FALSE, TRUE, 10);
            free(line);
            p = nl ? nl + 1 : NULL;
            continue;
        }

        if (len == 0) { /* 空行直接跳过，别渲染成整段空白 */
            free(line);
            p = nl ? nl + 1 : NULL;
            continue;
        }

        int lead = 0;
        while (line[lead] == L' ') lead++;
        int h = 0;
        while (h < 6 && line[lead + h] == L'#') h++;
        if (h > 0 && line[lead + h] == L' ') {
            const WCHAR *t = line + lead + h;
            while (*t == L' ') t++;
            int pt = 11;
            if (h == 1) pt = 16;
            else if (h == 2) pt = 14;
            else if (h == 3) pt = 12;
            ChatAppendInline(t, color, pt, TRUE, FALSE);
            ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, pt);
        } else if (IsRuleLine(line, len)) {
            ChatAppendRun(L"────────────────────", 20, COL_MUTED, FALSE, FALSE, FALSE, 10);
            ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
        } else if ((line[lead] == L'*' || line[lead] == L'-') &&
                   line[lead + 1] == L' ') {
            if (lead) ChatAppendRun(line, lead, color, FALSE, FALSE, FALSE, 11);
            ChatAppendRun(L"• ", 2, COL_MUTED, FALSE, FALSE, FALSE, 11);
            ChatAppendInline(line + lead + 2, color, 11, FALSE, FALSE);
            ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
        } else if (line[lead] == L'>' && line[lead + 1] == L' ') {
            ChatAppendInline(line + lead + 2, COL_MUTED, 11, FALSE, TRUE);
            ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
        } else {
            ChatAppendInline(line, color, 11, FALSE, FALSE);
            ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
        }

        free(line);
        p = nl ? nl + 1 : NULL;
    }

    ChatAppendRun(L"\r\n", 2, color, FALSE, FALSE, FALSE, 11);
    if (g_scrollToEnd) SendMessageW(g_chatTranscript, EM_SCROLLCARET, 0, 0);
}

/* 流式正文边收边上格式：** 和 * 直接吃掉，别把星号贴到界面上。
   收完还有一次整段 markdown 重排（标题／列表／代码块以那次为准），
   这里只管「不让人看见星号、粗体先粗起来」。跨分片的那个 * 先攥在手里。 */
static BOOL g_stBold, g_stItalic;
static int g_stStar;

static void ChatStreamAppend(const WCHAR *w)
{
#ifndef NORTHERN_WEB_UI
    if (!g_chatTranscript) return;
#endif
    if (!w) return;
    WCHAR buf[512];
    int n = 0;
#define ST_FLUSH() do { if (n) { \
        ChatAppendRun(buf, n, COL_TEXT, g_stBold, g_stItalic, FALSE, 11); n = 0; } } while (0)
    for (const WCHAR *p = w; *p; p++) {
        if (*p == L'*') {
            if (g_stStar) {                    /* ** → 粗体开关 */
                ST_FLUSH();
                g_stBold = !g_stBold;
                g_stStar = 0;
            } else {
                g_stStar = 1;                  /* 先攥着，看下一个字符是不是 * */
            }
            continue;
        }
        if (g_stStar) {                        /* 单个 * → 斜体开关 */
            ST_FLUSH();
            g_stItalic = !g_stItalic;
            g_stStar = 0;
        }
        buf[n++] = *p;
        if (n >= (int)(sizeof(buf) / sizeof(buf[0])) - 1) ST_FLUSH();
    }
    ST_FLUSH();
#undef ST_FLUSH
}

static void DrawChatListItem(const DRAWITEMSTRUCT *dis)
{
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    FillRect(hdc, &rc, g_brushSide);          /* 侧栏底色 243，不是主区的白 */
    if (dis->itemID == (UINT)-1) return;

    /* 高亮「当前打开的那轮对话」（跟 LM Studio 一样是当前会话，不是鼠标焦点行） */
    BOOL sel = (dis->itemID < (UINT)g_sessionCount && g_chatSession[0] &&
                !wcscmp(g_sessions[dis->itemID].id, g_chatSession));
    if (sel) {
        /* LM Studio：选中的会话是蓝底白字 */
        RECT r = rc;
        InflateRect(&r, -S(3), -S(2));
        DrawRoundRect(hdc, &r, S(8), COL_ACCENT, COL_ACCENT);
    } else if (dis->itemID == (UINT)g_listHover) {
        RECT r = rc;
        InflateRect(&r, -S(3), -S(2));
        DrawRoundRect(hdc, &r, S(8), RGB(232, 232, 232), RGB(232, 232, 232));
    }

    wchar_t text[256];
    text[0] = 0;
    SendMessageW(dis->hwndItem, LB_GETTEXT, dis->itemID, (LPARAM)text);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, sel ? RGB(255, 255, 255) : COL_TEXT);
    HFONT f = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    HGDIOBJ old = f ? SelectObject(hdc, f) : NULL;
    RECT tr = rc;
    tr.left += S(12);
    tr.right -= S(8);
    DrawTextW(hdc, text, -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (old) SelectObject(hdc, old);
}

static LRESULT CALLBACK ChatPlaceholderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                            UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    (void)ref;
    if (msg == WM_LBUTTONDOWN && g_chatInput) {
        SetFocus(g_chatInput);
        return 0;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

static LRESULT CALLBACK ChatListProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    (void)ref;
    if (msg == WM_MOUSEMOVE) {
        LRESULT r = SendMessageW(h, LB_ITEMFROMPOINT, 0, (LPARAM)lp);
        int item = HIWORD(r) ? -1 : (int)LOWORD(r);
        if (item != g_listHover) {
            g_listHover = item;
            InvalidateRect(h, NULL, TRUE);
        }
        TRACKMOUSEEVENT tme;
        memset(&tme, 0, sizeof(tme));
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = h;
        TrackMouseEvent(&tme);
    } else if (msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU) {
        POINT pt;
        pt.x = (int)(short)LOWORD(lp);
        pt.y = (int)(short)HIWORD(lp);
        if (msg == WM_RBUTTONUP)
            ClientToScreen(h, &pt);
        ChatListContextMenu(h, pt);
        return 0;
    } else if (msg == WM_MOUSELEAVE) {
        if (g_listHover != -1) {
            g_listHover = -1;
            InvalidateRect(h, NULL, TRUE);
        }
    } else if (msg == WM_PAINT) {
        LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (g_sessionCount == 0 && g_fontSub) {
            HDC dc = GetDC(h);
            RECT cr;
            GetClientRect(h, &cr);
            cr.top += S(18);
            InflateRect(&cr, -S(8), 0);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, COL_MUTED);
            HGDIOBJ old = SelectObject(dc, g_fontSub);
            DrawTextW(dc, L"还没有历史对话\n发一条消息就会出现在这里", -1, &cr,
                      DT_CENTER | DT_TOP | DT_WORDBREAK);
            SelectObject(dc, old);
            ReleaseDC(h, dc);
        }
        return r;
    } else if (msg == WM_NCDESTROY) {
        g_listHover = -1;
        RemoveWindowSubclass(h, ChatListProc, 1);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

/* 接口/密钥这类单行设置框：回车等于点「保存」，不用再把鼠标挪过去 */
static LRESULT CALLBACK PanelFieldProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                       UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    if (msg == WM_KEYDOWN && wp == VK_RETURN) {
        if (g_chatWnd && IsWindow(g_chatWnd))
            SendMessageW(g_chatWnd, WM_COMMAND,
                         MAKEWPARAM((WORD)(UINT_PTR)ref, BN_CLICKED), (LPARAM)h);
        return 0;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

/* 字体行高，用于把单行输入框的文字垂直居中 */
static int FontTextHeight(HFONT font)
{    HDC dc = GetDC(NULL);
    int h = 16;
    if (dc) {
        HGDIOBJ old = font ? SelectObject(dc, font) : NULL;
        TEXTMETRICW tm;
        if (GetTextMetricsW(dc, &tm)) h = tm.tmHeight;
        if (old) SelectObject(dc, old);
        ReleaseDC(NULL, dc);
    }
    return h;
}

/* 单行输入框默认把文字贴在顶端：这里不用非客户区技巧（会留下没重绘的白条），
 * 而是把控件本身做成一行文字高，由布局把它摆在 chip 中间。 */

static BOOL ChatNearBottom(void)
{
    if (!g_chatTranscript) return TRUE;
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_ALL;
    if (!GetScrollInfo(g_chatTranscript, SB_VERT, &si)) return TRUE;
    if (si.nMax <= (int)si.nPage) return TRUE;
    return si.nPos + (int)si.nPage >= si.nMax - 2;
}

static void ChatAppendAI(const WCHAR *text) { ChatAppendMarkdown(L"AI：", text, COL_TEXT); }
static void ChatAppendSystem(const WCHAR *text) { ChatAppend(L"· ", text, COL_MUTED); }

/* 生成统计写在标题旁，不进正文、不进存档 */
static void ChatShowStat(const WCHAR *text)
{
    if (!text || !g_streamT0) {
#ifdef NORTHERN_WEB_UI
        WebUiSetStat(L"");
#endif
        if (g_chatInfo) SetWindowTextW(g_chatInfo, L"");
        return;
    }
    DWORD now = GetTickCount();
    int secs = (int)((now - g_streamT0) / 1000);
    int chars = (int)wcslen(text);
    WCHAR s[96];
    if (g_streamTFirst) {
        int firstMs = (int)(g_streamTFirst - g_streamT0);
        StringCchPrintfW(s, 96, L"首字 %d.%d 秒 · 共 %d 秒 · %d 字",
                         firstMs / 1000, (firstMs / 100) % 10, secs, chars);
    } else {
        StringCchPrintfW(s, 96, L"共 %d 秒 · %d 字", secs, chars);
    }
#ifdef NORTHERN_WEB_UI
    WebUiSetStat(s);
#else
    if (g_chatInfo) SetWindowTextW(g_chatInfo, s);
#endif
}

static BOOL g_chatInputFocused = FALSE;
static int g_hoverBtn = 0;
static HWND g_hoverHwnd = NULL;

static void ChatUpdateSendState(void)
{
    if (g_chatSend && g_chatInput)
        EnableWindow(g_chatSend, GetWindowTextLengthW(g_chatInput) > 0);
}

static void ChatUpdatePlaceholder(void)
{
    if (!g_chatPlaceholder || !g_chatInput) return;
    BOOL show = !g_chatInputFocused && GetWindowTextLengthW(g_chatInput) == 0;
    BOOL cur = (GetWindowLongW(g_chatPlaceholder, GWL_STYLE) & WS_VISIBLE) != 0;
    if (show == cur) return;
    ShowWindow(g_chatPlaceholder, show ? SW_SHOWNOACTIVATE : SW_HIDE);
    /* 只在刚显示时提一次层，让占位文字压在输入框上面。
       以前每轮布局都提一次，输入框那一块就被反复擦掉重画，动画里很显眼。 */
    if (show)
        SetWindowPos(g_chatPlaceholder, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

/* 程序改输入框的文字不会触发 EN_CHANGE（SetWindowText 不发通知），
   发完消息、切会话、删会话之后得手动补一次刷新，
   否则输入卡会停在几行高，底下空着一块没用的地方 */
static void ChatClearInput(void)
{
#ifdef NORTHERN_WEB_UI
    WebUiClearInput();  /* 输入框在网页里，让 JS 清；C 只在真正收下这条消息后调这里 */
    return;
#endif
    if (g_chatInput) SetWindowTextW(g_chatInput, L"");
    ChatUpdatePlaceholder();
    ChatUpdateSendState();
    if (g_chatWnd && IsWindow(g_chatWnd)) ChatSyncComposerHeight(g_chatWnd);
}

static void ChatSyncModelCombo(void)
{
    if (g_chatModel)
        SendMessageW(g_chatModel, CB_SETCURSEL, g_cloudMode ? 0 : g_modelSel, 0);
}

static void UpdateModelLabels(void)
{
    if (g_modelCount <= 0 && !g_cloudMode) return;
    const WCHAR *name = g_modelCount > 0 ? g_models[g_modelSel].name : L"";

    if (g_chatTitle)
        SetWindowTextW(g_chatTitle, L"Northern");
    if (g_lblModel1) {
        WCHAR t[192];
        if (g_cloudMode)
            StringCchPrintfW(t, 192, L"当前模型：%ls（云端）",
                             g_cloudModel[0] ? g_cloudModel : L"未配置");
        else
            StringCchPrintfW(t, 192, L"当前模型：%ls", name);
        SetWindowTextW(g_lblModel1, t);
    }
    if (g_sub) {
        WCHAR t[192];
        if (g_cloudMode)
            StringCchPrintfW(t, 192, L"云端 %ls · API Key",
                             g_cloudModel[0] ? g_cloudModel : L"未配置");
        else
            StringCchPrintfW(t, 192, L"本地 %ls · 本机运行", name);
        SetWindowTextW(g_sub, t);
    }
    if (g_lblSection)
        SetWindowTextW(g_lblSection, g_cloudMode ? L"云端接口" : L"本地模型");
    if (g_lblModel2) {
        WCHAR t[384];
        if (g_cloudMode) {
            WCHAR host[256], path[512];
            int port = 0;
            BOOL tls = FALSE;
            if (ParseEndpoint(g_cloudUrl, host, 256, &port, &tls, path, 512)) {
                if ((tls && port == 443) || (!tls && port == 80))
                    StringCchPrintfW(t, 384, L"接口 %ls · 点「打开对话」开始", host);
                else
                    StringCchPrintfW(t, 384, L"接口 %ls:%d · 点「打开对话」开始", host, port);
            } else {
                StringCchPrintfW(t, 384, L"接口未配置 · 点「打开对话」后在聊天窗里设置");
            }
        } else {
            StringCchPrintfW(t, 384,
                L"接口 127.0.0.1:%d · 点「打开对话」开始，模型会自动加载", g_port);
        }
        SetWindowTextW(g_lblModel2, t);
    }
}

static void ChatInitModelCombo(void)
{
    if (!g_chatModel) return;
    SendMessageW(g_chatModel, CB_RESETCONTENT, 0, 0);
    if (g_cloudMode) {
        if (g_cloudModelCount > 0) {
            for (int i = 0; i < g_cloudModelCount; i++)
                SendMessageW(g_chatModel, CB_ADDSTRING, 0, (LPARAM)g_cloudModels[i]);
            int sel = 0;
            for (int i = 0; i < g_cloudModelCount; i++)
                if (!_wcsicmp(g_cloudModels[i], g_cloudModel)) { sel = i; break; }
            if (!g_cloudModel[0])
                StringCchCopyW(g_cloudModel, 128, g_cloudModels[sel]);
            SendMessageW(g_chatModel, CB_SETCURSEL, sel, 0);
        } else {
            SendMessageW(g_chatModel, CB_ADDSTRING, 0,
                         (LPARAM)(g_cloudModel[0] ? g_cloudModel : L"未配置云端"));
            SendMessageW(g_chatModel, CB_SETCURSEL, 0, 0);
        }
        return;
    }
    for (int i = 0; i < g_modelCount; i++) {
        WCHAR label[128];
        if (g_models[i].missing)
            StringCchPrintfW(label, 128, L"%ls（缺文件）", g_models[i].name);
        else
            StringCchCopyW(label, 128, g_models[i].name);
        SendMessageW(g_chatModel, CB_ADDSTRING, 0, (LPARAM)label);
    }
    if (g_modelCount == 0)
        SendMessageW(g_chatModel, CB_ADDSTRING, 0, (LPARAM)L"（没有本地模型）");
    ChatSyncModelCombo();
}

static void ChatSwitchModel(int idx)
{
#ifdef NORTHERN_TEST_HOOKS
    TestStage("switch:enter");
#endif
    if (g_cloudMode) {
        WCHAR picked[128];
        picked[0] = 0;
        SendMessageW(g_chatModel, CB_GETLBTEXT, (WPARAM)idx, (LPARAM)picked);
        if (picked[0]) {
            StringCchCopyW(g_cloudModel, 128, picked);
            SaveCloudConfig();
            UpdateModelLabels();
        }
        ChatSyncModelCombo();
        return;
    }
    if (idx < 0 || idx >= g_modelCount || idx == g_modelSel) return;
    if (g_chatBusy) {
        ChatSyncModelCombo();
        ChatAppendSystem(L"正在生成回复，等这次完成后再切换模型。");
        return;
    }
    if (g_models[idx].missing) {
        ChatSyncModelCombo();
        ChatAppendSystem(L"这个模型文件不在 model 目录里，先放好 GGUF 再切。");
        return;
    }
    if (g_modelSwitching) {
        ChatSyncModelCombo();
        ChatAppendSystem(L"上一个模型还在退出，等它释放端口后再切。");
        return;
    }
    /* 先问是不是自己起的：是自己起的话就不用探活（探活命中缓存也要几十毫秒，
       放在这步就变成切换时的一次可见卡顿）。只有不是自己起的才需要去确认端口上是谁。 */
    if (!g_modelOwned && LocalServerRunning()) {
        ChatSyncModelCombo();
        WCHAR busy[160];
        StringCchPrintfW(busy, 160,
            L"%d 上已有别的模型服务（不是本程序启动的），先关掉它再切换。", g_port);
        ChatAppendSystem(busy);
        return;
    }

    g_modelSel = idx;
    SaveActiveModel();
#ifdef NORTHERN_WEB_UI
    WebUiPushModels();
#endif
#ifdef NORTHERN_TEST_HOOKS
    TestStage("saveActive");
#endif
    UpdateModelLabels();
#ifdef NORTHERN_TEST_HOOKS
    TestStage("labels");
#endif

    WCHAR note[192];
    StringCchPrintfW(note, 192, L"已切换模型：%ls，正在后台重新加载（约 15 秒）。",
                     g_models[idx].name);
    ChatAppendSystem(note);
#ifdef NORTHERN_TEST_HOOKS
    TestStage("appendNote");
#endif
    AppendLog(note);
    if (g_chatInfo) SetWindowTextW(g_chatInfo, L"正在加载模型…");
    g_chatWaitActive = FALSE;
#ifdef NORTHERN_TEST_HOOKS
    TestStage("infoText");
#endif
    /* 停旧服务＋等它退出全在后台做，端口空出来后再由后台线程发消息回来拉起新的，
       这期间界面照常重绘，不会整窗冻住 */
#ifdef NORTHERN_SWITCH_SYNC
    /* 只用于 A/B 实测的旧写法：UI 线程里等旧进程退出，等期间整窗没法重绘 */
    (void)StopLocalServerAsync;
    StopLocalServerEx(TRUE);
    PostMessageW(g_chatWnd, WM_APP_MODEL_START, 0, 0);
#else
    StopLocalServerAsync();
#endif
#ifdef NORTHERN_TEST_HOOKS
    TestStage("stopSpawned");
#endif
}

static void ChatClearAll(void)
{
    ChatFreeMsgs();
#ifdef NORTHERN_WEB_UI
    WebUiClear();
#endif
    if (g_chatTranscript) SetWindowTextW(g_chatTranscript, L"");
}

static void SetCloudMode(BOOL on)
{
    if (g_cloudMode == on) return;
    if (g_chatBusy) {
        ChatAppendSystem(L"正在生成回复，等这次完成后再切换。");
        UpdateModePanel();
        return;
    }
    g_cloudMode = on;
    SaveCloudMode();

    if (on && g_modelOwned) {
        /* 切云端不马上杀本地服务：留着它，切回本地就是秒开；
           空转到点再自动释放显存 */
        if (g_chatWnd && IsWindow(g_chatWnd))
            SetTimer(g_chatWnd, TIMER_LOCAL_IDLE, LOCAL_IDLE_MS, NULL);
        else
            StopLocalServerBackground(FALSE);
    }
    if (!on && g_chatWnd && IsWindow(g_chatWnd)) KillTimer(g_chatWnd, TIMER_LOCAL_IDLE);
    if (g_chatStart) EnableWindow(g_chatStart, !on);
    SetStatus(on ? STATUS_RUN : STATUS_IDLE, on ? L"云端模式" : L"本地模式");

    ChatInitModelCombo();
    UpdateModelLabels();
    UpdateModePanel();

    if (on) {
        WCHAR note[192];
        StringCchPrintfW(note, 192, L"已切换到云端接口：%ls。",
                         g_cloudModel[0] ? g_cloudModel : L"未配置（点「接口」填写）");
        ChatAppendSystem(note);
    } else {
        InvalidateLocalProbe();
        BOOL ready = LocalServerRunning();
        ChatAppendSystem(ready ? L"已切换到本地模型，模型还在，直接发就行。"
                               : L"已切换到本地模型。");
        if (!ready) {
            EnsureLocalServer();
            ChatAppendSystem(L"正在后台加载本地模型，约 10–15 秒，就绪后会提示，这期间可以先打字。");
            ChatWaitModel();
        }
    }
}

/* ---------- 历史对话存储 ---------- */

static void ChatsPath(WCHAR *out, size_t cap)
{
    WCHAR data[MAX_PATH];
    StringCchPrintfW(data, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(data, NULL);
    StringCchPrintfW(out, cap, L"%ls\\chats", data);
    CreateDirectoryW(out, NULL);
}

static int ListNames(const WCHAR *dir, const WCHAR *pattern,
                     WCHAR names[][64], int max)
{
    WCHAR search[MAX_PATH];
    StringCchPrintfW(search, MAX_PATH, L"%ls\\%ls", dir, pattern);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n >= max) break;
        StringCchCopyW(names[n], 64, fd.cFileName);
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static int ListDirs(const WCHAR *dir, WCHAR names[][64], int max)
{
    WCHAR search[MAX_PATH];
    StringCchPrintfW(search, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.') continue;
        if (n >= max) break;
        StringCchCopyW(names[n], 64, fd.cFileName);
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static int CmpWide(const void *a, const void *b)
{
    return wcscmp((const WCHAR *)a, (const WCHAR *)b);
}

static int CmpSessionDesc(const void *a, const void *b)
{
    const ChatSessionItem *x = (const ChatSessionItem *)a;
    const ChatSessionItem *y = (const ChatSessionItem *)b;
    return wcscmp(y->id, x->id);
}

static void ReadMetaTitle(const WCHAR *dir, WCHAR *title, size_t cap)
{
    StringCchCopyW(title, cap, L"未命名");
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\meta.txt", dir);
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    if (!b) return;
    DWORD i = 0;
    while (i < len && b[i] != '\n' && b[i] != '\r') i++;
    if (i < len) b[i] = 0;
    if (b[0]) {
        WCHAR *w = Utf8ToWide(b);
        if (w) {
            if (w[0]) StringCchCopyW(title, cap, w);
            free(w);
        }
    }
    free(b);
}

static void ChatMakeTitle(WCHAR *out, size_t cap)
{
    const WCHAR *s = NULL;
    for (int i = 0; i < g_chatMsgCount; i++) {
        if (!wcscmp(g_chatMsgs[i].role, L"user")) { s = g_chatMsgs[i].content; break; }
    }
    if (!s || !s[0]) { StringCchCopyW(out, cap, L"新对话"); return; }
    size_t n = 0;
    while (s[n] && s[n] != L'\r' && s[n] != L'\n' && s[n] != L'\t' &&
           n < cap - 1 && n < 30) {
        out[n] = s[n];
        n++;
    }
    out[n] = 0;
}

static BOOL g_saveWarned = FALSE;

/* 二进制全文备份：chat.rec，msg_*.txt 丢了也能恢复 */
static BOOL WriteChatRecord(const WCHAR *dir)
{
    Buf b;
    BufInit(&b);
    if (!b.data) return FALSE;

    static const char magic[8] = { 'N', 'C', 'H', 'A', 'T', '0', '1', 0 };
    BufAdd(&b, magic, 8);
    unsigned int cnt = (unsigned int)g_chatMsgCount;
    BufAdd(&b, (const char *)&cnt, 4);

    for (int i = 0; i < g_chatMsgCount; i++) {
        char *r = WideToUtf8(g_chatMsgs[i].role);
        char *c = WideToUtf8(g_chatMsgs[i].content);
        unsigned int rn = r ? (unsigned int)strlen(r) : 0;
        unsigned int cn = c ? (unsigned int)strlen(c) : 0;
        BufAdd(&b, (const char *)&rn, 4);
        if (rn) BufAdd(&b, r, rn);
        BufAdd(&b, (const char *)&cn, 4);
        if (cn) BufAdd(&b, c, cn);
        free(r);
        free(c);
    }

    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.rec", dir);
    BOOL ok = WriteAllBytesAtomic(path, b.data, b.len);
    BufFree(&b);
    return ok;
}

static BOOL ReadChatRecord(const WCHAR *dir)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.rec", dir);
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    if (!b || len < 12) { free(b); return FALSE; }

    const unsigned char *p = (const unsigned char *)b;
    const unsigned char *end = p + len;
    BOOL ok = memcmp(p, "NCHAT01", 7) == 0;
    p += 8;
    unsigned int cnt = 0;
    if (ok && p + 4 <= end) { memcpy(&cnt, p, 4); p += 4; }
    else ok = FALSE;

    int loaded = 0;
    for (unsigned int i = 0; ok && i < cnt && i < 63; i++) {
        unsigned int rn = 0, cn = 0;
        if (p + 4 > end) { ok = FALSE; break; }
        memcpy(&rn, p, 4); p += 4;
        if (rn == 0 || rn > 32 || p + rn > end) { ok = FALSE; break; }
        char role[40];
        memcpy(role, p, rn); role[rn] = 0; p += rn;
        if (p + 4 > end) { ok = FALSE; break; }
        memcpy(&cn, p, 4); p += 4;
        if (cn > (unsigned int)(end - p)) { ok = FALSE; break; }
        char *content = (char *)malloc((size_t)cn + 1);
        if (!content) { ok = FALSE; break; }
        memcpy(content, p, cn); content[cn] = 0; p += cn;

        WCHAR *w = Utf8ToWide(content);
        free(content);
        if (w && w[0]) {
            BOOL user = !strcmp(role, "user");
            ChatAddMsg(user ? L"user" : L"assistant", w);
            if (user) ChatAppendUser(w); else ChatAppendAI(w);
            loaded++;
        }
        free(w);
    }
    free(b);
    return loaded > 0;
}

static BOOL WriteChatMarkdown(const WCHAR *dir, const WCHAR *title)
{
    Buf b;
    BufInit(&b);
    if (!b.data) return FALSE;

    BufAddStr(&b, "# ");
    char *t = WideToUtf8(title);
    if (t) { BufAddStr(&b, t); free(t); }
    BufAddStr(&b, "\n\n");

    for (int i = 0; i < g_chatMsgCount; i++) {
        BOOL user = !wcscmp(g_chatMsgs[i].role, L"user");
        char *c = WideToUtf8(g_chatMsgs[i].content);
        if (!c) continue;
        BufAddStr(&b, user ? "**你：**\n\n" : "**AI：**\n\n");
        BufAddStr(&b, c);
        BufAddStr(&b, "\n\n");
        free(c);
    }

    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.md", dir);
    BOOL ok = WriteAllBytesAtomic(path, b.data, b.len);
    BufFree(&b);
    return ok;
}

static void ChatSaveSession(void)
{
    if (!g_chatMsgCount) return;

    if (!g_chatSession[0]) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        StringCchPrintfW(g_chatSession, 32, L"%04d%02d%02d_%02d%02d%02d_%03d",
                         st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                         st.wSecond, st.wMilliseconds);
    }

    WCHAR chats[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, g_chatSession);
    CreateDirectoryW(dir, NULL);

    WCHAR title[96];
    ChatMakeTitle(title, 96);
    char *t8 = WideToUtf8(title);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\meta.txt", dir);
    BOOL ok = TRUE;
    if (t8) {
        ok = WriteAllBytesAtomic(path, t8, strlen(t8)) && ok;
        free(t8);
    }

    WCHAR names[160][64];
    int old = ListNames(dir, L"msg_*.txt", names, 160);
    for (int i = 0; i < old; i++) {
        StringCchPrintfW(path, MAX_PATH, L"%ls\\%ls", dir, names[i]);
        DeleteFileW(path);
    }

    for (int i = 0; i < g_chatMsgCount; i++) {
        char *u = WideToUtf8(g_chatMsgs[i].content);
        StringCchPrintfW(path, MAX_PATH, L"%ls\\msg_%04d_%ls.txt", dir, i,
                         wcscmp(g_chatMsgs[i].role, L"user") == 0 ? L"user" : L"ai");
        if (u) {
            ok = WriteAllBytesAtomic(path, u, strlen(u)) && ok;
            free(u);
        }
    }

    ok = WriteChatRecord(dir) && ok;
    ok = WriteChatMarkdown(dir, title) && ok;

    if (!ok && !g_saveWarned) {
        g_saveWarned = TRUE;
        ChatAppendSystem(L"⚠ 聊天记录写盘失败，检查 Northern 目录是否可写。");
        if (g_chatInfo) SetWindowTextW(g_chatInfo, L"保存失败：检查目录权限");
    }

    ChatRefreshList();
}

static void ChatLoadSession(const WCHAR *id)
{
    WCHAR chats[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, id);

    if (g_chatMsgCount && wcscmp(g_chatSession, id))
        ChatSaveSession();

    g_scrollToEnd = FALSE;
    ChatClearAll();
    StringCchCopyW(g_chatSession, 32, id);

    WCHAR title[96];
    ReadMetaTitle(dir, title, 96);
    ChatAppendSystem(title);

    WCHAR names[160][64];
    int n = ListNames(dir, L"msg_*.txt", names, 160);
    qsort(names, n, sizeof(names[0]), CmpWide);
    int loaded = 0;
    for (int i = 0; i < n; i++) {
        StringCchPrintfW(path, MAX_PATH, L"%ls\\%ls", dir, names[i]);
        DWORD len = 0;
        char *b = ReadAllBytes(path, &len);
        if (!b) continue;
        WCHAR *w = Utf8ToWide(b);
        free(b);
        if (!w || !w[0]) { free(w); continue; }
        BOOL user = wcsstr(names[i], L"_user") != NULL;
        ChatAddMsg(user ? L"user" : L"assistant", w);
        if (user) ChatAppendUser(w); else ChatAppendAI(w);
        free(w);
        loaded++;
    }
    if (loaded == 0 && !ReadChatRecord(dir))
        ChatAppendSystem(L"这条记录只有标题，正文文件不在（可能在旧版本里丢过）。");

    ChatClearInput();
    SendMessageW(g_chatTranscript, WM_VSCROLL, SB_TOP, 0);
}

static void ChatDeleteDir(const WCHAR *id)
{
    WCHAR chats[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, id);
    WCHAR names[256][64];
    int n = ListNames(dir, L"*", names, 256);
    for (int i = 0; i < n; i++) {
        StringCchPrintfW(path, MAX_PATH, L"%ls\\%ls", dir, names[i]);
        DeleteFileW(path);
    }
    RemoveDirectoryW(dir);
}

static BOOL HasChatRecord(const WCHAR *dir)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.rec", dir);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int CountMsgFiles(const WCHAR *dir)
{
    WCHAR search[MAX_PATH];
    StringCchPrintfW(search, MAX_PATH, L"%ls\\msg_*.txt", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static void ChatRefreshList(void)
{
#ifndef NORTHERN_WEB_UI
    if (!g_chatList) return;
    SendMessageW(g_chatList, LB_RESETCONTENT, 0, 0);
#endif
    g_sessionCount = 0;

    WCHAR chats[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    WCHAR dirs[100][64];
    int n = ListDirs(chats, dirs, 100);
    for (int i = 0; i < n && g_sessionCount < 100; i++) {
        WCHAR dir[MAX_PATH];
        StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, dirs[i]);
        StringCchCopyW(g_sessions[g_sessionCount].id, 32, dirs[i]);
        ReadMetaTitle(dir, g_sessions[g_sessionCount].title, 96);
        g_sessionCount++;
    }
    qsort(g_sessions, g_sessionCount, sizeof(ChatSessionItem), CmpSessionDesc);

    int sel = -1;
    for (int i = 0; i < g_sessionCount; i++) {
        WCHAR dir[MAX_PATH];
        StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, g_sessions[i].id);
        int cnt = CountMsgFiles(dir);
        WCHAR label[160];
        if (cnt > 0)
            StringCchPrintfW(label, 160, L"%ls  ·  %d 条", g_sessions[i].title, cnt);
        else if (HasChatRecord(dir))
            StringCchPrintfW(label, 160, L"%ls  ·  有记录", g_sessions[i].title);
        else
            StringCchPrintfW(label, 160, L"%ls  ·  空", g_sessions[i].title);
        SendMessageW(g_chatList, LB_ADDSTRING, 0, (LPARAM)label);
        if (g_chatSession[0] && !wcscmp(g_sessions[i].id, g_chatSession))
            sel = i;
    }
    if (sel >= 0) SendMessageW(g_chatList, LB_SETCURSEL, sel, 0);
    if (g_chatDelete) EnableWindow(g_chatDelete, g_sessionCount > 0);
    if (g_chatClearAll) EnableWindow(g_chatClearAll, g_sessionCount > 0);
    if (g_chatList) InvalidateRect(g_chatList, NULL, TRUE);   /* 当前会话高亮要跟着变 */
    UpdateSideToggle();
    /* 有了第一条历史就自动把面板放回来，除非用户自己收起过 */
    if (!g_sideUserSet && g_sessionCount > 0 && !g_sideVisible) {
        g_sideVisible = TRUE;
        UpdateSideToggle();
        if (g_chatWnd) ChatSideAnimBegin(g_chatWnd);
    }
#ifdef NORTHERN_WEB_UI
    WebUiPushSessions();
#endif
}

static void ChatNewSession(void)
{
    if (g_chatBusy) {
        ChatAppendSystem(L"正在生成回复，完成后再开新对话。");
        return;
    }
    if (g_chatMsgCount) ChatSaveSession();
    g_chatSession[0] = 0;
    ChatClearAll();
    g_saveWarned = FALSE;
    ChatClearInput();
    ChatAppendSystem(L"新对话已开始。");
    SendMessageW(g_chatTranscript, WM_VSCROLL, SB_TOP, 0);
    ChatRefreshList();
}

static void ChatDeleteSessionAt(int idx)
{
    if (g_chatBusy) {
        ChatAppendSystem(L"正在生成回复，完成后再删除。");
        return;
    }
    if (idx < 0 || idx >= g_sessionCount) return;

    WCHAR id[32];
    StringCchCopyW(id, 32, g_sessions[idx].id);
    BOOL wasCurrent = !wcscmp(id, g_chatSession);
    if (wasCurrent) {
        /* 先断开当前会话，否则后面的保存会把刚删的目录重建出来 */
        g_chatSession[0] = 0;
        ChatClearAll();
        g_saveWarned = FALSE;
        ChatClearInput();
    }
    ChatDeleteDir(id);
    if (wasCurrent) ChatAppendSystem(L"新对话已开始。");
    ChatRefreshList();
}

static void ChatDeleteSelected(void)
{
#ifdef NORTHERN_WEB_UI
    /* 网页模式没有列表选中态：删的就是当前打开的那条会话 */
    int idx = -1;
    for (int i = 0; i < g_sessionCount; i++)
        if (g_chatSession[0] && !wcscmp(g_sessions[i].id, g_chatSession)) { idx = i; break; }
    if (idx < 0 && g_sessionCount > 0) idx = 0;
#else
    int idx = (int)SendMessageW(g_chatList, LB_GETCURSEL, 0, 0);
#endif
    if (idx < 0 || idx >= g_sessionCount) return;
    if (MessageBoxW(g_chatWnd, L"确定删除这条历史对话？", L"删除对话",
                    MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    ChatDeleteSessionAt(idx);
}

/* 历史列表右键：选中该行并弹出 打开 / 删除 / 找到文件 */
static void ChatListContextMenu(HWND listHwnd, POINT screenPt)
{
    POINT pt = screenPt;
    if (pt.x == -1 && pt.y == -1) {
        int cur = (int)SendMessageW(listHwnd, LB_GETCURSEL, 0, 0);
        if (cur < 0) return;
        RECT ir;
        if (SendMessageW(listHwnd, LB_GETITEMRECT, cur, (LPARAM)&ir) == LB_ERR) return;
        pt.x = ir.left + S(30);
        pt.y = (ir.top + ir.bottom) / 2;
        ClientToScreen(listHwnd, &pt);
    } else {
        POINT cl = screenPt;
        ScreenToClient(listHwnd, &cl);
        LRESULT r = SendMessageW(listHwnd, LB_ITEMFROMPOINT, 0,
                                 (LPARAM)MAKELPARAM(cl.x, cl.y));
        int item = HIWORD(r) ? -1 : (int)LOWORD(r);
        if (item < 0 || item >= g_sessionCount) return;
        SendMessageW(listHwnd, LB_SETCURSEL, item, 0);
        InvalidateRect(listHwnd, NULL, TRUE);
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, CTX_OPEN, L"打开这轮对话");
    AppendMenuW(menu, MF_STRING, CTX_FILE, L"在文件夹中找到记录");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, CTX_DEL, L"删除");

    int idx = (int)SendMessageW(listHwnd, LB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= g_sessionCount) { DestroyMenu(menu); return; }

    UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                              pt.x, pt.y, 0, g_chatWnd, NULL);
    DestroyMenu(menu);

    if (cmd == CTX_OPEN) {
        if (wcscmp(g_sessions[idx].id, g_chatSession) != 0)
            ChatLoadSession(g_sessions[idx].id);
        SetFocus(g_chatInput);
    } else if (cmd == CTX_DEL) {
        if (MessageBoxW(g_chatWnd, L"确定删除这条历史对话？", L"删除对话",
                        MB_YESNO | MB_ICONQUESTION) == IDYES)
            ChatDeleteSessionAt(idx);
    } else if (cmd == CTX_FILE) {
        WCHAR chats[MAX_PATH], dir[MAX_PATH];
        ChatsPath(chats, MAX_PATH);
        StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, g_sessions[idx].id);
        if (GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES) {
            WCHAR sel[MAX_PATH + 32];
            StringCchPrintfW(sel, MAX_PATH + 32, L"/select,\"%ls\\chat.md\"", dir);
            if ((INT_PTR)ShellExecuteW(NULL, L"open", chats, sel, NULL,
                                       SW_SHOWNORMAL) <= 32)
                ShellExecuteW(NULL, L"open", dir, NULL, NULL, SW_SHOWNORMAL);
        } else {
            ChatAppendSystem(L"这条记录的文件已经不在了。");
        }
    }
}

static void ChatClearAllSessions(void)
{
    if (g_chatBusy) {
        ChatAppendSystem(L"正在生成回复，完成后再清空。");
        return;
    }
    if (g_sessionCount <= 0 ||
        MessageBoxW(g_chatWnd, L"确定清空全部历史对话？此操作不可撤销。",
                    L"清空历史", MB_YESNO | MB_ICONWARNING) != IDYES)
        return;

    g_chatSession[0] = 0;
    ChatClearAll();
    g_saveWarned = FALSE;
    ChatClearInput();

    WCHAR chats[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    WCHAR dirs[100][64];
    int n = ListDirs(chats, dirs, 100);
    for (int i = 0; i < n; i++)
        ChatDeleteDir(dirs[i]);
    ChatAppendSystem(L"新对话已开始。");
    ChatRefreshList();
}

static void BufAddJsonEscaped(Buf *b, const WCHAR *s)
{
    char *u = WideToUtf8(s);
    if (!u) return;
    for (const unsigned char *p = (const unsigned char *)u; *p; p++) {
        switch (*p) {
        case '"':  BufAddStr(b, "\\\""); break;
        case '\\': BufAddStr(b, "\\\\"); break;
        case '\n': BufAddStr(b, "\\n"); break;
        case '\r': BufAddStr(b, "\\r"); break;
        case '\t': BufAddStr(b, "\\t"); break;
        default:
            if (*p < 0x20) {
                char tmp[8];
                StringCchPrintfA(tmp, 8, "\\u%04x", *p);
                BufAddStr(b, tmp);
            } else {
                BufAdd(b, (const char *)p, 1);
            }
        }
    }
    free(u);
}

static int g_ctxLimit = 0;      /* 0＝全部；>0＝请求里只带最近 N 条消息 */
static BOOL g_webSearch = FALSE;        /* 联网搜索开关（data\websearch.txt 持久化） */
static WCHAR g_sendQuery[2048];         /* 发送时的问题原文，聊天线程拿去做检索 */
static BOOL g_sendWeb = FALSE;          /* 这一条消息发的时候联网开没开 */
static WCHAR g_attachName[128];         /* 待发送的附件文件名 */
static WCHAR *g_attachText = NULL;      /* 待发送的附件正文（最多 12000 字） */
static WCHAR *g_pendingImage = NULL;    /* 待发送的图片 dataURL（最多 2M 字符） */
static BOOL g_toolsOn = FALSE;          /* 模型工具调用开关（data\tools.txt） */

static void LoadCtxLimit(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\data\\ctx.txt", g_appDir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    int n = atoi(raw);
    if (n >= 0 && n <= 200) g_ctxLimit = n;
    free(raw);
}

static void SaveCtxLimit(int n)
{
    if (n < 0) n = 0;
    if (n > 200) n = 200;
    g_ctxLimit = n;
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\ctx.txt", dir);
    char buf[16];
    _snprintf(buf, sizeof(buf), "%d", n);
    WriteAllBytes(path, buf, (DWORD)strlen(buf));
#ifdef NORTHERN_WEB_UI
    WebUiPushCtx();
#endif
}

static void LoadWebSearch(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\data\\websearch.txt", g_appDir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    g_webSearch = (atoi(raw) != 0);
    free(raw);
}

static void SaveWebSearch(BOOL on)
{
    g_webSearch = on;
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\websearch.txt", dir);
    WriteAllBytes(path, on ? "1" : "0", 1);
#ifdef NORTHERN_WEB_UI
    WebUiPushWebSearch();
#endif
}

static void LoadTools(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\data\\tools.txt", g_appDir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    g_toolsOn = (atoi(raw) != 0);
    free(raw);
}

static void SaveTools(BOOL on)
{
    g_toolsOn = on;
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\tools.txt", dir);
    WriteAllBytes(path, on ? "1" : "0", 1);
#ifdef NORTHERN_WEB_UI
    WebUiPushTools();
#endif
}

/* ---------------- MCP 客户端（stdio JSON-RPC）：浏览器自动化等外部工具 ---------------- */
typedef struct {
    char name[48];      /* 服务端原始工具名 */
    char *desc;         /* JSON 里原样的转义文本（可直接拼回请求） */
    char *schema;       /* inputSchema 原样 JSON */
} McpTool;

typedef struct {
    char key[32];       /* 名字（ASCII 化），用于 mcp_<key>_<tool> */
    WCHAR cmd[600];
    HANDLE proc, job, inW, outR;
    int nextId;
    BOOL started, ready;
    int toolCount;
    McpTool tools[24];
} McpServer;

static McpServer g_mcp[2];
static int g_mcpCount;
static CRITICAL_SECTION g_mcpLock;
static BOOL g_mcpLockInit;
static BOOL g_mcpStarting;

static const char *McpSkipString(const char *p)
{
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return *p ? p + 1 : p;
}

/* p 指向 '{'，返回匹配的 '}'（跳过字符串） */
static const char *McpObjectEnd(const char *p)
{
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') { p = McpSkipString(p) - 1; continue; }
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (depth == 0) return p;
        }
    }
    return NULL;
}

/* 取 "key": "..." 或 "key": {…} 的原始文本（malloc） */
static char *McpFieldRaw(const char *obj, const char *objEnd, const char *key)
{
    char pat[64];
    StringCchPrintfA(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || (objEnd && p >= objEnd)) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p == '"') {
        const char *e = p + 1;
        while (*e && e < (objEnd ? objEnd : e + 1000000)) {
            if (*e == '\\' && e[1]) e += 2;
            else if (*e == '"') break;
            else e++;
        }
        size_t n = (size_t)(e - (p + 1));
        char *out = (char *)malloc(n + 1);
        if (!out) return NULL;
        memcpy(out, p + 1, n);
        out[n] = 0;
        return out;
    }
    if (*p == '{') {
        const char *e = McpObjectEnd(p);
        if (!e) return NULL;
        size_t n = (size_t)(e - p + 1);
        char *out = (char *)malloc(n + 1);
        if (!out) return NULL;
        memcpy(out, p, n);
        out[n] = 0;
        return out;
    }
    return NULL;
}

static void McpFullName(const McpServer *s, const char *tool, char *out, int cap)
{
    int n = 0;
    const char *pre = "mcp_";
    while (*pre && n < cap - 1) out[n++] = *pre++;
    for (const char *p = s->key; *p && n < cap - 1; p++)
        out[n++] = (isalnum((unsigned char)*p) || *p == '_') ? *p : '_';
    if (n < cap - 1) out[n++] = '_';
    for (const char *p = tool; *p && n < cap - 1; p++)
        out[n++] = (isalnum((unsigned char)*p) || *p == '_') ? *p : '_';
    out[n] = 0;
}

static BOOL McpWriteRaw(McpServer *s, const char *json)
{
    DWORD n = (DWORD)strlen(json), w = 0;
    if (!WriteFile(s->inW, json, n, &w, NULL) || w != n) return FALSE;
    return WriteFile(s->inW, "\n", 1, &w, NULL) && w == 1;
}

/* 读一行 id 匹配的响应；其他通知/别的响应丢掉 */
static char *McpReadResponse(McpServer *s, int id, DWORD timeoutMs)
{
    static char buf[524288];
    size_t len = 0;
    DWORD start = GetTickCount();
    char pat[32], pat2[32];
    StringCchPrintfA(pat, sizeof(pat), "\"id\":%d", id);
    StringCchPrintfA(pat2, sizeof(pat2), "\"id\": %d", id);
    for (;;) {
        char *nl = len ? (char *)memchr(buf, '\n', len) : NULL;
        if (nl) {
            size_t n = (size_t)(nl - buf);
            char *line = (char *)malloc(n + 1);
            if (!line) return NULL;
            memcpy(line, buf, n);
            line[n] = 0;
            memmove(buf, nl + 1, len - n - 1);
            len -= n + 1;
            if (strstr(line, pat) || strstr(line, pat2)) return line;
            free(line);
            continue;
        }
        if (GetTickCount() - start > timeoutMs) return NULL;
        DWORD avail = 0;
        if (PeekNamedPipe(s->outR, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            DWORD want = avail;
            if (want > sizeof(buf) - 1 - len) want = (DWORD)(sizeof(buf) - 1 - len);
            DWORD got = 0;
            if (!ReadFile(s->outR, buf + len, want, &got, NULL) || !got) return NULL;
            len += got;
        } else {
            Sleep(15);
        }
    }
}

static BOOL McpSpawn(McpServer *s)
{
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inR = NULL, outW = NULL;
    if (!CreatePipe(&inR, &s->inW, &sa, 0)) return FALSE;
    SetHandleInformation(s->inW, HANDLE_FLAG_INHERIT, 0);
    if (!CreatePipe(&s->outR, &outW, &sa, 0)) { CloseHandle(inR); CloseHandle(s->inW); return FALSE; }
    SetHandleInformation(s->outR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = outW;
    PROCESS_INFORMATION pi;
    WCHAR *cmd = _wcsdup(s->cmd);
    BOOL ok = cmd && CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                                    CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                    NULL, g_appDir, &si, &pi);
    free(cmd);
    CloseHandle(inR);
    CloseHandle(outW);
    if (!ok) {
        CloseHandle(s->inW);
        CloseHandle(s->outR);
        return FALSE;
    }
    s->job = CreateJobObjectW(NULL, NULL);
    if (s->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(s->job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        AssignProcessToJobObject(s->job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    s->proc = pi.hProcess;
    s->started = TRUE;
    return TRUE;
}

static BOOL McpHandshake(McpServer *s)
{
    char req[512];
    int id = ++s->nextId;
    StringCchPrintfA(req, sizeof(req),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"Northern\",\"version\":\"0.5\"}}}", id);
    if (!McpWriteRaw(s, req)) return FALSE;
    char *resp = McpReadResponse(s, id, 15000);
    if (!resp) return FALSE;
    free(resp);
    McpWriteRaw(s, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

    id = ++s->nextId;
    StringCchPrintfA(req, sizeof(req),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/list\",\"params\":{}}", id);
    if (!McpWriteRaw(s, req)) return FALSE;
    resp = McpReadResponse(s, id, 20000);
    if (!resp) return FALSE;

    const char *arr = strstr(resp, "\"tools\"");
    arr = arr ? strchr(arr, '[') : NULL;
    s->toolCount = 0;
    if (arr) {
        const char *p = arr + 1;
        while (*p && s->toolCount < 24) {
            while (*p && *p != '{' && *p != ']') p++;
            if (*p != '{') break;
            const char *end = McpObjectEnd(p);
            if (!end) break;
            char *name = McpFieldRaw(p, end, "name");
            char *desc = McpFieldRaw(p, end, "description");
            char *schema = McpFieldRaw(p, end, "inputSchema");
            if (name && name[0]) {
                McpTool *t = &s->tools[s->toolCount++];
                StringCchCopyA(t->name, sizeof(t->name), name);
                t->desc = desc;
                t->schema = schema;
            } else {
                free(desc);
                free(schema);
            }
            free(name);
            p = end + 1;
        }
    }
    free(resp);
    s->ready = s->toolCount > 0;
    return TRUE;
}

static int McpTotalTools(void)
{
    int n = 0;
    if (g_mcpLockInit) EnterCriticalSection(&g_mcpLock);
    for (int i = 0; i < g_mcpCount; i++)
        if (g_mcp[i].ready) n += g_mcp[i].toolCount;
    if (g_mcpLockInit) LeaveCriticalSection(&g_mcpLock);
    return n;
}

static DWORD WINAPI McpInitThread(LPVOID param)
{
    (void)param;
    if (g_mcpLockInit) EnterCriticalSection(&g_mcpLock);
    for (int i = 0; i < g_mcpCount; i++) {
        McpServer *s = &g_mcp[i];
        if (s->started) continue;
        if (McpSpawn(s)) McpHandshake(s);
    }
    if (g_mcpLockInit) LeaveCriticalSection(&g_mcpLock);
    g_mcpStarting = FALSE;
    int n = McpTotalTools();
    if (n > 0) {
        WCHAR msg[160];
        StringCchPrintfW(msg, 160, L"· 已连接 %d 个 MCP 工具（含浏览器自动化）。", n);
        ChatAppendSystem(msg);
    } else if (g_mcpCount > 0) {
        ChatAppendSystem(L"· MCP 工具没有连上：检查 data\\mcp.txt 的启动命令和依赖（浏览器服务需要 websocket-client）。");
    }
    return 0;
}

static void McpStartAsync(void)
{
    if (g_mcpCount <= 0 || g_mcpStarting) return;
    g_mcpStarting = TRUE;
    HANDLE th = CreateThread(NULL, 0, McpInitThread, NULL, 0, NULL);
    if (th) CloseHandle(th);
    else g_mcpStarting = FALSE;
}

static void McpStopAll(void)
{
    if (!g_mcpLockInit) return;
    if (!TryEnterCriticalSection(&g_mcpLock)) return;   /* 有工具在跑：进程要退了，交给系统收 */
    for (int i = 0; i < g_mcpCount; i++) {
        McpServer *s = &g_mcp[i];
        if (s->inW) { CloseHandle(s->inW); s->inW = NULL; }
        if (s->outR) { CloseHandle(s->outR); s->outR = NULL; }
        if (s->proc) { TerminateProcess(s->proc, 0); CloseHandle(s->proc); s->proc = NULL; }
        if (s->job) { CloseHandle(s->job); s->job = NULL; }   /* 子进程树一起收掉 */
        s->started = s->ready = FALSE;
    }
    LeaveCriticalSection(&g_mcpLock);
}

/* JSON 字符串片段解码成 UTF-8（\uXXXX 也认） */
static char *McpJsonDecode(const char *p, size_t n, size_t *outLen)
{
    char *out = (char *)malloc(n * 3 + 2);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c == '\\' && i + 1 < n) {
            char e = p[++i];
            switch (e) {
            case 'n': out[o++] = '\n'; break;
            case 'r': out[o++] = '\r'; break;
            case 't': out[o++] = '\t'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case 'u': {
                if (i + 4 < n) {
                    unsigned cp = 0;
                    for (int k = 1; k <= 4; k++) {
                        char h = p[i + k];
                        cp = (cp << 4) | (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                    }
                    i += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < n &&
                        p[i + 1] == '\\' && p[i + 2] == 'u') {
                        unsigned lo = 0;
                        for (int k = 3; k <= 6; k++) {
                            char h = p[i + k];
                            lo = (lo << 4) | (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                        }
                        i += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    if (cp < 0x80) out[o++] = (char)cp;
                    else if (cp < 0x800) {
                        out[o++] = (char)(0xC0 | (cp >> 6));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        out[o++] = (char)(0xE0 | (cp >> 12));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        out[o++] = (char)(0xF0 | (cp >> 18));
                        out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    }
                }
                break;
            }
            default: out[o++] = e;
            }
        } else {
            out[o++] = c;
        }
    }
    out[o] = 0;
    if (outLen) *outLen = o;
    return out;
}

/* 从 tools/call 响应里取第一个 text 内容 */
static char *McpResultText(const char *resp, size_t *len)
{
    const char *c = strstr(resp, "\"content\"");
    if (!c) return NULL;
    /* 注意：type 的值就是 "text"，必须找后面真带冒号的 "text": */
    const char *t = c;
    for (;;) {
        t = strstr(t, "\"text\"");
        if (!t) return NULL;
        const char *q = t + 6;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == ':') { t = q + 1; break; }
        t += 6;
    }
    while (*t == ' ' || *t == '\t') t++;
    if (*t != '"') return NULL;
    t++;
    const char *e = t;
    while (*e) {
        if (*e == '\\' && e[1]) { e += 2; continue; }
        if (*e == '"') break;
        e++;
    }
    return McpJsonDecode(t, (size_t)(e - t), len);
}

static WCHAR *McpCallTool(const char *fullName, const WCHAR *argsW)
{
    if (!g_mcpLockInit) return _wcsdup(L"没有这个 MCP 工具。");
    EnterCriticalSection(&g_mcpLock);
    McpServer *hit = NULL;
    McpTool *tool = NULL;
    for (int i = 0; i < g_mcpCount && !hit; i++) {
        McpServer *s = &g_mcp[i];
        if (!s->ready) continue;
        for (int k = 0; k < s->toolCount; k++) {
            char full[96];
            McpFullName(s, s->tools[k].name, full, sizeof(full));
            if (!strcmp(full, fullName)) {
                hit = s;
                tool = &s->tools[k];
                break;
            }
        }
    }
    if (!hit) {
        LeaveCriticalSection(&g_mcpLock);
        return _wcsdup(L"没有这个 MCP 工具。");
    }
    char *argsU = WideToUtf8(argsW && argsW[0] ? argsW : L"{}");
    if (!argsU) {
        LeaveCriticalSection(&g_mcpLock);
        return _wcsdup(L"工具参数不对。");
    }
    int id = ++hit->nextId;
    size_t need = strlen(argsU) + strlen(tool->name) + 128;
    char *req = (char *)malloc(need);
    if (!req) {
        free(argsU);
        LeaveCriticalSection(&g_mcpLock);
        return _wcsdup(L"内存不够。");
    }
    StringCchPrintfA(req, need,
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\",\"params\":"
        "{\"name\":\"%s\",\"arguments\":%s}}", id, tool->name, argsU);
    free(argsU);
    WCHAR *outW = NULL;
    if (McpWriteRaw(hit, req)) {
        char *resp = McpReadResponse(hit, id, 90000);
        if (resp) {
            if (strstr(resp, "\"error\"")) {
                outW = _wcsdup(L"MCP 工具返回错误。");
            } else {
                size_t tl = 0;
                char *text = McpResultText(resp, &tl);
                if (text) {
                    if (tl > 60000) text[60000] = 0;
                    outW = Utf8ToWide(text);
                    free(text);
                }
            }
            free(resp);
        }
    }
    free(req);
    LeaveCriticalSection(&g_mcpLock);
    if (!outW) outW = _wcsdup(L"MCP 工具没有返回内容（可能超时）。");
    if (wcslen(outW) > 8000) outW[8000] = 0;
    return outW;
}

/* data\mcp.txt：每行「名字 | 启动命令」，${APP} 换成程序目录；没有就写一个默认浏览器服务 */
static void LoadMcpConfig(void)
{
    if (!g_mcpLockInit) {
        InitializeCriticalSection(&g_mcpLock);
        g_mcpLockInit = TRUE;
    }
    g_mcpCount = 0;
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\mcp.txt", dir);
    DWORD n = 0;
    char *raw = ReadAllBytes(path, &n);
    if (!raw) {
        static const char def[] =
            "# 名称 | 启动命令（${APP} 会替换成程序目录）\n"
            "browser | py -3 \"${APP}\\tools\\browser_mcp.py\"\n";
        WriteAllBytes(path, def, strlen(def));
        raw = _strdup(def);
        if (!raw) return;
        n = (DWORD)strlen(def);
    }
    char *line = raw;
    while (line && *line && g_mcpCount < 2) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p && *p != '#') {
            char *bar = strchr(p, '|');
            if (bar) {
                *bar = 0;
                char *name = p;
                char *cmd = bar + 1;
                char *e = name + strlen(name);
                while (e > name && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
                while (*cmd == ' ' || *cmd == '\t') cmd++;
                if (name[0] && cmd[0]) {
                    McpServer *s = &g_mcp[g_mcpCount];
                    memset(s, 0, sizeof(*s));
                    StringCchCopyA(s->key, sizeof(s->key), name);
                    WCHAR *wcmd = Utf8ToWide(cmd);
                    if (wcmd) {
                        WCHAR *app = wcsstr(wcmd, L"${APP}");
                        if (app) {
                            WCHAR tmp[600];
                            StringCchPrintfW(tmp, 600, L"%.*ls%ls%ls",
                                             (int)(app - wcmd), wcmd, g_appDir, app + 6);
                            StringCchCopyW(s->cmd, 600, tmp);
                        } else {
                            StringCchCopyW(s->cmd, 600, wcmd);
                        }
                        free(wcmd);
                        g_mcpCount++;
                    }
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(raw);
}

static void LoadProto(void)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\data\\proto.txt", g_appDir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (!raw) return;
    int n = atoi(raw);
    if (n >= 0 && n <= 3) g_protoSel = n;
    free(raw);
}

static void SaveProto(int n)
{
    if (n < 0) n = 0;
    if (n > 3) n = 3;
    g_protoSel = n;
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\proto.txt", dir);
    char buf[8];
    _snprintf(buf, sizeof(buf), "%d", n);
    buf[sizeof(buf) - 1] = 0;
    WriteAllBytes(path, buf, (DWORD)strlen(buf));
#ifdef NORTHERN_WEB_UI
    WebUiPushPanel();
#endif
}

/* ---- 并行会话：把后台会话的回复写回它自己的记录（不碰当前 g_chatMsgs） ---- */
static void ReadSessionTitle(const WCHAR *dir, WCHAR *out, int cap)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\meta.txt", dir);
    DWORD len = 0;
    char *raw = ReadAllBytes(path, &len);
    if (raw) {
        WCHAR *w = Utf8ToWide(raw);
        free(raw);
        if (w && w[0]) {
            StringCchCopyW(out, cap, w);
            free(w);
            return;
        }
        free(w);
    }
    StringCchCopyW(out, cap, L"对话");
}

static int LoadMsgsFromChatRec(const WCHAR *dir, ChatMsg *arr, int cap)
{
    WCHAR path[MAX_PATH];
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.rec", dir);
    DWORD len = 0;
    char *b = ReadAllBytes(path, &len);
    if (!b || len < 12) { free(b); return 0; }
    const unsigned char *p = (const unsigned char *)b;
    const unsigned char *end = p + len;
    BOOL ok = memcmp(p, "NCHAT01", 7) == 0;
    p += 8;
    unsigned int cnt = 0;
    if (ok && p + 4 <= end) { memcpy(&cnt, p, 4); p += 4; }
    else ok = FALSE;
    int n = 0;
    for (unsigned int i = 0; ok && i < cnt && n < cap; i++) {
        unsigned int rn = 0, cn = 0;
        if (p + 4 > end) break;
        memcpy(&rn, p, 4); p += 4;
        if (!rn || rn > 32 || p + rn > end) break;
        char role[40];
        memcpy(role, p, rn); role[rn] = 0; p += rn;
        if (p + 4 > end) break;
        memcpy(&cn, p, 4); p += 4;
        if (cn > (unsigned int)(end - p)) break;
        char *content = (char *)malloc((size_t)cn + 1);
        if (!content) break;
        memcpy(content, p, cn); content[cn] = 0; p += cn;
        WCHAR *w = Utf8ToWide(content);
        free(content);
        if (w && w[0]) {
            arr[n].role = _wcsdup(!strcmp(role, "user") ? L"user" : L"assistant");
            arr[n].content = w;
            n++;
        } else {
            free(w);
        }
    }
    free(b);
    return n;
}

static BOOL WriteMsgsToDir(const WCHAR *dir, ChatMsg *arr, int n, const WCHAR *title)
{
    WCHAR path[MAX_PATH];
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\meta.txt", dir);
    char *t8 = WideToUtf8(title && title[0] ? title : L"对话");
    BOOL ok = TRUE;
    if (t8) { ok = WriteAllBytesAtomic(path, t8, strlen(t8)) && ok; free(t8); }

    WCHAR names[160][64];
    int old = ListNames(dir, L"msg_*.txt", names, 160);
    for (int i = 0; i < old; i++) {
        StringCchPrintfW(path, MAX_PATH, L"%ls\\%ls", dir, names[i]);
        DeleteFileW(path);
    }
    for (int i = 0; i < n; i++) {
        char *u = WideToUtf8(arr[i].content);
        StringCchPrintfW(path, MAX_PATH, L"%ls\\msg_%04d_%ls.txt", dir, i,
                         !wcscmp(arr[i].role, L"user") ? L"user" : L"ai");
        if (u) {
            ok = WriteAllBytesAtomic(path, u, strlen(u)) && ok;
            free(u);
        }
    }

    Buf b;
    BufInit(&b);
    BufAdd(&b, "NCHAT01", 8);
    unsigned int cnt = (unsigned int)n;
    BufAdd(&b, (const char *)&cnt, 4);
    for (int i = 0; i < n; i++) {
        const char *role = !wcscmp(arr[i].role, L"user") ? "user" : "assistant";
        unsigned int rn = (unsigned int)strlen(role);
        BufAdd(&b, (const char *)&rn, 4);
        BufAdd(&b, role, rn);
        char *u = WideToUtf8(arr[i].content);
        unsigned int cn = u ? (unsigned int)strlen(u) : 0;
        BufAdd(&b, (const char *)&cn, 4);
        if (u) { BufAdd(&b, u, cn); free(u); }
    }
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.rec", dir);
    ok = WriteAllBytesAtomic(path, b.data, b.len) && ok;
    BufFree(&b);

    Buf m;
    BufInit(&m);
    BufAddStr(&m, "# Northern 对话\n\n");
    for (int i = 0; i < n; i++) {
        BufAddStr(&m, !wcscmp(arr[i].role, L"user") ? "## 你\n\n" : "## AI\n\n");
        char *u = WideToUtf8(arr[i].content);
        if (u) { BufAddStr(&m, u); free(u); }
        BufAddStr(&m, "\n\n");
    }
    StringCchPrintfW(path, MAX_PATH, L"%ls\\chat.md", dir);
    ok = WriteAllBytesAtomic(path, m.data, m.len) && ok;
    BufFree(&m);
    return ok;
}

static void SaveReplyToSession(const WCHAR *sid, const WCHAR *text)
{
    if (!sid || !sid[0] || !text || !text[0]) return;
    WCHAR chats[MAX_PATH], dir[MAX_PATH];
    ChatsPath(chats, MAX_PATH);
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\%ls", chats, sid);
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return;

    ChatMsg arr[64];
    int n = LoadMsgsFromChatRec(dir, arr, 63);
    arr[n].role = _wcsdup(L"assistant");
    arr[n].content = _wcsdup(text);
    n++;
    WCHAR title[96];
    ReadSessionTitle(dir, title, 96);
    WriteMsgsToDir(dir, arr, n, title);
    for (int i = 0; i < n; i++) {
        free(arr[i].role);
        free(arr[i].content);
    }
}

/* 删掉当前会话里的第 idx 条消息，然后按剩下的内容重排正文 */
static void ChatDeleteMsg(int idx)
{
    if (idx < 0 || idx >= g_chatMsgCount) return;
    if (g_chatBusy) {
        ChatAppendSystem(L"正在生成回复，完成后再删消息。");
        return;
    }
    free(g_chatMsgs[idx].role);
    free(g_chatMsgs[idx].content);
    if (idx < g_chatMsgCount - 1)
        memmove(&g_chatMsgs[idx], &g_chatMsgs[idx + 1],
                sizeof(ChatMsg) * (g_chatMsgCount - idx - 1));
    g_chatMsgCount--;
    ChatSaveSession();
#ifdef NORTHERN_WEB_UI
    WebUiRefreshTranscript();
    WebUiPushCtx();
#endif
}

static char *BuildChatJsonEx(const WCHAR *extraSystem)
{
    Buf b;
    BufInit(&b);
    if (!b.data) return NULL;

    const WCHAR *model = g_cloudMode
        ? (g_cloudModel[0] ? g_cloudModel : L"deepseek-chat")
        : L"northern";
    char *m = WideToUtf8(model);

    BufAddStr(&b, "{\"model\":\"");
    BufAddStr(&b, m ? m : "northern");
    BufAddStr(&b, "\",\"messages\":[{\"role\":\"system\",\"content\":\"");
    BufAddJsonEscaped(&b, ChatSystemPrompt());
    BufAddStr(&b, "\"}");
    if (extraSystem && extraSystem[0]) {
        BufAddStr(&b, ",{\"role\":\"system\",\"content\":\"");
        BufAddJsonEscaped(&b, extraSystem);
        BufAddStr(&b, "\"}");
    }

    int start = 0;
    size_t total = 0;
    for (int i = g_chatMsgCount - 1; i >= 0; i--) {
        size_t c = wcslen(g_chatMsgs[i].content);
        const WCHAR *im = wcsstr(g_chatMsgs[i].content, L"\n\n【图片】");
        if (im) c = (size_t)(im - g_chatMsgs[i].content);   /* 图片 dataURL 不占文字预算 */
        /* 最新这一条无论多长都要带上，否则用户发的长文会直接“消失” */
        if (i != g_chatMsgCount - 1 && total + c > 24000) { start = i + 1; break; }
        total += c;
        start = i;
    }
    /* 用户可调的「只带最近 N 条」上下文上限 */
    if (g_ctxLimit > 0 && g_chatMsgCount - g_ctxLimit > start)
        start = g_chatMsgCount - g_ctxLimit;
    for (int i = start; i < g_chatMsgCount; i++) {
        const WCHAR *content = g_chatMsgs[i].content;
        BOOL user = !wcscmp(g_chatMsgs[i].role, L"user");
        const WCHAR *img = user ? wcsstr(content, L"\n\n【图片】data:image/") : NULL;
        BufAddStr(&b, ",{\"role\":\"");
        BufAddStr(&b, user ? "user" : "assistant");
        if (img) {
            /* 多模态：文字 + 图片（dataURL 里只有 base64 安全字符，直接拼） */
            size_t textLen = (size_t)(img - content);
            WCHAR *txt = (WCHAR *)malloc((textLen + 1) * sizeof(WCHAR));
            if (!txt) continue;
            wmemcpy(txt, content, textLen);
            txt[textLen] = 0;
            BufAddStr(&b, "\",\"content\":[{\"type\":\"text\",\"text\":\"");
            BufAddJsonEscaped(&b, txt);
            BufAddStr(&b, "\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"");
            char *u = WideToUtf8(img + 6);          /* “\n\n【图片】” 共 6 个字 */
            if (u) {
                BufAddStr(&b, u);
                free(u);
            }
            BufAddStr(&b, "\"}}]}");
            free(txt);
        } else {
            BufAddStr(&b, "\",\"content\":\"");
            BufAddJsonEscaped(&b, content);
            BufAddStr(&b, "\"}");
        }
    }
    BufAddStr(&b, "],\"stream\":true,\"temperature\":0.85,\"max_tokens\":8192");
    if (g_toolsOn) {
        BufAddStr(&b,
            ",\"tools\":["
            "{\"type\":\"function\",\"function\":{\"name\":\"search_web\","
            "\"description\":\"用必应搜索实时信息，返回前几条结果的标题和摘要\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"搜索词\"}},\"required\":[\"query\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"fetch_url\","
            "\"description\":\"抓取一个网页的正文文字\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"read_file\","
            "\"description\":\"读取本机文件（文本/代码、PDF、DOCX、PPTX、XLSX）\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"list_dir\","
            "\"description\":\"列出目录里的文件\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"write_file\","
            "\"description\":\"把文字写入文件（只能写程序目录下的 outbox 文件夹）\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"open_url\","
            "\"description\":\"用系统默认浏览器打开网址\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"open_app\","
            "\"description\":\"启动一个本机程序或打开文件（走系统默认方式）\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"time_now\","
            "\"description\":\"获取本机当前日期和时间\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{}}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"turboget_download\","
            "\"description\":\"把链接交给 TurboGet 多连接下载（大文件更快）\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{"
            "\"url\":{\"type\":\"string\"},\"filename\":{\"type\":\"string\"},"
            "\"referer\":{\"type\":\"string\"}},\"required\":[\"url\"]}}},"
            "{\"type\":\"function\",\"function\":{\"name\":\"turboget_tasks\","
            "\"description\":\"查看 TurboGet 当前下载任务\","
            "\"parameters\":{\"type\":\"object\",\"properties\":{}}}}");
        /* MCP 发现的工具并进同一个 tools 数组 */
        if (g_mcpLockInit) {
            EnterCriticalSection(&g_mcpLock);
            for (int mi = 0; mi < g_mcpCount; mi++) {
                McpServer *ms = &g_mcp[mi];
                if (!ms->ready) continue;
                for (int ti = 0; ti < ms->toolCount; ti++) {
                    McpTool *mt = &ms->tools[ti];
                    char full[96];
                    McpFullName(ms, mt->name, full, sizeof(full));
                    BufAddStr(&b, ",{\"type\":\"function\",\"function\":{\"name\":\"");
                    BufAddStr(&b, full);
                    BufAddStr(&b, "\",\"description\":\"");
                    BufAddStr(&b, mt->desc && mt->desc[0] ? mt->desc : "MCP 工具");
                    BufAddStr(&b, "\",\"parameters\":");
                    BufAddStr(&b, mt->schema ? mt->schema : "{\"type\":\"object\",\"properties\":{}}");
                    BufAddStr(&b, "}}");
                }
            }
            LeaveCriticalSection(&g_mcpLock);
        }
        BufAddStr(&b, "]");
    }
    BufAddStr(&b, "}");

    free(m);
    return b.data;
}

static WCHAR *JsonStringValue(const char *body, const char *key, const char **end);

/* ---------------- 云端协议适配：OpenAI / Anthropic / Gemini ---------------- */
static int CloudProto(void)
{
    if (!g_cloudMode) return 0;
    if (g_protoSel >= 1 && g_protoSel <= 3) return g_protoSel - 1;
    if (wcsstr(g_cloudUrl, L"anthropic") || wcsstr(g_cloudUrl, L"/v1/messages")) return 1;
    if (wcsstr(g_cloudUrl, L"gemini") || wcsstr(g_cloudUrl, L"generativelanguage")) return 2;
    return 0;
}

static const WCHAR *CombineSystem(const WCHAR *extra, WCHAR **heap)
{
    *heap = NULL;
    if (!extra || !extra[0]) return ChatSystemPrompt();
    size_t cap = wcslen(ChatSystemPrompt()) + wcslen(extra) + 4;
    WCHAR *buf = (WCHAR *)malloc(cap * sizeof(WCHAR));
    if (!buf) return ChatSystemPrompt();
    StringCchPrintfW(buf, cap, L"%ls\n\n%ls", ChatSystemPrompt(), extra);
    *heap = buf;
    return buf;
}

/* dataURL → media type + base64 数据起点 */
static BOOL DataUrlParts(const WCHAR *url, WCHAR *media, int mcap, const WCHAR **b64)
{
    if (!url || wcsncmp(url, L"data:", 5)) return FALSE;
    const WCHAR *semi = wcschr(url + 5, L';');
    const WCHAR *comma = wcschr(url + 5, L',');
    if (!semi || !comma || semi > comma) return FALSE;
    size_t ml = (size_t)(semi - (url + 5));
    if (ml >= (size_t)mcap) ml = (size_t)mcap - 1;
    wmemcpy(media, url + 5, ml);
    media[ml] = 0;
    *b64 = comma + 1;
    return TRUE;
}

/* Anthropic/Gemini 的工具定义（原生 + MCP） */
static void BufAddToolDefsAnthropic(Buf *b)
{
    BufAddStr(b,
        ",\"tools\":["
        "{\"name\":\"search_web\",\"description\":\"用必应搜索实时信息\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}},"
        "{\"name\":\"fetch_url\",\"description\":\"抓取网页正文\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"read_file\",\"description\":\"读取本机文件\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}},"
        "{\"name\":\"list_dir\",\"description\":\"列出目录\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}},"
        "{\"name\":\"write_file\",\"description\":\"写文件（限 outbox）\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}},"
        "{\"name\":\"open_url\",\"description\":\"打开网址\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"open_app\",\"description\":\"启动程序\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}},"
        "{\"name\":\"time_now\",\"description\":\"本机时间\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{}}},"
        "{\"name\":\"turboget_download\",\"description\":\"把链接交给 TurboGet 多连接下载\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{"
        "\"url\":{\"type\":\"string\"},\"filename\":{\"type\":\"string\"},"
        "\"referer\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"turboget_tasks\",\"description\":\"查看 TurboGet 任务\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{}}}");
    if (g_mcpLockInit) {
        EnterCriticalSection(&g_mcpLock);
        for (int mi = 0; mi < g_mcpCount; mi++) {
            McpServer *ms = &g_mcp[mi];
            if (!ms->ready) continue;
            for (int ti = 0; ti < ms->toolCount; ti++) {
                McpTool *mt = &ms->tools[ti];
                char full[96];
                McpFullName(ms, mt->name, full, sizeof(full));
                BufAddStr(b, ",{\"name\":\"");
                BufAddStr(b, full);
                BufAddStr(b, "\",\"description\":\"");
                BufAddStr(b, mt->desc && mt->desc[0] ? mt->desc : "MCP");
                BufAddStr(b, "\",\"input_schema\":");
                BufAddStr(b, mt->schema ? mt->schema : "{\"type\":\"object\",\"properties\":{}}");
                BufAddStr(b, "}");
            }
        }
        LeaveCriticalSection(&g_mcpLock);
    }
    BufAddStr(b, "]");
}

static void BufAddToolDefsGemini(Buf *b)
{
    BufAddStr(b,
        ",\"tools\":[{\"functionDeclarations\":["
        "{\"name\":\"search_web\",\"description\":\"用必应搜索实时信息\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}},"
        "{\"name\":\"fetch_url\",\"description\":\"抓取网页正文\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"read_file\",\"description\":\"读取本机文件\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}},"
        "{\"name\":\"list_dir\",\"description\":\"列出目录\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}},"
        "{\"name\":\"write_file\",\"description\":\"写文件（限 outbox）\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}},"
        "{\"name\":\"open_url\",\"description\":\"打开网址\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"open_app\",\"description\":\"启动程序\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}},"
        "{\"name\":\"time_now\",\"description\":\"本机时间\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{}}},"
        "{\"name\":\"turboget_download\",\"description\":\"把链接交给 TurboGet 多连接下载\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{"
        "\"url\":{\"type\":\"string\"},\"filename\":{\"type\":\"string\"},"
        "\"referer\":{\"type\":\"string\"}},\"required\":[\"url\"]}},"
        "{\"name\":\"turboget_tasks\",\"description\":\"查看 TurboGet 任务\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{}}}");
    if (g_mcpLockInit) {
        EnterCriticalSection(&g_mcpLock);
        for (int mi = 0; mi < g_mcpCount; mi++) {
            McpServer *ms = &g_mcp[mi];
            if (!ms->ready) continue;
            for (int ti = 0; ti < ms->toolCount; ti++) {
                McpTool *mt = &ms->tools[ti];
                char full[96];
                McpFullName(ms, mt->name, full, sizeof(full));
                BufAddStr(b, ",{\"name\":\"");
                BufAddStr(b, full);
                BufAddStr(b, "\",\"description\":\"");
                BufAddStr(b, mt->desc && mt->desc[0] ? mt->desc : "MCP");
                BufAddStr(b, "\",\"parameters\":");
                BufAddStr(b, mt->schema ? mt->schema : "{\"type\":\"object\",\"properties\":{}}");
                BufAddStr(b, "}");
            }
        }
        LeaveCriticalSection(&g_mcpLock);
    }
    BufAddStr(b, "]}]");
}

/* 取要发给模型的历史范围（新的一条永远带上） */
static int HistStart(void)
{
    int start = 0;
    size_t total = 0;
    for (int i = g_chatMsgCount - 1; i >= 0; i--) {
        size_t c = wcslen(g_chatMsgs[i].content);
        const WCHAR *im = wcsstr(g_chatMsgs[i].content, L"\n\n【图片】");
        if (im) c = (size_t)(im - g_chatMsgs[i].content);
        if (i != g_chatMsgCount - 1 && total + c > 24000) { start = i + 1; break; }
        total += c;
        start = i;
    }
    if (g_ctxLimit > 0 && g_chatMsgCount - g_ctxLimit > start)
        start = g_chatMsgCount - g_ctxLimit;
    return start;
}

static char *BuildAnthropicJson(const WCHAR *extra)
{
    Buf b;
    BufInit(&b);
    if (!b.data) return NULL;
    WCHAR *sysHeap = NULL;
    const WCHAR *sys = CombineSystem(extra, &sysHeap);
    const WCHAR *model = g_cloudModel[0] ? g_cloudModel : L"claude-sonnet-4-5";
    char *m = WideToUtf8(model);
    BufAddStr(&b, "{\"model\":\"");
    BufAddStr(&b, m ? m : "claude-sonnet-4-5");
    BufAddStr(&b, "\",\"system\":\"");
    BufAddJsonEscaped(&b, sys);
    BufAddStr(&b, "\",\"temperature\":0.85,\"stream\":true,\"messages\":[");
    int start = HistStart();
    for (int i = start; i < g_chatMsgCount; i++) {
        const WCHAR *content = g_chatMsgs[i].content;
        BOOL user = !wcscmp(g_chatMsgs[i].role, L"user");
        const WCHAR *img = user ? wcsstr(content, L"\n\n【图片】data:image/") : NULL;
        BufAddStr(&b, i > start ? ",{\"role\":\"" : "{\"role\":\"");
        BufAddStr(&b, user ? "user" : "assistant");
        BufAddStr(&b, "\",\"content\":[{\"type\":\"text\",\"text\":\"");
        WCHAR *txtHeap = NULL;
        if (img) {
            size_t tl2 = (size_t)(img - content);
            txtHeap = (WCHAR *)malloc((tl2 + 1) * sizeof(WCHAR));
            if (txtHeap) { wmemcpy(txtHeap, content, tl2); txtHeap[tl2] = 0; }
        }
        BufAddJsonEscaped(&b, txtHeap ? txtHeap : content);
        BufAddStr(&b, "\"}");
        if (img) {
            WCHAR media[64];
            const WCHAR *b64 = NULL;
            if (DataUrlParts(img + 6, media, 64, &b64)) {
                char *mu = WideToUtf8(media);
                char *du = WideToUtf8(b64);
                BufAddStr(&b, ",{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"");
                BufAddStr(&b, mu ? mu : "image/jpeg");
                BufAddStr(&b, "\",\"data\":\"");
                if (du) BufAddStr(&b, du);
                BufAddStr(&b, "\"}}");
                free(mu);
                free(du);
            }
            free(txtHeap);
        }
        BufAddStr(&b, "]}");
    }
    BufAddStr(&b, "],\"max_tokens\":8192");
    if (g_toolsOn) BufAddToolDefsAnthropic(&b);
    BufAddStr(&b, "}");
    free(m);
    free(sysHeap);
    return b.data;
}

static char *BuildGeminiJson(const WCHAR *extra)
{
    Buf b;
    BufInit(&b);
    if (!b.data) return NULL;
    WCHAR *sysHeap = NULL;
    const WCHAR *sys = CombineSystem(extra, &sysHeap);
    BufAddStr(&b, "{\"systemInstruction\":{\"parts\":[{\"text\":\"");
    BufAddJsonEscaped(&b, sys);
    BufAddStr(&b, "\"}]},\"contents\":[");
    int start = HistStart();
    for (int i = start; i < g_chatMsgCount; i++) {
        const WCHAR *content = g_chatMsgs[i].content;
        BOOL user = !wcscmp(g_chatMsgs[i].role, L"user");
        const WCHAR *img = user ? wcsstr(content, L"\n\n【图片】data:image/") : NULL;
        BufAddStr(&b, i > start ? ",{\"role\":\"" : "{\"role\":\"");
        BufAddStr(&b, user ? "user" : "model");
        BufAddStr(&b, "\",\"parts\":[{\"text\":\"");
        WCHAR *txtHeap = NULL;
        if (img) {
            size_t tl2 = (size_t)(img - content);
            txtHeap = (WCHAR *)malloc((tl2 + 1) * sizeof(WCHAR));
            if (txtHeap) { wmemcpy(txtHeap, content, tl2); txtHeap[tl2] = 0; }
        }
        BufAddJsonEscaped(&b, txtHeap ? txtHeap : content);
        BufAddStr(&b, "\"}");
        if (img) {
            WCHAR media[64];
            const WCHAR *b64 = NULL;
            if (DataUrlParts(img + 6, media, 64, &b64)) {
                char *mu = WideToUtf8(media);
                char *du = WideToUtf8(b64);
                BufAddStr(&b, ",{\"inlineData\":{\"mimeType\":\"");
                BufAddStr(&b, mu ? mu : "image/jpeg");
                BufAddStr(&b, "\",\"data\":\"");
                if (du) BufAddStr(&b, du);
                BufAddStr(&b, "\"}}");
                free(mu);
                free(du);
            }
            free(txtHeap);
        }
        BufAddStr(&b, "]}");
    }
    BufAddStr(&b, "],\"generationConfig\":{\"temperature\":0.85,\"maxOutputTokens\":8192}");
    if (g_toolsOn) BufAddToolDefsGemini(&b);
    BufAddStr(&b, "}");
    free(sysHeap);
    return b.data;
}

static char *BuildRequestBody(const WCHAR *extra)
{
    int proto = CloudProto();
    if (proto == 1) return BuildAnthropicJson(extra);
    if (proto == 2) return BuildGeminiJson(extra);
    return BuildChatJsonEx(extra);
}

static WCHAR *ParseAnthropicContent(const char *body)
{
    const char *c = strstr(body, "\"content\"");
    if (!c) return NULL;
    return JsonStringValue(c, "\"text\"", NULL);
}

static WCHAR *ParseGeminiContent(const char *body)
{
    const char *c = strstr(body, "\"candidates\"");
    if (!c) return NULL;
    return JsonStringValue(c, "\"text\"", NULL);
}

static char *BuildChatJson(void) { return BuildRequestBody(NULL); }

/* ---------------- 联网搜索：必应 RSS（免密钥、国内直连） ---------------- */
static void UrlEncodeToBuf(const char *s, Buf *out)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            BufAdd(out, (const char *)&c, 1);
        } else if (c == ' ') {
            BufAddStr(out, "%20");
        } else {
            char e[3] = { '%', hex[c >> 4], hex[c & 15] };
            BufAdd(out, e, 3);
        }
    }
}

/* 只做“变短”的替换（实体解码都是变短），长替换直接跳过，免得原地越界 */
static void WideReplaceShrink(WCHAR *s, const WCHAR *from, const WCHAR *to)
{
    size_t fl = wcslen(from), tl = wcslen(to);
    if (!fl || tl > fl) return;
    WCHAR *p = s;
    while ((p = wcsstr(p, from)) != NULL) {
        size_t rest = wcslen(p + fl) + 1;
        memmove(p + tl, p + fl, rest * sizeof(WCHAR));
        memcpy(p, to, tl * sizeof(WCHAR));
        p += tl;
    }
}

static void RssTextClean(WCHAR *s)
{
    WideReplaceShrink(s, L"<![CDATA[", L"");
    WideReplaceShrink(s, L"]]>", L"");
    WideReplaceShrink(s, L"&lt;", L"<");
    WideReplaceShrink(s, L"&gt;", L">");
    WideReplaceShrink(s, L"&quot;", L"\"");
    WideReplaceShrink(s, L"&apos;", L"'");
    WideReplaceShrink(s, L"&#39;", L"'");
    WideReplaceShrink(s, L"&nbsp;", L" ");
    WideReplaceShrink(s, L"&amp;", L"&");
    WCHAR *r = s, *w = s;
    int inTag = 0;
    for (; *r; r++) {
        if (*r == L'<') inTag = 1;
        else if (*r == L'>') inTag = 0;
        else if (!inTag) *w++ = *r;
    }
    *w = 0;
}

/* 在 limit 之前找 <begin>…<end>，转宽字符并清掉标签/实体 */
static WCHAR *RssFieldToWide(const char *body, const char *begin, const char *end,
                             const char *limit)
{
    const char *p = strstr(body, begin);
    if (!p || (limit && p > limit)) return NULL;
    p += strlen(begin);
    const char *e = strstr(p, end);
    if (!e || (limit && e > limit)) return NULL;
    size_t n = (size_t)(e - p);
    if (n > 4000) n = 4000;
    char *tmp = (char *)malloc(n + 1);
    if (!tmp) return NULL;
    memcpy(tmp, p, n);
    tmp[n] = 0;
    WCHAR *w = Utf8ToWide(tmp);
    free(tmp);
    if (w) RssTextClean(w);
    return w;
}

/* 返回拼好的「第 1 条 …」清单；失败/没结果返回 NULL */
static void HtmlToText(WCHAR *s);   /* 后面定义：网页 → 纯文字 */

static WCHAR *WebSearchContext(const WCHAR *query)
{
    char *u8 = WideToUtf8(query);
    if (!u8) return NULL;
    Buf enc;
    BufInit(&enc);
    UrlEncodeToBuf(u8, &enc);
    free(u8);
    if (!enc.data || !enc.len) { BufFree(&enc); return NULL; }

    char *pathA = (char *)malloc(enc.len + 96);
    if (!pathA) { BufFree(&enc); return NULL; }
    sprintf(pathA, "/search?q=%s&format=rss&mkt=zh-CN&setlang=zh-CN", enc.data);
    BufFree(&enc);

    WCHAR *pathW = Utf8ToWide(pathA);
    free(pathA);
    if (!pathW) return NULL;

    WCHAR url[1024];
    StringCchPrintfW(url, 1024, L"https://cn.bing.com%ls", pathW);
    free(pathW);

    Buf body;
    BufInit(&body);
    DWORD status = 0;
    BOOL ok = HttpGetToBuf(url, NULL, &body, &status);

    WCHAR *ctx = NULL;
    WCHAR *topLinks[2] = { NULL, NULL };
    if (ok && body.data && strstr(body.data, "<item>")) {
        ctx = (WCHAR *)malloc(16384 * sizeof(WCHAR));
        if (ctx) {
            ctx[0] = 0;
            int got = 0;
            const char *p = body.data;
            while (got < 5) {
                const char *it = strstr(p, "<item>");
                if (!it) break;
                const char *ie = strstr(it, "</item>");
                if (!ie) break;
                WCHAR *title = RssFieldToWide(it, "<title>", "</title>", ie);
                WCHAR *link = RssFieldToWide(it, "<link>", "</link>", ie);
                WCHAR *desc = RssFieldToWide(it, "<description>", "</description>", ie);
                if (title && title[0]) {
                    if (wcslen(title) > 120) title[120] = 0;
                    if (desc && wcslen(desc) > 320) desc[320] = 0;
                    if (link && wcslen(link) > 300) link[300] = 0;
                    StringCchPrintfW(ctx + wcslen(ctx), 16384 - wcslen(ctx),
                                     L"[%d] %ls\n", got + 1, title);
                    if (link && link[0]) {
                        StringCchPrintfW(ctx + wcslen(ctx), 16384 - wcslen(ctx),
                                         L"    来源：%ls\n", link);
                        if (got < 2) topLinks[got] = _wcsdup(link);
                    }
                    if (desc && desc[0])
                        StringCchPrintfW(ctx + wcslen(ctx), 16384 - wcslen(ctx),
                                         L"    摘要：%ls\n", desc);
                    got++;
                }
                free(title);
                free(link);
                free(desc);
                p = ie + 7;
            }
            if (!got) { free(ctx); ctx = NULL; }
            /* 摘要不够用：把前两条结果的正文抓一段回来（和消息里带链接同一个解析器） */
            if (ctx && got > 0) {
                for (int k = 0; k < 2 && k < got; k++) {
                    if (!topLinks[k]) continue;
                    Buf pb;
                    BufInit(&pb);
                    DWORD pst = 0;
                    if (HttpGetToBuf(topLinks[k], NULL, &pb, &pst) && pb.data && pb.data[0]) {
                        WCHAR *pw = Utf8ToWide(pb.data);
                        if (pw) {
                            HtmlToText(pw);
                            if (wcslen(pw) > 4000) pw[4000] = 0;
                            if (pw[0])
                                StringCchPrintfW(ctx + wcslen(ctx), 16384 - wcslen(ctx),
                                                 L"\n[第 %d 条正文摘录] %ls\n%ls\n",
                                                 k + 1, topLinks[k], pw);
                            free(pw);
                        }
                    }
                    BufFree(&pb);
                }
            }
        }
    }
    for (int k = 0; k < 2; k++) free(topLinks[k]);
    BufFree(&body);
    return ctx;
}

/* ---------------- 消息里的网页链接：抓正文 ---------------- */
static BOOL HasHttpUrl(const WCHAR *s)
{
    return s && (wcsstr(s, L"http://") != NULL || wcsstr(s, L"https://") != NULL);
}

static void HtmlToText(WCHAR *s)
{
    for (;;) {
        WCHAR *a = wcsstr(s, L"<script");
        if (!a) break;
        WCHAR *b = wcsstr(a, L"</script");
        if (!b) { *a = 0; break; }
        b = wcschr(b, L'>');
        if (!b) { *a = 0; break; }
        memmove(a, b + 1, (wcslen(b + 1) + 1) * sizeof(WCHAR));
    }
    for (;;) {
        WCHAR *a = wcsstr(s, L"<style");
        if (!a) break;
        WCHAR *b = wcsstr(a, L"</style");
        if (!b) { *a = 0; break; }
        b = wcschr(b, L'>');
        if (!b) { *a = 0; break; }
        memmove(a, b + 1, (wcslen(b + 1) + 1) * sizeof(WCHAR));
    }
    WideReplaceShrink(s, L"</p>", L"\n");
    WideReplaceShrink(s, L"</div>", L"\n");
    WideReplaceShrink(s, L"</li>", L"\n");
    WideReplaceShrink(s, L"</tr>", L"\n");
    WideReplaceShrink(s, L"</h1>", L"\n");
    WideReplaceShrink(s, L"</h2>", L"\n");
    WideReplaceShrink(s, L"</h3>", L"\n");
    WideReplaceShrink(s, L"<br>", L"\n");
    WideReplaceShrink(s, L"<br/>", L"\n");
    WideReplaceShrink(s, L"<br />", L"\n");
    RssTextClean(s);
    WCHAR *r = s, *w = s;
    int nl = 0;
    for (; *r; r++) {
        if (*r == L'\n') {
            if (nl >= 2) continue;
            nl++;
        } else if (*r != L' ' && *r != L'\t' && *r != L'\r') {
            nl = 0;
        }
        *w++ = *r;
    }
    *w = 0;
}

/* 把消息里前两个 http(s) 链接的正文摘录追加到 out */
static void AppendUrlPages(const WCHAR *query, WCHAR *out, size_t cap)
{
    int fetched = 0;
    const WCHAR *p = query;
    while (fetched < 2) {
        const WCHAR *h = wcsstr(p, L"http");
        if (!h) break;
        BOOL okScheme = FALSE;
        if (!wcsncmp(h, L"https://", 8)) okScheme = TRUE;
        else if (!wcsncmp(h, L"http://", 7)) okScheme = TRUE;
        if (!okScheme) { p = h + 4; continue; }
        WCHAR url[512];
        size_t n = 0;
        while (h[n] && n < 500 && h[n] != L' ' && h[n] != L'\n' && h[n] != L'\r' &&
               h[n] != L'，' && h[n] != L'。' && h[n] != L'）' && h[n] != L')' &&
               h[n] != L'"' && h[n] != L'“' && h[n] != L'”') {
            url[n] = h[n];
            n++;
        }
        url[n] = 0;
        p = h + (n ? n : 4);
        if (n < 10) continue;

        Buf body;
        BufInit(&body);
        DWORD st = 0;
        if (HttpGetToBuf(url, NULL, &body, &st) && body.data && body.data[0]) {
            WCHAR *w = Utf8ToWide(body.data);
            if (w) {
                HtmlToText(w);
                if (wcslen(w) > 6000) w[6000] = 0;
                if (w[0]) {
                    StringCchPrintfW(out + wcslen(out), cap - wcslen(out),
                                     L"\n来源链接：%ls\n正文摘录：\n%ls\n", url, w);
                    fetched++;
                }
                free(w);
            }
        }
        BufFree(&body);
    }
}

static void BufAddUtf8(Buf *b, unsigned cp)
{
    char t[4];
    if (cp < 0x80) {
        t[0] = (char)cp;
        BufAdd(b, t, 1);
    } else if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        BufAdd(b, t, 2);
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        BufAdd(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        BufAdd(b, t, 4);
    }
}

static int Hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        v <<= 4;
        char c = p[i];
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

/* 解一段 JSON 字符串：in 指向开引号后的第一个字符，*end 带回闭引号之后的位置 */
static WCHAR *DecodeJsonString(const char *in, const char **end)
{
    const char *p = in;
    Buf u;
    BufInit(&u);
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': BufAddStr(&u, "\n"); p++; break;
            case 'r': BufAddStr(&u, "\r"); p++; break;
            case 't': BufAddStr(&u, "\t"); p++; break;
            case 'b': BufAddStr(&u, "\b"); p++; break;
            case 'f': BufAddStr(&u, "\f"); p++; break;
            case '"': BufAddStr(&u, "\""); p++; break;
            case '\\': BufAddStr(&u, "\\"); p++; break;
            case '/': BufAddStr(&u, "/"); p++; break;
            case 'u': {
                p++;
                int cp = Hex4(p);
                if (cp < 0) { p++; break; }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    int lo = Hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                BufAddUtf8(&u, (unsigned)cp);
                break;
            }
            default: p++; break;
            }
        } else {
            BufAdd(&u, p, 1);
            p++;
        }
    }
    if (end) *end = *p ? p + 1 : p;
    WCHAR *w = Utf8ToWide(u.data ? u.data : "");
    BufFree(&u);
    return w;
}

/* body 里找某个 key 的字符串值；key 要连引号一起写全，如 "\"content\"" */
static WCHAR *JsonStringValue(const char *body, const char *key, const char **end)
{
    const char *p = strstr(body, key);
    if (!p) return NULL;
    p = strchr(p, ':');
    if (!p) return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return NULL;
    return DecodeJsonString(p + 1, end);
}

static WCHAR *ParseChatContent(const char *body)
{
    if (!body) return NULL;
    const char *msg = strstr(body, "\"message\"");
    return JsonStringValue(msg ? msg : body, "\"content\"", NULL);
}

/* 流式响应的一行 data: {...}，只认 delta 里的 content */
static WCHAR *SseDeltaContent(const char *line)
{
    const char *scope = strstr(line, "\"delta\"");
    if (!scope) return NULL;
    const char *hit = strstr(scope, "\"content\"");
    if (!hit || hit - scope > 400) return NULL;
    return JsonStringValue(hit, "\"content\"", NULL);
}

typedef struct {
    char *json;
    BOOL cloud;
    WCHAR host[256];
    WCHAR path[512];
    WCHAR key[512];
    int port;
    BOOL https;
    WCHAR session[64];
    ChatJob *job;
} ChatReq;

static BOOL ReqStopped(const ChatReq *req)
{
    if (req && req->job) return req->job->stop != 0;
    return g_chatStop;
}
typedef struct {
    BOOL ok;
    WCHAR *text;
    BOOL streamed;
    BOOL truncated;
    BOOL stopped;
    WCHAR session[64];
    int toolN;                          /* 本轮模型要求的工具调用（最多 4 个） */
    WCHAR *toolId[4];
    WCHAR *toolName[4];
    char *toolArgs[4];
} ChatReply;

/* ---- 流式响应（SSE）的小状态机：边收边把增量丢给界面 ---- */
typedef struct {
    BOOL sawSse;
    BOOL done;
    Buf acc;        /* 已经拼好的完整回答（UTF-8） */
    Buf pending;    /* 还没发给界面的增量 */
    Buf *raw;       /* 非流式回退时累积的原始响应 */
    DWORD lastFlush;
    WCHAR session[64];
    int toolN;
    WCHAR toolId[4][80];
    WCHAR toolName[4][64];
    Buf toolArgs[4];
    BOOL sawReasoning;
    BOOL reasoningShown;
    BOOL contentShown;
    int lastTool;
} SseState;

typedef struct {
    WCHAR session[64];
    WCHAR text[1];
} ChatDeltaMsg;

static void SseFlush(SseState *st)
{
    if (!st->pending.len) return;
    char *tmp = (char *)malloc(st->pending.len + 1);
    if (!tmp) { st->pending.len = 0; return; }
    memcpy(tmp, st->pending.data, st->pending.len);
    tmp[st->pending.len] = 0;
    st->pending.len = 0;
    WCHAR *w = Utf8ToWide(tmp);
    free(tmp);
    if (!w) return;
    size_t n = wcslen(w);
    ChatDeltaMsg *dm = (ChatDeltaMsg *)malloc(sizeof(ChatDeltaMsg) + n * sizeof(WCHAR));
    if (!dm) { free(w); return; }
    StringCchCopyW(dm->session, 64, st->session);
    wmemcpy(dm->text, w, n + 1);
    free(w);
    if (g_chatWnd && IsWindow(g_chatWnd))
        PostMessageW(g_chatWnd, WM_APP_CHAT_DELTA, 0, (LPARAM)dm);
    else
        free(dm);
    st->lastFlush = GetTickCount();
}

/* 流式里的 tool_calls 增量：id/name 只在第一块出现，arguments 分多块拼起来 */
static void SseDeltaToolCalls(const char *line, SseState *st)
{
    const char *scope = strstr(line, "\"tool_calls\"");
    if (!scope) return;
    int idx = 0;
    const char *ip = strstr(scope, "\"index\"");
    if (ip) {
        const char *colon = strchr(ip + 7, ':');
        if (colon) idx = atoi(colon + 1);
    }
    if (idx < 0 || idx >= 4) return;

    WCHAR *id = JsonStringValue(scope, "\"id\"", NULL);
    if (id && id[0]) StringCchCopyW(st->toolId[idx], 80, id);
    free(id);
    WCHAR *name = JsonStringValue(scope, "\"name\"", NULL);
    if (name && name[0]) StringCchCopyW(st->toolName[idx], 64, name);
    free(name);
    WCHAR *args = JsonStringValue(scope, "\"arguments\"", NULL);
    if (args && args[0]) {
        char *u = WideToUtf8(args);
        if (u) {
            BufAddStr(&st->toolArgs[idx], u);
            free(u);
        }
    }
    free(args);
    if (idx + 1 > st->toolN) st->toolN = idx + 1;
}

/* Anthropic 的 SSE：content_block_delta 里取 text_delta，message_stop 结束 */
static void AnthropicSse(const char *p, SseState *st)
{
    if (strstr(p, "\"message_stop\"")) { st->done = TRUE; return; }
    if (strstr(p, "\"content_block_start\"") && strstr(p, "\"tool_use\"")) {
        if (st->toolN < 4) {
            int idx = st->toolN++;
            WCHAR *id = JsonStringValue(p, "\"id\"", NULL);
            if (id) { StringCchCopyW(st->toolId[idx], 80, id); free(id); }
            WCHAR *nm = JsonStringValue(p, "\"name\"", NULL);
            if (nm) { StringCchCopyW(st->toolName[idx], 64, nm); free(nm); }
            st->lastTool = idx;
        }
        return;
    }
    if (strstr(p, "\"input_json_delta\"")) {
        if (st->lastTool >= 0 && st->lastTool < 4) {
            WCHAR *part = JsonStringValue(p, "\"partial_json\"", NULL);
            if (part) {
                char *u = WideToUtf8(part);
                if (u) { BufAddStr(&st->toolArgs[st->lastTool], u); free(u); }
                free(part);
            }
        }
        return;
    }
    if (!strstr(p, "\"content_block_delta\"")) return;
    WCHAR *d = JsonStringValue(p, "\"text\"", NULL);
    if (!d) return;
    char *u = WideToUtf8(d);
    free(d);
    if (u && u[0]) {
        BufAddStr(&st->acc, u);
        BufAddStr(&st->pending, u);
    }
    free(u);
}

/* Gemini 的 SSE：candidates[].content.parts[].text */
static void GeminiSse(const char *p, SseState *st)
{
    if (!strstr(p, "\"candidates\"")) return;
    const char *fc = strstr(p, "\"functionCall\"");
    if (fc) {
        WCHAR *nm = JsonStringValue(fc, "\"name\"", NULL);
        if (nm && st->toolN < 4) {
            int idx = st->toolN++;
            StringCchCopyW(st->toolName[idx], 64, nm);
            const char *a = strstr(fc, "\"args\"");
            if (a) {
                a = strchr(a, '{');
                if (a) {
                    const char *e = McpObjectEnd(a);
                    if (e) BufAdd(&st->toolArgs[idx], a, (size_t)(e - a + 1));
                }
            }
            st->lastTool = idx;
        }
        free(nm);
        return;
    }
    WCHAR *d = JsonStringValue(p, "\"text\"", NULL);
    if (!d) return;
    char *u = WideToUtf8(d);
    free(d);
    if (u && u[0]) {
        BufAddStr(&st->acc, u);
        BufAddStr(&st->pending, u);
    }
    free(u);
}

static void SseLine(SseState *st, const char *raw)
{
    const char *s = raw;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (strncmp(s, "data:", 5) != 0) {
        /* 不是 SSE 行：留着给“服务器不认 stream”的整段回退解析 */
        if (!st->sawSse && st->raw) { BufAddStr(st->raw, s); BufAddStr(st->raw, "\n"); }
        return;
    }
    st->sawSse = TRUE;
    const char *p = s + 5;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] == '[' && p[1] == 'D') { st->done = TRUE; return; }   /* [DONE] */

    int proto = CloudProto();
    if (proto == 1) { AnthropicSse(p, st); return; }
    if (proto == 2) { GeminiSse(p, st); return; }

    /* 推理模型（R1/qwen 等）的思考增量：不显示，只把状态改一下 */
    if (strstr(p, "\"reasoning_content\"")) {
        st->sawReasoning = TRUE;
        return;
    }

    SseDeltaToolCalls(p, st);

    WCHAR *d = SseDeltaContent(p);
    if (!d) return;
    char *u = WideToUtf8(d);
    free(d);
    if (u && u[0]) {
        BufAddStr(&st->acc, u);
        BufAddStr(&st->pending, u);
    }
    free(u);
}

void ChatStopGeneration(void)
{
#ifdef NORTHERN_WEB_UI
    ChatJob *j = JobFind(g_chatSession);
    if (j) InterlockedExchange(&j->stop, 1);
#else
    if (g_chatBusy) g_chatStop = TRUE;
#endif
}

/* ---------------- TurboGet 联动：走它的本地控制 API ---------------- */
static WCHAR g_tgUrl[256] = L"http://127.0.0.1:8765";
static WCHAR g_tgToken[128] = L"";
static WCHAR g_tgExe[MAX_PATH] = L"";

static void LoadTurboGetConfig(void)
{
    WCHAR path[MAX_PATH], dir[MAX_PATH];
    StringCchPrintfW(dir, MAX_PATH, L"%ls\\data", g_appDir);
    CreateDirectoryW(dir, NULL);
    StringCchPrintfW(path, MAX_PATH, L"%ls\\turboget.txt", dir);
    DWORD n = 0;
    char *raw = ReadAllBytes(path, &n);
    if (!raw) {
        WCHAR cand[MAX_PATH];
        StringCchPrintfW(cand, MAX_PATH, L"%ls\\..\\TurboGet\\turboget-gui.exe", g_appDir);
        BOOL has = GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES;
        char *u8 = has ? WideToUtf8(cand) : NULL;
        char def[1024];
        _snprintf(def, sizeof(def),
            "# TurboGet 本地控制接口（TurboGet 设置里启用 API，默认端口 8765）\n"
            "url=http://127.0.0.1:8765\n"
            "token=\n"
            "exe=%s\n", u8 ? u8 : "");
        def[sizeof(def) - 1] = 0;
        free(u8);
        WriteAllBytes(path, def, strlen(def));
        raw = _strdup(def);
        if (!raw) return;
        n = (DWORD)strlen(def);
    }
    char *line = raw;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (*p && *p != '#') {
            char *eq = strchr(p, '=');
            if (eq) {
                *eq = 0;
                char *val = eq + 1;
                while (*val == ' ' || *val == '\t') val++;
                char *e = val + strlen(val);
                while (e > val && (e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
                WCHAR *wv = Utf8ToWide(val);
                if (wv) {
                    if (!strcmp(p, "url") && wv[0]) StringCchCopyW(g_tgUrl, 256, wv);
                    else if (!strcmp(p, "token")) StringCchCopyW(g_tgToken, 128, wv);
                    else if (!strcmp(p, "exe")) StringCchCopyW(g_tgExe, MAX_PATH, wv);
                    free(wv);
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(raw);
}

/* TurboGet 链接可能很长，单独一个大路径缓冲的 GET */
static BOOL TgHttpGet(const WCHAR *url, Buf *out, DWORD *statusOut)
{
    WCHAR host[256], path[4096];
    int port = 0;
    BOOL tls = FALSE;
    if (!ParseEndpoint(url, host, 256, &port, &tls, path, 4096)) return FALSE;
    BOOL ok = FALSE;
    HINTERNET ses = WinHttpOpen(L"Northern/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return FALSE;
    WinHttpSetTimeouts(ses, 5000, 5000, 5000, 20000);
    HINTERNET con = WinHttpConnect(ses, host, (INTERNET_PORT)port, 0);
    HINTERNET rq = NULL;
    if (con)
        rq = WinHttpOpenRequest(con, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0);
    if (rq) {
        if (WinHttpSendRequest(rq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) &&
            WinHttpReceiveResponse(rq, NULL)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(rq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            if (statusOut) *statusOut = status;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(rq, &avail) || avail == 0) break;
                char *tmp = (char *)malloc(avail + 1);
                if (!tmp) break;
                DWORD got = 0;
                if (!WinHttpReadData(rq, tmp, avail, &got) || got == 0) { free(tmp); break; }
                BufAdd(out, tmp, got);
                free(tmp);
            }
            ok = (status == 200);
        }
    }
    if (rq) WinHttpCloseHandle(rq);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

static BOOL TgPing(void)
{
    WCHAR url[512];
    if (g_tgToken[0])
        StringCchPrintfW(url, 512, L"%ls/api/ping?token=%ls", g_tgUrl, g_tgToken);
    else
        StringCchPrintfW(url, 512, L"%ls/api/ping", g_tgUrl);
    Buf b;
    BufInit(&b);
    DWORD st = 0;
    BOOL ok = TgHttpGet(url, &b, &st) && st == 200;
    BufFree(&b);
    return ok;
}

static BOOL TgEnsureRunning(void)
{
    if (TgPing()) return TRUE;
#ifdef NORTHERN_TEST_HOOKS
    return FALSE;
#else
    if (g_tgExe[0] && GetFileAttributesW(g_tgExe) != INVALID_FILE_ATTRIBUTES) {
        ShellExecuteW(NULL, L"open", g_tgExe, NULL, NULL, SW_SHOWNORMAL);
        for (int i = 0; i < 12; i++) {
            Sleep(500);
            if (TgPing()) return TRUE;
        }
    }
    return FALSE;
#endif
}

/* 提交下载；filename/referer 可为 NULL */
static WCHAR *TgDownload(const WCHAR *urlIn, const WCHAR *filename, const WCHAR *referer)
{
    if (!urlIn || (wcsncmp(urlIn, L"http://", 7) && wcsncmp(urlIn, L"https://", 8)))
        return _wcsdup(L"只支持 http(s) 链接。");
    if (!TgEnsureRunning())
        return _wcsdup(L"TurboGet 没在运行：在 TurboGet 设置里启用本地 API，或检查 data\\turboget.txt 的 exe 路径。");

    Buf path;
    BufInit(&path);
    BufAddStr(&path, "/api/download?url=");
    char *u8 = WideToUtf8(urlIn);
    if (!u8) { BufFree(&path); return _wcsdup(L"链接编码失败。"); }
    Buf enc;
    BufInit(&enc);
    UrlEncodeToBuf(u8, &enc);
    free(u8);
    if (enc.data) BufAddStr(&path, enc.data);
    BufFree(&enc);
    if (filename && filename[0]) {
        char *f8 = WideToUtf8(filename);
        if (f8) {
            Buf e2;
            BufInit(&e2);
            UrlEncodeToBuf(f8, &e2);
            if (e2.data) { BufAddStr(&path, "&output="); BufAddStr(&path, e2.data); }
            BufFree(&e2);
            free(f8);
        }
    }
    if (referer && referer[0]) {
        char *r8 = WideToUtf8(referer);
        if (r8) {
            char hdr[1200];
            _snprintf(hdr, sizeof(hdr), "Referer: %s", r8);
            hdr[sizeof(hdr) - 1] = 0;
            Buf e3;
            BufInit(&e3);
            UrlEncodeToBuf(hdr, &e3);
            if (e3.data) { BufAddStr(&path, "&header="); BufAddStr(&path, e3.data); }
            BufFree(&e3);
            free(r8);
        }
    }
    if (g_tgToken[0]) {
        char *t8 = WideToUtf8(g_tgToken);
        if (t8) {
            Buf e4;
            BufInit(&e4);
            UrlEncodeToBuf(t8, &e4);
            if (e4.data) { BufAddStr(&path, "&token="); BufAddStr(&path, e4.data); }
            BufFree(&e4);
            free(t8);
        }
    }
    WCHAR full[4096];
    if (!path.data) { BufFree(&path); return _wcsdup(L"内部错误。"); }
    WCHAR *pw = Utf8ToWide(path.data);
    BufFree(&path);
    if (!pw) return _wcsdup(L"内部错误。");
    StringCchPrintfW(full, 4096, L"%ls%ls", g_tgUrl, pw);
    free(pw);

    Buf body;
    BufInit(&body);
    DWORD st = 0;
    BOOL ok = TgHttpGet(full, &body, &st);
    WCHAR *out = NULL;
    if (ok && body.data && strstr(body.data, "\"ok\":true")) {
        const char *idp = strstr(body.data, "\"id\":");
        int id = idp ? atoi(idp + 5) : 0;
        WCHAR msg[160];
        StringCchPrintfW(msg, 160, L"已在 TurboGet 建立下载任务 #%d（多连接分段）。", id);
        out = _wcsdup(msg);
    } else if (body.data) {
        WCHAR *wh = Utf8ToWide(body.data);
        WCHAR msg[320];
        StringCchPrintfW(msg, 320, L"TurboGet 返回错误（HTTP %lu）：%ls",
                         st, wh ? wh : L"");
        free(wh);
        if (wcslen(msg) > 300) msg[300] = 0;
        out = _wcsdup(msg);
    } else {
        out = _wcsdup(L"连不上 TurboGet 的本地 API。");
    }
    BufFree(&body);
    return out;
}

static WCHAR *TgTasks(void)
{
    if (!TgEnsureRunning()) return _wcsdup(L"TurboGet 没在运行。");
    WCHAR url[512];
    if (g_tgToken[0])
        StringCchPrintfW(url, 512, L"%ls/api/tasks?token=%ls", g_tgUrl, g_tgToken);
    else
        StringCchPrintfW(url, 512, L"%ls/api/tasks", g_tgUrl);
    Buf b;
    BufInit(&b);
    DWORD st = 0;
    BOOL ok = TgHttpGet(url, &b, &st);
    WCHAR *out = NULL;
    if (ok && b.data) {
        out = Utf8ToWide(b.data);
        if (out && wcslen(out) > 3000) out[3000] = 0;
    }
    BufFree(&b);
    return out ? out : _wcsdup(L"拿不到 TurboGet 任务列表。");
}

/* ---------------- 工具调用（agent）：模型要工具，C 执行完再让它接着回答 ---------------- */
static WCHAR *ExtractDocxText(const WCHAR *path);
static WCHAR *ExtractPptxText(const WCHAR *path);
static WCHAR *ExtractXlsxText(const WCHAR *path);
static WCHAR *ExtractPdfText(const WCHAR *path);
static WCHAR *DecodeTextFile(const char *raw, DWORD n);

/* 简化版 JSON 字段读取（只认 "key":"字符串" 和 "key":数字），给工具参数用 */
static BOOL JsonFieldW(const WCHAR *json, const WCHAR *key, WCHAR *out, int cap)
{
    if (!json || !key || !out || cap <= 0) return FALSE;
    out[0] = 0;
    WCHAR pat[96];
    StringCchPrintfW(pat, 96, L"\"%ls\"", key);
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
        return n > 0;
    }
    int n = 0;
    while (*p && *p != L',' && *p != L'}' && n < cap - 1) out[n++] = *p++;
    out[n] = 0;
    return n > 0;
}

static WCHAR *AgentReadFileText(const WCHAR *path)
{
    const WCHAR *ext = wcsrchr(path, L'.');
    if (ext && !_wcsicmp(ext, L".docx")) return ExtractDocxText(path);
    if (ext && !_wcsicmp(ext, L".pptx")) return ExtractPptxText(path);
    if (ext && !_wcsicmp(ext, L".xlsx")) return ExtractXlsxText(path);
    if (ext && !_wcsicmp(ext, L".pdf")) return ExtractPdfText(path);
    DWORD n = 0;
    char *raw = ReadAllBytes(path, &n);
    if (!raw) return NULL;
    for (DWORD i = 0; i < n && i < 4096; i++) {
        if (!raw[i]) { free(raw); return NULL; }
    }
    if (n > 48000) n = 48000;
    WCHAR *w = DecodeTextFile(raw, n);
    free(raw);
    return w;
}

static WCHAR *AgentListDir(const WCHAR *path)
{
    WCHAR pat[MAX_PATH];
    StringCchPrintfW(pat, MAX_PATH, L"%ls\\*", path);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return _wcsdup(L"目录打不开。");
    WCHAR *out = (WCHAR *)malloc(7000 * sizeof(WCHAR));
    if (!out) { FindClose(h); return NULL; }
    out[0] = 0;
    int n = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        WCHAR line[MAX_PATH + 8];
        StringCchPrintfW(line, MAX_PATH + 8, L"%ls%ls\n", fd.cFileName,
                         (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? L"/" : L"");
        StringCchCatW(out, 7000, line);
        if (++n >= 200) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!out[0]) StringCchCopyW(out, 7000, L"（空目录）");
    return out;
}

static WCHAR *AgentRunTool(const WCHAR *name, const WCHAR *args)
{
    WCHAR a[1024] = L"";
    if (!wcscmp(name, L"time_now")) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        WCHAR *out = (WCHAR *)malloc(96 * sizeof(WCHAR));
        if (out)
            StringCchPrintfW(out, 96, L"%04d-%02d-%02d %02d:%02d:%02d",
                             (int)st.wYear, (int)st.wMonth, (int)st.wDay,
                             (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
        return out ? out : _wcsdup(L"");
    }
    if (!wcscmp(name, L"search_web")) {
        if (!JsonFieldW(args, L"query", a, 1024) || !a[0]) return _wcsdup(L"缺少 query。");
        WCHAR *items = WebSearchContext(a);
        if (!items) return _wcsdup(L"没有搜到结果（网络或服务不可用）。");
        if (wcslen(items) > 6000) items[6000] = 0;
        return items;
    }
    if (!wcscmp(name, L"fetch_url")) {
        if (!JsonFieldW(args, L"url", a, 1024) || !a[0]) return _wcsdup(L"缺少 url。");
        Buf body;
        BufInit(&body);
        DWORD stt = 0;
        BOOL got = HttpGetToBuf(a, NULL, &body, &stt) && body.data && body.data[0];
        WCHAR *w = got ? Utf8ToWide(body.data) : NULL;
        BufFree(&body);
        if (!w) return _wcsdup(L"抓取失败。");
        HtmlToText(w);
        if (wcslen(w) > 6000) w[6000] = 0;
        return w;
    }
    if (!wcscmp(name, L"read_file")) {
        if (!JsonFieldW(args, L"path", a, 1024) || !a[0]) return _wcsdup(L"缺少 path。");
        WCHAR *w = AgentReadFileText(a);
        if (!w) return _wcsdup(L"读不出来（文件不存在或格式不支持）。");
        if (wcslen(w) > 6000) w[6000] = 0;
        return w;
    }
    if (!wcscmp(name, L"list_dir")) {
        if (!JsonFieldW(args, L"path", a, 1024) || !a[0]) return _wcsdup(L"缺少 path。");
        return AgentListDir(a);
    }
    if (!wcscmp(name, L"write_file")) {
        WCHAR path[1024] = L"", content[8192] = L"";
        JsonFieldW(args, L"path", path, 1024);
        JsonFieldW(args, L"content", content, 8192);
        if (!path[0]) return _wcsdup(L"缺少 path。");
        WCHAR outbox[MAX_PATH];
        StringCchPrintfW(outbox, MAX_PATH, L"%ls\\outbox", g_appDir);
        CreateDirectoryW(outbox, NULL);
        if (_wcsnicmp(path, outbox, wcslen(outbox)) != 0)
            return _wcsdup(L"为了安全，只能写程序目录下的 outbox 文件夹。");
        char *u8 = WideToUtf8(content);
        if (!u8) return _wcsdup(L"写入失败。");
        BOOL saved = WriteAllBytes(path, u8, strlen(u8));
        free(u8);
        if (!saved) return _wcsdup(L"写入失败（路径不存在或没权限）。");
        WCHAR *out = (WCHAR *)malloc(1200 * sizeof(WCHAR));
        if (out) StringCchPrintfW(out, 1200, L"已写入：%ls", path);
        return out ? out : _wcsdup(L"已写入。");
    }
    if (!wcscmp(name, L"open_url") || !wcscmp(name, L"open_app")) {
        if (!JsonFieldW(args, wcscmp(name, L"open_url") ? L"url" : L"name", a, 1024) || !a[0])
            return _wcsdup(L"缺少参数。");
        if (!wcsstr(a, L"://") && wcschr(a, L'.') && !wcschr(a, L'\\') && !wcschr(a, L':')) {
            WCHAR tmp[1200];
            StringCchPrintfW(tmp, 1200, L"https://%ls", a);
            StringCchCopyW(a, 1024, tmp);
        }
#ifdef NORTHERN_TEST_HOOKS
        return _wcsdup(L"（测试模式）没有真正启动。");
#else
        HINSTANCE h = ShellExecuteW(NULL, L"open", a, NULL, NULL, SW_SHOWNORMAL);
        return _wcsdup((INT_PTR)h > 32 ? L"已交给系统打开。" : L"打开失败。");
#endif
    }
    if (!wcscmp(name, L"turboget_download")) {
        WCHAR u[2048] = L"", f[256] = L"", r[1024] = L"";
        JsonFieldW(args, L"url", u, 2048);
        JsonFieldW(args, L"filename", f, 256);
        JsonFieldW(args, L"referer", r, 1024);
        return TgDownload(u, f, r);
    }
    if (!wcscmp(name, L"turboget_tasks"))
        return TgTasks();
    if (!wcsncmp(name, L"mcp_", 4)) {
        char *full = WideToUtf8(name);
        if (!full) return _wcsdup(L"工具名不对。");
        WCHAR *r = McpCallTool(full, args);
        free(full);
        return r;
    }
    return _wcsdup(L"没有这个工具。");
}

/* 把工具往返消息插进请求的 messages 数组末尾 */
static char *ChatJsonWithTail(const char *base, const char *tail)
{
    if (!base) return NULL;
    if (!tail || !tail[0]) return _strdup(base);
    int proto = CloudProto();
    const char *mark = NULL;
    if (proto == 1) mark = strstr(base, "],\"max_tokens\"");
    else if (proto == 2) mark = strstr(base, "],\"generationConfig\"");
    if (!mark) mark = strstr(base, "],\"stream\"");
    if (!mark) return _strdup(base);
    size_t head = (size_t)(mark - base);
    size_t tl = strlen(tail);
    char *out = (char *)malloc(head + tl + strlen(mark) + 1);
    if (!out) return _strdup(base);
    memcpy(out, base, head);
    memcpy(out + head, tail, tl);
    strcpy(out + head + tl, mark);
    return out;
}

static void FreeReplyTools(ChatReply *rep)
{
    for (int i = 0; i < rep->toolN && i < 4; i++) {
        free(rep->toolId[i]);
        rep->toolId[i] = NULL;
        free(rep->toolName[i]);
        rep->toolName[i] = NULL;
        free(rep->toolArgs[i]);
        rep->toolArgs[i] = NULL;
    }
    rep->toolN = 0;
}

/* 把这一轮的工具调用和结果序列化，追加到下一次请求里 */
static void AppendToolExchange(Buf *tail, ChatReply *rep)
{
    int proto = CloudProto();
    if (proto == 1) {
        /* Anthropic：assistant tool_use 块 + user tool_result 块 */
        BufAddStr(tail, ",{\"role\":\"assistant\",\"content\":[");
        for (int i = 0; i < rep->toolN; i++) {
            WCHAR id[80];
            if (rep->toolId[i] && rep->toolId[i][0]) StringCchCopyW(id, 80, rep->toolId[i]);
            else StringCchPrintfW(id, 80, L"call_%d", i);
            BufAddStr(tail, i ? ",{" : "{");
            BufAddStr(tail, "\"type\":\"tool_use\",\"id\":\"");
            BufAddJsonEscaped(tail, id);
            BufAddStr(tail, "\",\"name\":\"");
            BufAddJsonEscaped(tail, rep->toolName[i] ? rep->toolName[i] : L"");
            BufAddStr(tail, "\",\"input\":");
            if (rep->toolArgs[i] && rep->toolArgs[i][0]) BufAddStr(tail, rep->toolArgs[i]);
            else BufAddStr(tail, "{}");
            BufAddStr(tail, "}");
        }
        BufAddStr(tail, "]}");
        BufAddStr(tail, ",{\"role\":\"user\",\"content\":[");
        for (int i = 0; i < rep->toolN; i++) {
            WCHAR id[80];
            if (rep->toolId[i] && rep->toolId[i][0]) StringCchCopyW(id, 80, rep->toolId[i]);
            else StringCchPrintfW(id, 80, L"call_%d", i);
            WCHAR *argsW = rep->toolArgs[i] ? Utf8ToWide(rep->toolArgs[i]) : NULL;
#ifdef NORTHERN_WEB_UI
            if (rep->toolName[i] && g_chatWnd && IsWindow(g_chatWnd)) {
                WCHAR statLine[160];
                StringCchPrintfW(statLine, 160, L"正在调用工具：%ls…", rep->toolName[i]);
                WebUiSetStat(statLine);
            }
#endif
            WCHAR *result = AgentRunTool(rep->toolName[i] ? rep->toolName[i] : L"",
                                         argsW ? argsW : L"{}");
            BufAddStr(tail, i ? ",{" : "{");
            BufAddStr(tail, "\"type\":\"tool_result\",\"tool_use_id\":\"");
            BufAddJsonEscaped(tail, id);
            BufAddStr(tail, "\",\"content\":\"");
            if (result) BufAddJsonEscaped(tail, result);
            BufAddStr(tail, "\"}");
            free(result);
            free(argsW);
        }
        BufAddStr(tail, "]}");
        return;
    }
    if (proto == 2) {
        /* Gemini：model functionCall + user functionResponse */
        BufAddStr(tail, ",{\"role\":\"model\",\"parts\":[");
        for (int i = 0; i < rep->toolN; i++) {
            BufAddStr(tail, i ? ",{" : "{");
            BufAddStr(tail, "\"functionCall\":{\"name\":\"");
            BufAddJsonEscaped(tail, rep->toolName[i] ? rep->toolName[i] : L"");
            BufAddStr(tail, "\",\"args\":");
            if (rep->toolArgs[i] && rep->toolArgs[i][0]) BufAddStr(tail, rep->toolArgs[i]);
            else BufAddStr(tail, "{}");
            BufAddStr(tail, "}}");
        }
        BufAddStr(tail, "]}");
        BufAddStr(tail, ",{\"role\":\"user\",\"parts\":[");
        for (int i = 0; i < rep->toolN; i++) {
            WCHAR *argsW = rep->toolArgs[i] ? Utf8ToWide(rep->toolArgs[i]) : NULL;
#ifdef NORTHERN_WEB_UI
            if (rep->toolName[i] && g_chatWnd && IsWindow(g_chatWnd)) {
                WCHAR statLine[160];
                StringCchPrintfW(statLine, 160, L"正在调用工具：%ls…", rep->toolName[i]);
                WebUiSetStat(statLine);
            }
#endif
            WCHAR *result = AgentRunTool(rep->toolName[i] ? rep->toolName[i] : L"",
                                         argsW ? argsW : L"{}");
            BufAddStr(tail, i ? ",{" : "{");
            BufAddStr(tail, "\"functionResponse\":{\"name\":\"");
            BufAddJsonEscaped(tail, rep->toolName[i] ? rep->toolName[i] : L"");
            BufAddStr(tail, "\",\"response\":{\"result\":\"");
            if (result) BufAddJsonEscaped(tail, result);
            BufAddStr(tail, "\"}}}");
            free(result);
            free(argsW);
        }
        BufAddStr(tail, "]}");
        return;
    }
    BufAddStr(tail, ",{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[");
    for (int i = 0; i < rep->toolN; i++) {
        WCHAR id[80];
        if (rep->toolId[i] && rep->toolId[i][0]) StringCchCopyW(id, 80, rep->toolId[i]);
        else StringCchPrintfW(id, 80, L"call_%d", i);
        WCHAR *argsW = rep->toolArgs[i] ? Utf8ToWide(rep->toolArgs[i]) : NULL;
        BufAddStr(tail, i ? ",{" : "{");
        BufAddStr(tail, "\"id\":\"");
        BufAddJsonEscaped(tail, id);
        BufAddStr(tail, "\",\"type\":\"function\",\"function\":{\"name\":\"");
        BufAddJsonEscaped(tail, rep->toolName[i] ? rep->toolName[i] : L"");
        BufAddStr(tail, "\",\"arguments\":\"");
        BufAddJsonEscaped(tail, argsW ? argsW : L"{}");
        BufAddStr(tail, "\"}}");
        free(argsW);
    }
    BufAddStr(tail, "]}");

    for (int i = 0; i < rep->toolN; i++) {
        WCHAR id[80];
        if (rep->toolId[i] && rep->toolId[i][0]) StringCchCopyW(id, 80, rep->toolId[i]);
        else StringCchPrintfW(id, 80, L"call_%d", i);
        WCHAR *argsW = rep->toolArgs[i] ? Utf8ToWide(rep->toolArgs[i]) : NULL;
#ifdef NORTHERN_WEB_UI
        if (rep->toolName[i] && g_chatWnd && IsWindow(g_chatWnd)) {
            WCHAR statLine[160];
            StringCchPrintfW(statLine, 160, L"正在调用工具：%ls…", rep->toolName[i]);
            WebUiSetStat(statLine);
        }
#endif
        WCHAR *result = AgentRunTool(rep->toolName[i] ? rep->toolName[i] : L"",
                                     argsW ? argsW : L"{}");
        BufAddStr(tail, ",{\"role\":\"tool\",\"tool_call_id\":\"");
        BufAddJsonEscaped(tail, id);
        BufAddStr(tail, "\",\"content\":\"");
        if (result) BufAddJsonEscaped(tail, result);
        BufAddStr(tail, "\"}");
        free(result);
        free(argsW);
    }
}

/* 把回答末尾的「【可选】」块拆出来：正文去掉标记，选项单独返回（网页里渲染成按钮） */
static int SplitOptions(const WCHAR *content, WCHAR **bodyOut, WCHAR opts[3][80])
{
    if (bodyOut) *bodyOut = NULL;
    const WCHAR *m = content ? wcsstr(content, L"【可选】") : NULL;
    if (!m) return 0;
    size_t bl = (size_t)(m - content);
    while (bl && (content[bl - 1] == L'\n' || content[bl - 1] == L'\n' || content[bl - 1] == L' '))
        bl--;
    int n = 0;
    const WCHAR *p = m + 4;
    while (*p && n < 3) {
        while (*p == L'\n' || *p == L'\n' || *p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        const WCHAR *e = p;
        while (*e && *e != L'\n' && *e != L'\n') e++;
        WCHAR line[128];
        size_t ln = (size_t)(e - p);
        if (ln > 120) ln = 120;
        wmemcpy(line, p, ln);
        line[ln] = 0;
        WCHAR *q = line;
        while (*q == L' ' || *q == L'\t') q++;
        if (*q == L'-' || *q == L'*' || *q == L'•') {
            q++;
            while (*q == L' ') q++;
        } else {
            WCHAR *d = q;
            while (*d >= L'0' && *d <= L'9') d++;
            if (*d == L'.' || *d == L'、' || *d == L')') {
                q = d + 1;
                while (*q == L' ') q++;
            }
        }
        WCHAR *z = q + wcslen(q);
        while (z > q && (z[-1] == L' ' || z[-1] == L'\t')) *--z = 0;
        if (*q) StringCchCopyW(opts[n++], 80, q);
        p = e;
    }
    if (n == 0) return 0;
    if (bodyOut) {
        WCHAR *body = (WCHAR *)malloc((bl + 1) * sizeof(WCHAR));
        if (body) {
            wmemcpy(body, content, bl);
            body[bl] = 0;
            *bodyOut = body;
        }
    }
    return n;
}

static DWORD WINAPI ChatThread(LPVOID param)
{
    ChatReq *req = (ChatReq *)param;
    ChatReply *rep = (ChatReply *)calloc(1, sizeof(ChatReply));
    if (!rep) { free(req->json); free(req); return 0; }
    StringCchCopyW(rep->session, 64, req->session);

#ifdef NORTHERN_WEB_UI
    /* 联网搜索 / 消息里的网页链接：先把资料塞进请求，再走原来的发送流程 */
    if ((g_sendWeb && wcslen(g_sendQuery) >= 2) || HasHttpUrl(g_sendQuery)) {
        WCHAR *extra = (WCHAR *)malloc(32768 * sizeof(WCHAR));
        if (extra) {
            extra[0] = 0;
            if (g_sendWeb && wcslen(g_sendQuery) >= 2) {
                if (g_chatWnd && IsWindow(g_chatWnd)) WebUiSetStat(L"正在联网搜索…");
                WCHAR *items = WebSearchContext(g_sendQuery);
                if (items) {
                    SYSTEMTIME stt;
                    GetLocalTime(&stt);
                    StringCchPrintfW(extra, 32768,
                        L"【联网搜索】下面是刚用必应检索到的实时资料（%04d-%02d-%02d %02d:%02d）：\n%ls"
                        L"要求：回答时优先依据这些资料，并注明依据第几条；资料不够、和问题无关或已过时，直接说明，不要编造来源。\n",
                        (int)stt.wYear, (int)stt.wMonth, (int)stt.wDay,
                        (int)stt.wHour, (int)stt.wMinute, items);
                } else {
                    StringCchCopyW(extra, 32768,
                        L"【联网搜索】这次联网检索没有成功（网络或服务不可用）。"
                        L"如果用户问的是最新或实时信息，要明确说明你现在无法联网确认，再给出基于已有知识的回答。\n");
                }
                free(items);
            }
            if (HasHttpUrl(g_sendQuery)) {
                if (!g_sendWeb && g_chatWnd && IsWindow(g_chatWnd))
                    WebUiSetStat(L"正在读取网页…");
                StringCchCatW(extra, 32768,
                    L"【网页内容】用户消息里带了链接，下面是抓到的正文摘录（可能不完整）：\n");
                AppendUrlPages(g_sendQuery, extra, 32768);
            }
            char *nj = BuildRequestBody(extra);
            if (nj) { free(req->json); req->json = nj; }
            free(extra);
        }
        if (g_chatWnd && IsWindow(g_chatWnd)) WebUiSetStat(L"正在生成…");
    }
#endif

    DWORD access = req->cloud ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
                              : WINHTTP_ACCESS_TYPE_NO_PROXY;
    HINTERNET ses = WinHttpOpen(L"NaLangChat/1.0", access,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = NULL, rq = NULL;
    if (ses) {
        WinHttpSetTimeouts(ses, 15000, 15000, 60000, 300000);
        con = WinHttpConnect(ses, req->host, (INTERNET_PORT)req->port, 0);
    }
    char *baseJson = _strdup(req->json);
    Buf toolTail;
    BufInit(&toolTail);
    int maxRounds = g_toolsOn ? 5 : 1;
    for (int round = 0; round < maxRounds; round++) {
        char *json = ChatJsonWithTail(baseJson, toolTail.data);
        if (!json) break;
        if (round > 0) {
            if (rep->text) { free(rep->text); rep->text = NULL; }
            FreeReplyTools(rep);
        }
        BOOL toolNext = FALSE;
        if (req->cloud) {
            int proto = CloudProto();
            BOOL isChatPath = !req->path[0] || wcsstr(req->path, L"chat/completions");
            if (proto == 1 && isChatPath)
                StringCchCopyW(req->path, 512, L"/v1/messages");
            else if (proto == 2 && isChatPath) {
                const WCHAR *mn = g_cloudModel[0] ? g_cloudModel : L"gemini-2.0-flash";
                if (!wcsncmp(mn, L"models/", 7)) mn += 7;
                StringCchPrintfW(req->path, 512,
                    L"/v1beta/models/%ls:streamGenerateContent?alt=sse", mn);
            }
        }
        rq = con ? WinHttpOpenRequest(con, L"POST", req->path, NULL,
                                      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      req->https ? WINHTTP_FLAG_SECURE : 0) : NULL;
        if (rq) {
        WinHttpAddRequestHeaders(rq, L"Content-Type: application/json\r\n", -1L,
                                 WINHTTP_ADDREQ_FLAG_ADD);
        if (req->cloud && req->key[0]) {
            int proto = CloudProto();
            WCHAR auth[700];
            if (proto == 1) {
                StringCchPrintfW(auth, 700,
                    L"x-api-key: %ls\r\nanthropic-version: 2023-06-01\r\n", req->key);
                WinHttpAddRequestHeaders(rq, auth, -1L, WINHTTP_ADDREQ_FLAG_ADD);
            } else if (proto == 2) {
                StringCchPrintfW(auth, 700, L"x-goog-api-key: %ls\r\n", req->key);
                WinHttpAddRequestHeaders(rq, auth, -1L, WINHTTP_ADDREQ_FLAG_ADD);
            } else {
                StringCchPrintfW(auth, 700, L"Authorization: Bearer %ls\r\n", req->key);
                WinHttpAddRequestHeaders(rq, auth, -1L, WINHTTP_ADDREQ_FLAG_ADD);
            }
        }
        DWORD len = (DWORD)strlen(json);
        if (WinHttpSendRequest(rq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               json, len, len, 0) &&
            WinHttpReceiveResponse(rq, NULL)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(rq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                                WINHTTP_NO_HEADER_INDEX);

            Buf body;
            BufInit(&body);
            Buf lineBuf;
            BufInit(&lineBuf);
            SseState st;
            memset(&st, 0, sizeof(st));
            st.lastTool = -1;
            StringCchCopyW(st.session, 64, req->session);
            BufInit(&st.acc);
            BufInit(&st.pending);
            st.raw = &body;
            st.lastFlush = GetTickCount();

            char *chunk = (char *)malloc(4097);
            while (chunk && !st.done && !ReqStopped(req)) {
                /* WinHttpReadData 会一直等到“要读的字节数”凑够或者响应结束才返回。
                   一次要 64KB 就等于把整条流攒完才给，界面上看就是不流式。
                   所以：先看已经缓冲了多少，有就整块拿走；暂时没数据就只要 64 字节，
                   让它阻塞等下一个分片——首个字就这样落在 1 秒内。 */
                DWORD want = 64;
                DWORD avail = 0;
                if (WinHttpQueryDataAvailable(rq, &avail) && avail > want)
                    want = avail > 4096 ? 4096 : avail;
                DWORD got = 0;
                if (!WinHttpReadData(rq, chunk, want, &got) || got == 0) break;
                BufAdd(&lineBuf, chunk, got);

                for (;;) {
                    char *nl = lineBuf.len ? (char *)memchr(lineBuf.data, '\n', lineBuf.len)
                                           : NULL;
                    if (!nl) break;
                    size_t n = (size_t)(nl - lineBuf.data) + 1;
                    char *ln = (char *)malloc(n + 1);
                    if (!ln) break;
                    memcpy(ln, lineBuf.data, n);
                    ln[n] = 0;
                    memmove(lineBuf.data, lineBuf.data + n, lineBuf.len - n);
                    lineBuf.len -= n;
                    SseLine(&st, ln);
                    free(ln);
                    if (st.done) break;
                }
                if (st.sawReasoning && !st.reasoningShown) {
                    st.reasoningShown = TRUE;
#ifdef NORTHERN_WEB_UI
                    if (g_chatWnd && IsWindow(g_chatWnd)) WebUiSetStat(L"正在思考…");
#endif
                }
                if (st.acc.len && !st.contentShown) {
                    st.contentShown = TRUE;
#ifdef NORTHERN_WEB_UI
                    if (g_chatWnd && IsWindow(g_chatWnd)) WebUiSetStat(L"正在生成…");
#endif
                }
                if (st.pending.len >= 96 ||
                    (st.pending.len && GetTickCount() - st.lastFlush >= 60))
                    SseFlush(&st);
            }
            /* 最后一段可能没有换行符，也当一行处理掉 */
            if (lineBuf.len && !st.done) {
                char *ln = (char *)malloc(lineBuf.len + 1);
                if (ln) {
                    memcpy(ln, lineBuf.data, lineBuf.len);
                    ln[lineBuf.len] = 0;
                    SseLine(&st, ln);
                    free(ln);
                }
                lineBuf.len = 0;
            }
            BufFree(&lineBuf);
            SseFlush(&st);
            if (body.data) body.data[body.len] = 0;

            /* 工具调用搬到 rep，下一轮要序列化进请求 */
            rep->toolN = st.toolN;
            for (int t = 0; t < st.toolN; t++) {
                if (st.toolId[t][0]) rep->toolId[t] = _wcsdup(st.toolId[t]);
                if (st.toolName[t][0]) rep->toolName[t] = _wcsdup(st.toolName[t]);
                rep->toolArgs[t] = st.toolArgs[t].data;
                st.toolArgs[t].data = NULL;
                st.toolArgs[t].len = 0;
                st.toolArgs[t].cap = 0;
            }

            if (status == 200) {
                if (st.sawSse) {
                    rep->streamed = TRUE;
                    /* 正常收尾都会发 data: [DONE]；没等到它说明流被中途掐断了 */
                    rep->truncated = (CloudProto() == 0) && !st.done;
                    rep->text = Utf8ToWide(st.acc.data ? st.acc.data : "");
                } else {
                    int proto = CloudProto();
                    if (proto == 1) rep->text = ParseAnthropicContent(body.data);
                    else if (proto == 2) rep->text = ParseGeminiContent(body.data);
                    else rep->text = ParseChatContent(body.data);
                }
                if (!rep->text || !rep->text[0]) {
                    if (rep->text) { free(rep->text); rep->text = NULL; }
                    rep->text = _wcsdup(L"模型没有返回内容。");
                }
            } else {
                char head[300];
                StringCchCopyA(head, sizeof(head), body.data ? body.data : "");
                WCHAR *wh = Utf8ToWide(head);
                WCHAR buf[700];
                StringCchPrintfW(buf, 700, L"接口返回 HTTP %lu：%ls", status, wh ? wh : L"");
                free(wh);
                if (status == 400 || status == 422) {
                    BOOL hasImg = FALSE;
                    for (int mi = g_chatMsgCount - 1; mi >= 0; mi--) {
                        if (!wcscmp(g_chatMsgs[mi].role, L"user")) {
                            hasImg = wcsstr(g_chatMsgs[mi].content, L"\n\n【图片】data:") != NULL;
                            break;
                        }
                    }
                    if (hasImg)
                        StringCchCatW(buf, 700,
                            L"\n提示：当前模型可能不支持图片输入（云端换视觉模型，本地要加 --mmproj）。");
                    else if (g_toolsOn)
                        StringCchCatW(buf, 700,
                            L"\n提示：这个接口可能不支持工具调用；把扳手关掉再试，或换支持 tools 的模型。");
                }
                rep->text = _wcsdup(buf);
            }
            BufFree(&body);
            BufFree(&st.acc);
            BufFree(&st.pending);
            free(chunk);

            /* 有工具调用且还能再来一轮：记下往返消息，接着让模型答 */
            if (rep->toolN > 0 && g_toolsOn && round + 1 < maxRounds && !ReqStopped(req)) {
#ifdef NORTHERN_WEB_UI
                WebUiStreamReset();
#endif
                g_streamHeadDone = FALSE;
                AppendToolExchange(&toolTail, rep);
                toolNext = TRUE;
            }
        } else {
            DWORD err = GetLastError();
            WCHAR buf[256];
            StringCchPrintfW(buf, 256,
                req->cloud ? L"请求云端失败（错误 %lu）。检查接口地址、Key 和网络。"
                           : L"请求本地模型失败（错误 %lu）。先确认模型服务已启动。", err);
            rep->text = _wcsdup(buf);
        }
    } else {
        if (req->cloud) {
            rep->text = _wcsdup(L"无法连接云端接口，检查地址和网络。");
        } else {
            WCHAR em[96];
            StringCchPrintfW(em, 96, L"无法连接 127.0.0.1:%d，模型服务没启动。", g_port);
            rep->text = _wcsdup(em);
        }
    }

        if (rq) { WinHttpCloseHandle(rq); rq = NULL; }
        free(json);
        if (toolNext) continue;
        break;
    }   /* end for (round) */
    BufFree(&toolTail);
    free(baseJson);

    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);

    FreeReplyTools(rep);
    rep->stopped = ReqStopped(req);     /* 必须在 free(req) 之前读 */
    rep->ok = rep->text && rep->text[0];
    free(req->json);
    free(req);
    if (g_chatWnd && IsWindow(g_chatWnd))
        PostMessageW(g_chatWnd, WM_APP_CHAT_REPLY, (WPARAM)rep->ok, (LPARAM)rep);
    else {
        free(rep->text);
        free(rep);
    }
    return 0;
}

static DWORD WINAPI ChatWaitThread(LPVOID param)
{
    BOOL died = FALSE;
    DWORD code = 0;
    BOOL ready = ModelReadyWait((HANDLE)param, 130, &died, &code);
    if (g_chatWnd && IsWindow(g_chatWnd))
        PostMessageW(g_chatWnd, WM_APP_CHAT_MODEL,
                     ready ? 1 : (died ? 2 : 0), (LPARAM)(DWORD_PTR)code);
    return 0;
}

static void ChatWaitModel(void)
{
    if (g_chatWaitActive) return;
    g_chatWaitActive = TRUE;
    HANDLE proc = EngineProcHandleForWatcher();
    HANDLE th = CreateThread(NULL, 0, ChatWaitThread, proc, 0, NULL);
    if (th) {
        CloseHandle(th);
        return;
    }
    if (proc) CloseHandle(proc);
    g_chatWaitActive = FALSE;
}

#ifdef NORTHERN_WEB_UI
const WCHAR *g_webPendingText = NULL;   /* Web UI：JS 把输入框内容放在这里再触发发送 */
#endif

void ChatClearAttachment(void);
static WCHAR *UserDisplayText(const WCHAR *content);

static void ChatSend(void)
{
#ifdef NORTHERN_WEB_UI
    if (!g_webPendingText) return;
    if (JobBusyFor(g_chatSession)) {
        ChatAppendSystem(L"这个会话还在生成，等它完成或点停止。");
        return;
    }
    if (JobCount() >= 2) {
        ChatAppendSystem(L"同时最多两个会话在生成，等一个完成再发。");
        return;
    }
#else
    if (g_chatBusy || !g_chatInput) return;
#endif

#ifdef NORTHERN_WEB_UI
    int len = (int)wcslen(g_webPendingText);
#else
    int len = GetWindowTextLengthW(g_chatInput);
#endif
    if (len <= 0) return;

    if (g_cloudMode) {
        WCHAR h[256], path[512];
        int port = 0;
        BOOL tls = FALSE;
        if (!ParseEndpoint(g_cloudUrl, h, 256, &port, &tls, path, 512)) {
            ChatAppendSystem(L"云端接口地址无效，先点「接口」改成完整地址。");
            ShowModePanel(TRUE);
            return;
        }
        if (!g_cloudKey[0]) {
            ChatAppendSystem(L"云端还没配置 API Key，先点右上角展开设置。");
            ShowModePanel(TRUE);
            return;
        }
        if (!g_cloudModel[0]) {
            ChatAppendSystem(L"云端还没选模型，先展开右上角设置，获取并选择模型。");
            ShowModePanel(TRUE);
            return;
        }
    }

    if (!g_cloudMode && !LocalServerRunning()) {
        EnsureLocalServer();
        ChatAppendSystem(L"本地模型还在加载，约 10–15 秒，好了会提示，这条先没发出去。");
        ChatWaitModel();
        return;
    }

    WCHAR *text = (WCHAR *)malloc(((size_t)len + 1) * sizeof(WCHAR));
    if (!text) return;
#ifdef NORTHERN_WEB_UI
    StringCchCopyW(text, (size_t)len + 1, g_webPendingText);
#else
    GetWindowTextW(g_chatInput, text, len + 1);
#endif

    WCHAR *s = text;
    while (*s == L' ' || *s == L'\r' || *s == L'\n' || *s == L'\t') s++;
    WCHAR *e = s + wcslen(s);
    while (e > s && (e[-1] == L' ' || e[-1] == L'\r' || e[-1] == L'\n' || e[-1] == L'\t')) e--;
    *e = 0;
    if (!*s) { free(text); return; }

#ifdef NORTHERN_WEB_UI
    /* 联网开关和问题原文留一份给聊天线程（检索要在后台做，不能卡 UI） */
    g_sendWeb = g_webSearch;
    StringCchCopyW(g_sendQuery, 2048, s);
#endif

    /* 有附件就把文件正文一起带进这条用户消息（历史里也存全文，后续追问还能用） */
    const WCHAR *msg = s;
    WCHAR *withFile = NULL;
    if (g_attachText && g_attachText[0]) {
        size_t cap = wcslen(s) + wcslen(g_attachName) + wcslen(g_attachText) + 64;
        withFile = (WCHAR *)malloc(cap * sizeof(WCHAR));
        if (withFile) {
            StringCchPrintfW(withFile, cap, L"%ls\n\n【附件：%ls】\n%ls",
                             s, g_attachName, g_attachText);
            msg = withFile;
        }
    }
    WCHAR *withImg = NULL;
    if (g_pendingImage && g_pendingImage[0]) {
        size_t cap = wcslen(msg) + wcslen(g_pendingImage) + 32;
        withImg = (WCHAR *)malloc(cap * sizeof(WCHAR));
        if (withImg) {
            StringCchPrintfW(withImg, cap, L"%ls\n\n【图片】%ls", msg, g_pendingImage);
            msg = withImg;
        }
    }

    g_scrollToEnd = TRUE;
    ChatAddMsg(L"user", msg);
    WCHAR *disp = UserDisplayText(msg);
    ChatAppendUser(disp ? disp : msg);
    free(disp);
#ifdef NORTHERN_WEB_UI
    if (g_pendingImage && g_pendingImage[0]) WebUiAppendImage(g_pendingImage);
#endif
    ChatClearInput();
    ChatClearAttachment();
    ChatSaveSession();
    free(withImg);
    free(withFile);
    free(text);

    char *json = BuildChatJson();
    if (!json) { ChatAppendSystem(L"构造请求失败。"); return; }

    ChatReq *req = (ChatReq *)calloc(1, sizeof(ChatReq));
    if (!req) { free(json); return; }
    req->json = json;
    req->cloud = g_cloudMode;
    if (g_cloudMode) {
        if (!ParseEndpoint(g_cloudUrl, req->host, 256, &req->port,
                           &req->https, req->path, 512))
            StringCchCopyW(req->host, 256, L"api.deepseek.com");
        if (!req->port) req->port = 443;
        if (!req->path[0]) StringCchCopyW(req->path, 512, L"/v1/chat/completions");
        StringCchCopyW(req->key, 512, g_cloudKey);
    } else {
        StringCchCopyW(req->host, 256, L"127.0.0.1");
        req->port = g_port;
        StringCchCopyW(req->path, 512, L"/v1/chat/completions");
    }

#ifdef NORTHERN_WEB_UI
    req->job = JobAdd(g_chatSession);
    StringCchCopyW(req->session, 64, g_chatSession);
    if (req->job) InterlockedExchange(&req->job->stop, 0);
#else
    g_chatBusy = TRUE;
#endif
    g_chatStop = FALSE;
#ifdef NORTHERN_WEB_UI
    WebUiBusy(TRUE);
#endif
    EnableWindow(g_chatSend, FALSE);
    g_streamActive = TRUE;
    g_streamHeadDone = FALSE;
    g_streamChars = 0;
    g_streamT0 = GetTickCount();
    g_streamTFirst = 0;
    SetWindowTextW(g_chatInfo, L"正在生成…");

    HANDLE th = CreateThread(NULL, 0, ChatThread, req, 0, NULL);
    if (th) CloseHandle(th);
}

/* ---------------- 附件（文本文件） ---------------- */
void ChatClearAttachment(void)
{
    if (g_attachText) { free(g_attachText); g_attachText = NULL; }
    g_attachName[0] = 0;
    if (g_pendingImage) { free(g_pendingImage); g_pendingImage = NULL; }
#ifdef NORTHERN_WEB_UI
    WebUiPushAttach();
    WebUiPushImageClear();
#endif
}

/* 网页里粘贴/拖进来的图片：dataURL，最多 2M 字符（大约 1.5MB 的图） */
void ChatAttachImage(const WCHAR *url)
{
    if (!url || wcsncmp(url, L"data:image/", 11) != 0) return;
    size_t n = wcslen(url);
    if (n > 2000000) {
        ChatAppendSystem(L"这张图太大了（超过约 1.5MB），先压缩一下再发。");
        return;
    }
    if (g_pendingImage) free(g_pendingImage);
    g_pendingImage = _wcsdup(url);
    if (!g_pendingImage) return;
    ChatAppendSystem(L"图片已附上，发送时会一起带给模型。");
}

static WCHAR *DecodeTextFile(const char *raw, DWORD n)
{
    if (n >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        int cn = MultiByteToWideChar(CP_UTF8, 0, raw + 3, (int)n - 3, NULL, 0);
        if (cn <= 0) return NULL;
        WCHAR *w = (WCHAR *)malloc(((size_t)cn + 1) * sizeof(WCHAR));
        if (!w) return NULL;
        MultiByteToWideChar(CP_UTF8, 0, raw + 3, (int)n - 3, w, cn);
        w[cn] = 0;
        return w;
    }
    int cn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, (int)n, NULL, 0);
    if (cn > 0) {
        WCHAR *w = (WCHAR *)malloc(((size_t)cn + 1) * sizeof(WCHAR));
        if (!w) return NULL;
        MultiByteToWideChar(CP_UTF8, 0, raw, (int)n, w, cn);
        w[cn] = 0;
        return w;
    }
    cn = MultiByteToWideChar(CP_ACP, 0, raw, (int)n, NULL, 0);
    if (cn <= 0) return NULL;
    WCHAR *w = (WCHAR *)malloc(((size_t)cn + 1) * sizeof(WCHAR));
    if (!w) return NULL;
    MultiByteToWideChar(CP_ACP, 0, raw, (int)n, w, cn);
    w[cn] = 0;
    return w;
}

#define ATTACH_MAX_CHARS 12000

static WCHAR *ExtractDocxText(const WCHAR *path)
{
    WCHAR tmp[MAX_PATH], dir[MAX_PATH], win[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    StringCchPrintfW(dir, MAX_PATH, L"%lsNorthernDocx_%lu_%lu", tmp,
                     (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    if (!CreateDirectoryW(dir, NULL)) return NULL;
    if (!GetWindowsDirectoryW(win, MAX_PATH)) win[0] = 0;

    WCHAR cmd[1600];
    StringCchPrintfW(cmd, 1600,
        L"\"%ls\\System32\\tar.exe\" -xf \"%ls\" -C \"%ls\" word/document.xml",
        win, path, dir);
    WCHAR doc[MAX_PATH * 2], sub[MAX_PATH * 2];
    StringCchPrintfW(doc, MAX_PATH * 2, L"%ls\\word\\document.xml", dir);
    StringCchPrintfW(sub, MAX_PATH * 2, L"%ls\\word", dir);

    WCHAR *text = NULL;
    if (RunHidden(cmd, 15000)) {
        DWORD n = 0;
        char *raw = ReadAllBytes(doc, &n);
        if (raw) {
            WCHAR *w = Utf8ToWide(raw);
            free(raw);
            if (w) {
                WideReplaceShrink(w, L"</w:p>", L"\n");
                WideReplaceShrink(w, L"<w:br/>", L"\n");
                WideReplaceShrink(w, L"<w:tab/>", L" ");
                RssTextClean(w);            /* 去标签 + 实体 */
                text = w;
            }
        }
    }
    DeleteFileW(doc);
    RemoveDirectoryW(sub);
    RemoveDirectoryW(dir);
    return text;
}

static WCHAR *RunPythonCode(const WCHAR *code, const WCHAR *path, DWORD timeoutMs)
{
    WCHAR cmd[2600];
    StringCchPrintfW(cmd, 2600, L"py -3 -c \"%ls\" \"%ls\"", code, path);
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
    DWORD n = 0;
    char *raw = RunCapture(cmd, timeoutMs, &n);
    if (!raw || !n) { free(raw); return NULL; }
    WCHAR *w = Utf8ToWide(raw);
    free(raw);
    if (w) RssTextClean(w);      /* 实体解码、兜底去标签 */
    return w;
}

static WCHAR *ExtractPdfText(const WCHAR *path)
{
    /* 用本机 PyMuPDF 抽正文；机器上没有就返回 NULL 走提示 */
    const WCHAR *code = L"import sys,pymupdf;d=pymupdf.open(sys.argv[1]);"
                        L"sys.stdout.write('\\n\\n'.join(p.get_text() for p in d))";
    return RunPythonCode(code, path, 30000);
}

static WCHAR *ExtractPptxText(const WCHAR *path)
{
    const WCHAR *code =
        L"import sys,zipfile,re\n"
        L"z=zipfile.ZipFile(sys.argv[1])\n"
        L"def rd(n):\n"
        L"    try: return z.read(n).decode('utf-8','replace')\n"
        L"    except Exception: return ''\n"
        L"def txt(x):\n"
        L"    x=x.replace('</a:p>','\\n')\n"
        L"    return re.sub(r'<[^>]+>','',x).strip()\n"
        L"ns=sorted([n for n in z.namelist() if re.match(r'ppt/slides/slide\\d+\\.xml$',n)],"
        L"key=lambda n:int(re.search(r'slide(\\d+)',n).group(1)))\n"
        L"parts=[]\n"
        L"for n in ns:\n"
        L"    i=int(re.search(r'slide(\\d+)',n).group(1))\n"
        L"    s=txt(rd(n))\n"
        L"    nt=txt(rd('ppt/notesSlides/notesSlide%d.xml'%i))\n"
        L"    if nt: s=s+'\\n[备注] '+nt\n"
        L"    if s.strip(): parts.append('[第 %d 页]\\n%s'%(i,s))\n"
        L"sys.stdout.write('\\n\\n'.join(parts))";
    return RunPythonCode(code, path, 25000);
}

static WCHAR *ExtractXlsxText(const WCHAR *path)
{
    const WCHAR *code =
        L"import sys,zipfile,re\n"
        L"z=zipfile.ZipFile(sys.argv[1])\n"
        L"def rd(n):\n"
        L"    try: return z.read(n).decode('utf-8','replace')\n"
        L"    except Exception: return ''\n"
        L"ss=[re.sub(r'<[^>]+>','',m) for m in re.findall(r'<si>(.*?)</si>',rd('xl/sharedStrings.xml'),re.S)]\n"
        L"sheets=sorted([n for n in z.namelist() if re.match(r'xl/worksheets/sheet\\d+\\.xml$',n)],"
        L"key=lambda n:int(re.search(r'sheet(\\d+)',n).group(1)))\n"
        L"parts=[]\n"
        L"for si,n in enumerate(sheets,1):\n"
        L"    rows=[]\n"
        L"    for row in re.findall(r'<row[^>]*>(.*?)</row>',rd(n),re.S):\n"
        L"        cells=[]\n"
        L"        for attrs,inner in re.findall(r'<c([^>]*)>(.*?)</c>',row,re.S):\n"
        L"            v=re.search(r'<v>(.*?)</v>',inner,re.S)\n"
        L"            if v:\n"
        L"                val=v.group(1)\n"
        L"                if 't=s' in attrs.replace(chr(34),''):\n"
        L"                    try: val=ss[int(val)]\n"
        L"                    except Exception: pass\n"
        L"                cells.append(val)\n"
        L"            else:\n"
        L"                t=re.search(r'<t[^>]*>(.*?)</t>',inner,re.S)\n"
        L"                cells.append(re.sub(r'<[^>]+>','',t.group(1)) if t else '')\n"
        L"        line='\\t'.join(cells).strip()\n"
        L"        if line: rows.append(line)\n"
        L"    if rows: parts.append('[工作表 %d]\\n%s'%(si,'\\n'.join(rows)))\n"
        L"sys.stdout.write('\\n\\n'.join(parts))";
    return RunPythonCode(code, path, 25000);
}

static void SetAttachmentFrom(const WCHAR *name, WCHAR *text)
{
    if (!text || !text[0]) { free(text); ChatAppendSystem(L"没读到文字内容。"); return; }
    BOOL clipped = FALSE;
    if (wcslen(text) > ATTACH_MAX_CHARS) {
        text[ATTACH_MAX_CHARS] = 0;
        clipped = TRUE;
    }
    ChatClearAttachment();
    g_attachText = text;
    const WCHAR *b1 = wcsrchr(name, L'\\');
    const WCHAR *b2 = wcsrchr(name, L'/');
    const WCHAR *base = b1 > b2 ? b1 : b2;
    StringCchCopyW(g_attachName, 128, base ? base + 1 : name);
#ifdef NORTHERN_WEB_UI
    WebUiPushAttach();
#endif
    if (clipped) {
        WCHAR msg[128];
        StringCchPrintfW(msg, 128, L"文件比较长，只带入了前 %d 字。", ATTACH_MAX_CHARS);
        ChatAppendSystem(msg);
    }
}

/* 带附件/图片的用户消息在正文里只显示「问题＋摘要」，全文仍在上下文里 */
static WCHAR *UserDisplayText(const WCHAR *content)
{
    if (!content) return NULL;
    const WCHAR *img = wcsstr(content, L"\n\n【图片】data:");
    size_t textEnd = img ? (size_t)(img - content) : wcslen(content);
    const WCHAR *mark = wcsstr(content, L"\n\n【附件：");
    if (mark && (size_t)(mark - content) >= textEnd) mark = NULL;
    if (!mark && !img) return NULL;
    if (mark && !img && textEnd <= 700) return NULL;   /* 短附件直接显示全文 */
    size_t remain = mark ? (size_t)(mark - content) : textEnd;
    size_t cap = remain + 320;
    WCHAR *out = (WCHAR *)malloc(cap * sizeof(WCHAR));
    if (!out) return NULL;
    if (mark) {
        const WCHAR *ns = mark + 6;
        const WCHAR *ne = wcschr(ns, L'】');
        size_t attLen = (ne && ne > ns) ? (size_t)(ne - ns) : 0;
        if (ne && attLen < 120) {
            size_t bodyLen = img ? (size_t)(img - (ne + 1)) : wcslen(ne + 1);
            if (img)
                StringCchPrintfW(out, cap,
                    L"%.*ls\n（附件：%.*ls，%d 字已加入上下文）\n（图片已附上）",
                    (int)remain, content, (int)attLen, ns, (int)bodyLen);
            else
                StringCchPrintfW(out, cap, L"%.*ls\n（附件：%.*ls，%d 字已加入上下文）",
                    (int)remain, content, (int)attLen, ns, (int)bodyLen);
        } else {
            StringCchPrintfW(out, cap, L"%.*ls\n（附件内容已加入上下文）", (int)remain, content);
        }
    } else {
        StringCchPrintfW(out, cap, L"%.*ls\n（图片已附上）", (int)textEnd, content);
    }
    return out;
}

/* 网页拖进来的文本文件 / 测试钩子共用的入口 */
void ChatAttachText(const WCHAR *name, const WCHAR *text)
{
    if (!text || !text[0]) return;
    SetAttachmentFrom(name && name[0] ? name : L"拖入的文本", _wcsdup(text));
}

void ChatPickFileAt(WCHAR *file)
{
    const WCHAR *ext = wcsrchr(file, L'.');
    WCHAR *w = NULL;
    if (ext && !_wcsicmp(ext, L".docx")) {
        w = ExtractDocxText(file);
    } else if (ext && !_wcsicmp(ext, L".pptx")) {
        w = ExtractPptxText(file);
    } else if (ext && !_wcsicmp(ext, L".xlsx")) {
        w = ExtractXlsxText(file);
    } else if (ext && !_wcsicmp(ext, L".pdf")) {
        w = ExtractPdfText(file);
    } else {
        DWORD n = 0;
        char *raw = ReadAllBytes(file, &n);
        if (!raw) { ChatAppendSystem(L"读不了这个文件。"); return; }
        for (DWORD i = 0; i < n && i < 4096; i++) {
            if (!raw[i]) {
                free(raw);
                ChatAppendSystem(L"这像是二进制文件：支持文本/代码、PDF、DOCX、PPTX、XLSX。");
                return;
            }
        }
        if (n > ATTACH_MAX_CHARS * 4) n = ATTACH_MAX_CHARS * 4;
        w = DecodeTextFile(raw, n);
        free(raw);
    }
    if (!w || !w[0]) {
        free(w);
        if (ext && !_wcsicmp(ext, L".pdf"))
            ChatAppendSystem(L"这个 PDF 没读到文字：先确认装了 PyMuPDF（py -3 -m pip install pymupdf）；扫描件还需要 OCR，目前做不了。");
        else if (ext && (!_wcsicmp(ext, L".docx") || !_wcsicmp(ext, L".pptx") || !_wcsicmp(ext, L".xlsx")))
            ChatAppendSystem(L"这个 Office 文件解析失败（可能损坏、加密或格式特殊）；可以另存一份再试。");
        else
            ChatAppendSystem(L"这个文件暂时读不出来（支持文本/代码、PDF、DOCX、PPTX、XLSX）。");
        return;
    }
    SetAttachmentFrom(file, w);
}

void ChatPickFile(void)
{
    if (g_chatBusy) return;
    WCHAR file[MAX_PATH];
    file[0] = 0;
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_chatWnd;
    ofn.lpstrFilter = L"课程资料与代码\0*.txt;*.md;*.pdf;*.docx;*.pptx;*.xlsx;*.c;*.h;*.cpp;*.py;*.js;*.json;*.csv;*.log;*.html;*.css;*.tex\0所有文件\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;
    ChatPickFileAt(file);
}

/* 导出当前对话为 Markdown */
/* 导出时去掉图片 base64 / 附件长正文，只留占位说明 */
static const WCHAR *ExportDisplay(const WCHAR *content, WCHAR *buf, int cap)
{
    const WCHAR *img = wcsstr(content, L"\n\n【图片】data:");
    const WCHAR *att = wcsstr(content, L"\n\n【附件：");
    size_t full = wcslen(content);
    size_t cut = full;
    if (img) cut = (size_t)(img - content);
    if (att && (size_t)(att - content) < cut) cut = (size_t)(att - content);
    if (cut == full) return content;
    if (cut > (size_t)cap - 80) cut = (size_t)cap - 80;
    wmemcpy(buf, content, cut);
    buf[cut] = 0;
    if (att && (size_t)(att - content) == cut) {
        const WCHAR *ns = att + 6;
        const WCHAR *ne = wcschr(ns, L'】');
        if (ne && ne > ns && (size_t)(ne - ns) < 100) {
            WCHAR note[160];
            StringCchPrintfW(note, 160, L"\n\n（附件：%.*ls，全文略）",
                             (int)(ne - ns), ns);
            StringCchCatW(buf, cap, note);
        } else {
            StringCchCatW(buf, cap, L"\n\n（附件全文略）");
        }
        if (img) StringCchCatW(buf, cap, L"\n（图片）");
    } else {
        StringCchCatW(buf, cap, L"\n\n（图片）");
    }
    return buf;
}

void ChatExportMarkdown(void)
{
    if (g_chatMsgCount <= 0) { ChatAppendSystem(L"还没有可导出的对话。"); return; }
    WCHAR file[MAX_PATH];
    StringCchCopyW(file, MAX_PATH, L"Northern对话.md");
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_chatWnd;
    ofn.lpstrFilter = L"Markdown\0*.md\0文本文件\0*.txt\0";
    ofn.lpstrDefExt = L"md";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return;

    Buf b;
    BufInit(&b);
    BufAddStr(&b, "\xEF\xBB\xBF");
    SYSTEMTIME st;
    GetLocalTime(&st);
    char head[128];
    _snprintf(head, sizeof(head), "# Northern 对话\n\n导出时间：%04d-%02d-%02d %02d:%02d\n",
              (int)st.wYear, (int)st.wMonth, (int)st.wDay, (int)st.wHour, (int)st.wMinute);
    head[sizeof(head) - 1] = 0;
    BufAddStr(&b, head);
    for (int i = 0; i < g_chatMsgCount; i++) {
        BufAddStr(&b, !wcscmp(g_chatMsgs[i].role, L"user") ? "\n---\n\n## 你\n\n"
                                                           : "\n---\n\n## AI\n\n");
        WCHAR ebuf[1024];
        const WCHAR *disp = ExportDisplay(g_chatMsgs[i].content, ebuf, 1024);
        char *u = WideToUtf8(disp);
        if (u) {
            BufAddStr(&b, u);
            free(u);
        }
        BufAddStr(&b, "\n");
    }
    BOOL ok = WriteAllBytes(file, b.data, b.len);
    BufFree(&b);
    if (ok) ChatAppendSystem(L"对话已导出为 Markdown。");
    else ChatAppendSystem(L"导出失败，换个位置再试试。");
}

/* 重新生成：去掉最后一条 AI 回复和它回答的那条用户消息，再把同一句话发一次 */
void ChatRegenerate(void)
{
#ifdef NORTHERN_WEB_UI
    if (JobBusyFor(g_chatSession)) return;
#else
    if (g_chatBusy) return;
#endif
    if (g_chatMsgCount < 2) return;
    int last = g_chatMsgCount - 1;
    if (wcscmp(g_chatMsgs[last].role, L"assistant")) return;
    int ui = last - 1;
    if (wcscmp(g_chatMsgs[ui].role, L"user")) return;

    WCHAR *keep = _wcsdup(g_chatMsgs[ui].content);
    if (!keep) return;
    free(g_chatMsgs[last].role);
    free(g_chatMsgs[last].content);
    free(g_chatMsgs[ui].role);
    free(g_chatMsgs[ui].content);
    g_chatMsgCount = ui;
    ChatSaveSession();
#ifdef NORTHERN_WEB_UI
    WebUiRefreshTranscript();
    g_scrollToEnd = TRUE;
    WebUiSendText(keep);
#else
    if (g_chatInput) {
        SetWindowTextW(g_chatInput, keep);
        ChatSend();
    }
#endif
    free(keep);
}

static LRESULT CALLBACK ChatInputProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    (void)ref;
    if (msg == WM_IME_STARTCOMPOSITION && g_chatPlaceholder)
        ShowWindow(g_chatPlaceholder, SW_HIDE);

    if (msg == WM_KEYDOWN && wp == VK_ESCAPE && g_modePanelOpen) {
        ShowModePanel(FALSE);
        return 0;
    }

    if (msg == WM_KEYDOWN && wp == VK_RETURN) {
        if (GetKeyState(VK_SHIFT) & 0x8000)
            return DefSubclassProc(h, msg, wp, lp);

        HIMC himc = ImmGetContext(h);
        if (himc) {
            LONG composing = ImmGetCompositionStringW(himc, GCS_COMPSTR, NULL, 0);
            ImmReleaseContext(h, himc);
            if (composing > 0)
                return DefSubclassProc(h, msg, wp, lp);
        }
        PostMessageW(g_chatWnd, WM_COMMAND, MAKEWPARAM(IDC_CHAT_SEND, BN_CLICKED), 0);
        return 0;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

/* 输入框该给几行：按内容行数＋折行估算，最多 6 行 */
static int ChatDesiredInputLines(HWND ed, int availW)
{
    if (!ed || !IsWindow(ed)) return 1;
    int len = GetWindowTextLengthW(ed);
    if (len <= 0) return 1;
    WCHAR *buf = (WCHAR *)malloc(((size_t)len + 1) * sizeof(WCHAR));
    if (!buf) return 1;
    GetWindowTextW(ed, buf, len + 1);

    HDC dc = GetDC(ed);
    HFONT f = (HFONT)SendMessageW(ed, WM_GETFONT, 0, 0);
    HGDIOBJ old = f ? SelectObject(dc, f) : NULL;
    int lines = 0;
    WCHAR *s = buf;
    for (;;) {
        WCHAR *nl = wcschr(s, L'\n');
        size_t n = nl ? (size_t)(nl - s) : wcslen(s);
        SIZE z;
        z.cx = z.cy = 0;
        if (n > 0) GetTextExtentPoint32W(dc, s, (int)n, &z);
        int add = (availW > 16) ? (z.cx + availW - 1) / availW : 1;
        if (add < 1) add = 1;
        lines += add;
        if (!nl) break;
        s = nl + 1;
    }
    if (old) SelectObject(dc, old);
    ReleaseDC(ed, dc);
    free(buf);
    if (lines < 1) lines = 1;
    if (lines > 6) lines = 6;
    return lines;
}

/* 只在位置真的变了才搬。没动也 MoveWindow 一遍的话，那个控件会被整个重画
   一次（下拉框、发送键、正文框都吃过这个亏），实测一帧 45ms 里有一多半是这么
   浪费的——动画掉帧、看着「闪」就是这么来的。 */
typedef struct { HWND h; RECT want; } MoveMemo;
static MoveMemo g_moveMemo[56];
static int g_moveMemoN = 0;

/* 聊天窗关了再开，控件都是新的 HWND，句柄可能被系统回收复用，
   这张对照表就得清空，否则会拿旧矩形去比，把该搬的控件漏掉。 */
static void MoveMemoReset(void) { g_moveMemoN = 0; }

static void MoveIfChanged(HWND h, int x, int y, int w, int hh)
{
    if (!h) return;
    if (w < 0) w = 0;
    if (hh < 0) hh = 0;
    RECT r = { x, y, x + w, y + hh };
    MoveMemo *m = NULL;
    for (int i = 0; i < g_moveMemoN; i++)
        if (g_moveMemo[i].h == h) { m = &g_moveMemo[i]; break; }
    if (m) {
        if (EqualRect(&m->want, &r)) return;   /* 跟上次要的一模一样，别碰它 */
        m->want = r;
    } else if (g_moveMemoN < (int)(sizeof(g_moveMemo) / sizeof(g_moveMemo[0]))) {
        m = &g_moveMemo[g_moveMemoN++];
        m->h = h;
        m->want = r;
    }
    /* 比的是「上一次要给它的位置」，不是窗口现在的矩形：下拉框这类控件
       Windows 会自己改高度，拿实际矩形比就永远算「变了」，
       于是每帧搬一次、每帧重画一次——实测一帧 23ms 全花在这。 */
    MoveWindow(h, x, y, w, hh, TRUE);
}

/* 可见性只在真的要变时才调 ShowWindow。同一个状态反复 ShowWindow，
   Windows 会把这个控件连同父窗口对应的地方再失效一遍，动画帧里等于白画。 */
static void ShowIfChanged(HWND h, BOOL show)
{
    if (!h) return;
    /* 看 WS_VISIBLE 这个位，别用 IsWindowVisible：父窗口自己还没显示时，
       IsWindowVisible 一律返回 FALSE，那就等于每帧都在调 ShowWindow。 */
    BOOL cur = (GetWindowLongW(h, GWL_STYLE) & WS_VISIBLE) != 0;
    if (cur == show) return;
    ShowWindow(h, show ? SW_SHOWNA : SW_HIDE);
}

/* 历史卡片收起时，里面的控件一起藏掉 */
static void ChatShowSideControls(BOOL show)
{
    static BOOL last = TRUE;    /* 这几个控件建出来就是可见的 */
    if (show == last) return;
    last = show;
    HWND cs[] = { g_chatHistLabel, g_chatNew, g_chatList, g_chatDelete, g_chatClearAll };
    for (int i = 0; i < (int)(sizeof(cs) / sizeof(cs[0])); i++)
        if (cs[i]) ShowWindow(cs[i], show ? SW_SHOWNA : SW_HIDE);
}

/* 模式面板的控件可见性：卡片长到位才露出来，收起过程中先藏掉 */
static void ChatShowPanelControls(BOOL chips, BOOL rows)
{
    HWND cs[] = { g_panelLocal, g_panelCloud, g_panelHint };
    HWND rs[] = { g_panelUrl, g_panelKey, g_panelShow, g_panelModel,
                  g_panelFetch, g_panelSave,
                  g_panelLabels[0], g_panelLabels[1], g_panelLabels[2] };
    for (int i = 0; i < (int)(sizeof(cs) / sizeof(cs[0])); i++)
        ShowIfChanged(cs[i], chips);
    for (int i = 0; i < (int)(sizeof(rs) / sizeof(rs[0])); i++)
        ShowIfChanged(rs[i], rows);
}

static void UpdateSideToggle(void)
{
    if (!g_chatSideToggle) return;
    WCHAR s[32];
    if (g_sessionCount > 0) StringCchPrintfW(s, 32, L"历史 %d ▾", g_sessionCount);
    else StringCchCopyW(s, 32, L"历史 ▾");
    if (!g_sideVisible) {
        size_t n = wcslen(s);
        if (n) s[n - 1] = L'▸';
    }
    SetWindowTextW(g_chatSideToggle, s);
}

/* ---------------- 布局补间：面板开合、输入卡长高都别硬跳 ----------------
   每帧往目标靠一点，靠到位就停定时器。15ms 一帧 ≈ 60fps，整段过渡
   150～200ms，跟 Qoder 那种开合手感接近。 */
static float g_sideAnim = 1.0f;   /* 历史面板：1 全开，0 收起 */
static float g_sideFrom = 1.0f;   /* 这一次开合的起点 */
static float g_sideT = 1.0f;      /* 这一次开合走到的位置 0..1 */
#define SIDE_ANIM_MS 210.0f       /* 整段过渡的时长 */
static float g_panelH = 0.0f;     /* 模式设置面板当前高度（逻辑像素） */
static float g_inputAnim = 1.0f;  /* 输入框行数（连续值，可以停在 2.4 行） */
static ULONGLONG g_animLastMs = 0;/* 上一帧什么时候走的，用来按时间推进 */

static float EaseToward(float cur, float target, float eps)
{
    float d = target - cur;
    if (d < eps && d > -eps) return target;
    return cur + d * 0.32f;
}

/* 按「过了多少时间」推进，而不是按「过了几帧」：一帧 16ms 就算一步，
   这一帧被拖到 48ms 就连走三步。不然机器一忙，200ms 的过渡能拖成 660ms，
   手感上就是「黏」「闪一下才跟上」。 */
static float EaseTowardMs(float cur, float target, float eps, double dtMs)
{
    int steps = (int)(dtMs / 16.0 + 0.5);
    if (steps < 1) steps = 1;
    if (steps > 2) steps = 2;   /* 一帧最多补两步：再大就是一下跳几十像素，看着像闪 */
    float v = cur;
    for (int i = 0; i < steps; i++) v = EaseToward(v, target, eps);
    return v;
}

/* 本地只有一行按钮，云端要多三个输入行，卡片高度跟着模式走 */
static int PanelFullH(void) { return g_cloudMode ? S(170) : S(64); }

static void ChatAnimStart(HWND hwnd)
{
#ifdef NORTHERN_WEB_UI
    (void)hwnd;         /* 动画在网页里做，C 不再开补间定时器 */
    return;
#endif
    g_animLastMs = 0;   /* 新一轮从头算，别把上一轮结束到现在的空档当成一帧 */
    if (hwnd && IsWindow(hwnd)) SetTimer(hwnd, TIMER_LAYOUT_ANIM, ANIM_TICK_MS, NULL);
}

/* 历史面板开始往目标走：记下起点，进度归零。
   用「定长＋均匀步长」而不是原来的一刻钟指数逼近：指数第一下就要跨掉
   剩下的三分之一（68px），一帧跳这么多，眼睛看到的就是「闪一下才跟上」。 */
static void ChatSideAnimBegin(HWND hwnd)
{
    g_sideFrom = g_sideAnim;
    g_sideT = 0.0f;
    ChatAnimStart(hwnd);
}

/* 动画帧里只做必要的重绘：整窗 RDW_ERASE|RDW_ALLCHILDREN 每帧来一遍，
   正文那一大块 RichEdit 会被反复重画，动画就掉帧了 */
static BOOL g_layoutQuiet = FALSE;

/* 补间期间把正文冻结成一张位图。
   每一帧 RichEdit 都被 MoveWindow 搬一次，它就会整块重画一次：擦白、重新折行、
   再逐行画字，60fps 下看过去就是一大片文字在闪（点历史、点「本地/云端」都有人报）。
   做法：补间第一次真要挪正文之前拍一张快照、把真控件藏起来；动画帧里父窗口
   把这张图按当前卡片位置贴出来；补间结束再把真控件放回去（这时它已经在新位置，
   只重排一次）。字从此只整体平移，不再每帧重排重画。 */
static HBITMAP g_frzBmp;
static int g_frzW, g_frzH, g_frzDx, g_frzDy;
static BOOL g_frz;
static BOOL g_frzHadFocus;
static BOOL g_inChatPaint;   /* 正在 WM_PAINT 里：这期间别 UpdateWindow，会重入 */       /* 冻结前焦点在正文里：放回去时还给正文 */
static RECT g_chatTransWant;

static void ChatFreezeEnd(HWND hwnd);

static void ChatFreezeLog(const char *tag, int a, int b, int c, int d)
{
#ifdef NORTHERN_TEST_HOOKS
    FILE *f = fopen("freeze.txt", "a");
    if (f) {
        fprintf(f, "%llu\t%s\t%d\t%d\t%d\t%d\n",
                (unsigned long long)GetTickCount64(), tag, a, b, c, d);
        fclose(f);
    }
#else
    (void)tag; (void)a; (void)b; (void)c; (void)d;
#endif
}

#ifndef NORTHERN_NO_FREEZE
static void ChatFreezeBegin(HWND hwnd, const RECT *cardOld)
{
    (void)hwnd;
    if (g_frz) { ChatFreezeLog("skip-frz", 0, 0, 0, 0); return; }
    g_frzHadFocus = FALSE;
    if (!g_chatTranscript || !IsWindowVisible(g_chatTranscript)) {
        ChatFreezeLog("skip-novis", 0, 0, 0, 0);
        return;
    }
    if (GetFocus() == g_chatTranscript) g_frzHadFocus = TRUE;
    RECT r;
    GetWindowRect(g_chatTranscript, &r);
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 8 || h < 8 || w > 4096 || h > 4096) {
        ChatFreezeLog("skip-size", w, h, 0, 0);
        return;
    }
    HDC sdc = GetDC(NULL);
    if (!sdc) return;
    HDC mdc = CreateCompatibleDC(sdc);
    if (!mdc) { ReleaseDC(NULL, sdc); return; }
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;                      /* 自上而下 */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    BOOL ok = FALSE;
    if (bmp) {
        HGDIOBJ old = SelectObject(mdc, bmp);
        RECT all = { 0, 0, w, h };
        FillRect(mdc, &all, g_brushCard);
        /* 让控件自己把内容画进内存位图（WM_PRINTCLIENT）：
           不能用屏幕 BitBlt——窗口被别人挡住时会把别人的像素拍进来；
           PrintWindow 在这个 composited 父窗口的子 RichEdit 上又常常画出一片黑。 */
        SendMessageW(g_chatTranscript, WM_PRINTCLIENT, (WPARAM)mdc,
                     PRF_CLIENT | PRF_ERASEBKGND | PRF_CHILDREN);
        SelectObject(mdc, old);
        ok = TRUE;
    }
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
    if (!ok) { ChatFreezeLog("fail-bitblt", 0, 0, 0, 0); if (bmp) DeleteObject(bmp); return; }
    POINT pt = { r.left, r.top };
    ScreenToClient(g_chatWnd, &pt);
    /* 偏移要按「拍快照那一刻卡片在哪」算，不能按这一帧的新位置：
       第一帧卡片已经先挪过几像素了，用新位置会把偏移算小，字会画出卡片上沿。 */
    g_frzDx = pt.x - cardOld->left;
    g_frzDy = pt.y - cardOld->top;
    g_frzW = w;
    g_frzH = h;
    g_frzBmp = bmp;
    g_frz = TRUE;
    ChatFreezeLog("begin", g_frzDy, w, h, cardOld->top);
    ShowWindow(g_chatTranscript, SW_HIDE);
    /* 藏起来的这一刻整窗已经失效：立刻用快照把整窗重画一遍，
       别等下一帧的「只刷变化边条」——那样子控件的洞会留到下一帧才补上，
       一次开合能看见一两帧卡片发白。 */
    InvalidateRect(g_chatWnd, NULL, TRUE);
    if (!g_inChatPaint) UpdateWindow(g_chatWnd);
}
#endif /* NORTHERN_NO_FREEZE */

static void ChatFreezeEnd(HWND hwnd)
{
    if (!g_frz) { ChatFreezeLog("end-noop", 0, 0, 0, 0); return; }
    ChatFreezeLog("end", 0, 0, 0, 0);
    if (g_chatTranscript && IsWindow(g_chatTranscript)) {
        ShowWindow(g_chatTranscript, SW_SHOWNOACTIVATE);
        UpdateWindow(g_chatTranscript);      /* 先让真控件把字画好，再撤快照 */
        if (g_frzHadFocus) SetFocus(g_chatTranscript);
    }
    g_frzHadFocus = FALSE;
    g_frz = FALSE;
    if (g_frzBmp) { DeleteObject(g_frzBmp); g_frzBmp = NULL; }
    if (hwnd && IsWindow(hwnd)) {
        InvalidateRect(hwnd, &g_chatTransRect, FALSE);
        if (!g_inChatPaint) UpdateWindow(hwnd);   /* 快照撤掉、真控件已画好，立刻补一次，别留白 */
    }
}

#ifdef NORTHERN_TEST_HOOKS
/* 量「补间期间正文控件到底重画了几次」：挂在这个 RichEdit 上数 WM_PAINT。
   冻结起效的话，一次开合只该有 1 次（解冻时那一次）；没冻结时会跟着每一帧走。 */
static int g_transPaints;
static LRESULT CALLBACK TransPaintProbe(HWND h, UINT m, WPARAM wp, LPARAM lp,
                                        UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    (void)ref;
    if (m == WM_PAINT) g_transPaints++;
    return DefSubclassProc(h, m, wp, lp);
}
#endif

/* 上一轮布局画过的卡片／控件矩形。几何一变，新旧两块都得重画：
   只刷新位置那块，旧位置留下的带子没人覆盖——正文卡底部短一截、
   输入框上方挂一条滚动条白印子。系统忙的时候（真模型在装显存）这些区域
   会被反复重绘，一会儿是旧几何一会儿是新几何，看着就是「输入框上面一直在闪」。 */
#ifndef NORTHERN_NO_GHOSTFIX
static RECT g_lastCards[6];
static BOOL g_lastCardsValid = FALSE;

static void InvalidateCardRect(HWND hwnd, const RECT *r)
{
    if (r->right - r->left <= 0 || r->bottom - r->top <= 0) return;
    RECT c;
    GetClientRect(hwnd, &c);
    RECT q = *r;
    if (!IntersectRect(&q, &q, &c)) return;
    InflateRect(&q, S(2), S(2));
    InvalidateRect(hwnd, &q, TRUE);
}

/* 卡片平移时，圆角那 2r+3 见方的小块会整个落进「新旧重叠区」：
   按矩形异或就刷不到它，于是每一帧的角都留在界面上——动画期间看到
   一排一排的圆弧就是这么来的（2026-11-18 用户截图，PrintWindow 看不见，
   因为它会把整窗重画一遍；只有抓屏幕真实像素才露出来）。
   所以异或带之外，新旧两圈的四个角块都得单独失效。 */
#if !defined(NORTHERN_NO_CORNERSBAND) && !defined(NORTHERN_OLDDELTA)
static void AddCornerSquares(HRGN *acc, const RECT *r, int rad)
{
    int w = r->right - r->left, h = r->bottom - r->top;
    if (w <= 0 || h <= 0 || rad < 1) return;
    int s = 2 * rad + 3;
    int xs[2] = { r->left - rad - 1, r->right - rad - 1 };
    int ys[2] = { r->top - rad - 1, r->bottom - rad - 1 };
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            HRGN q = CreateRectRgn(xs[i], ys[j], xs[i] + s, ys[j] + s);
            if (!q) continue;
            if (!*acc) {
                *acc = q;
            } else {
                HRGN un = CreateRectRgn(0, 0, 0, 0);
                if (un && CombineRgn(un, *acc, q, RGN_OR) != ERROR) {
                    DeleteObject(*acc);
                    *acc = un;
                } else if (un) {
                    DeleteObject(un);
                }
                DeleteObject(q);
            }
        }
    }
}
#endif /* !NORTHERN_NO_CORNERSBAND */

/* 只刷「这一帧跟上一帧画得不一样」的那一小圈，不刷整块。
   卡片内部是一片纯色，位置平移时重叠的部分画了也是白画；
   实测整窗刷一遍 14ms，一帧里来两遍，动画就被拖成 45ms 一帧（≈22fps）。

   要刷的区域＝(旧矩形撑 2) ∪ (新矩形撑 2)，再挖掉 (旧矩形收 3) ∩ (新矩形收 3)。
   挖掉的那块是两个位置都「离任何边、任何圆角都远」的纯填充区，画出来一样是白的。
   撑 2 是因为 1 像素边框画在矩形沿上（右、下在 x+w、y+h 那一列，属于半开区间之外），
   收 3 是因为上一帧那条边框线正好贴在新矩形的里侧——上一版只把两个矩形都撑开再异或，
   于是「往回缩的那条新边框」和「旧边框」双双落进重叠区没人刷：
   动画期间看到的一排一排圆弧／竖线就是这么来的（2026-11-18 用户截图；
   PrintWindow 看不见它，因为它会先把整窗重画一遍，只有抓屏幕真实像素才露出来）。
   四角另外补 2r+3 见方的小块：那里的像素值取决于「在不在圆角里」，不看矩形重叠。 */
static void InvalidateCardDelta(HWND hwnd, const RECT *a, const RECT *b)
{
    BOOL aEmpty = (a->right - a->left <= 0 || a->bottom - a->top <= 0);
    BOOL bEmpty = (b->right - b->left <= 0 || b->bottom - b->top <= 0);
    if (aEmpty && bEmpty) return;
    if (aEmpty) {
        InvalidateCardRect(hwnd, b);
        return;
    }
    if (bEmpty) {
        InvalidateCardRect(hwnd, a);
        return;
    }
    if (EqualRect(a, b)) {
#ifdef NORTHERN_OLDDELTA
        InvalidateCardRect(hwnd, a);
        InvalidateCardRect(hwnd, b);
        return;
#else
        return;         /* 这一帧跟上一帧画得一模一样，什么都不用刷 */
#endif
    }
#ifdef NORTHERN_OLDDELTA
    /* 第 29 轮上线版的做法，只留来做前后对照：两个矩形都往外撑 2 像素再异或。
       这样「旧矩形那圈边框线」和「往里缩的新边框」都落在异或带之外的重叠区里，
       没有哪一帧负责重画——动画中途的圆弧／竖线残影就是这么来的。 */
    {
        RECT ia = *a, ib = *b;
        InflateRect(&ia, 2, 2);
        InflateRect(&ib, 2, 2);
        HRGN ra = CreateRectRgnIndirect(&ia), rb = CreateRectRgnIndirect(&ib);
        if (ra && rb) {
            CombineRgn(ra, ra, rb, RGN_XOR);
            RECT bx;
            if (GetRgnBox(ra, &bx) != NULLREGION) InvalidateRgn(hwnd, ra, TRUE);
        } else {
            InvalidateCardRect(hwnd, a);
            InvalidateCardRect(hwnd, b);
        }
        if (ra) DeleteObject(ra);
        if (rb) DeleteObject(rb);
        return;
    }
#endif
    RECT ua = *a, ub = *b, sa = *a;
    InflateRect(&ua, 2, 2);
    InflateRect(&ub, 2, 2);
    InflateRect(&sa, -3, -3);
    RECT sb = *b;
    InflateRect(&sb, -3, -3);
    HRGN ru = CreateRectRgnIndirect(&ua), rv = CreateRectRgnIndirect(&ub);
    HRGN safe = CreateRectRgnIndirect(&sa);
    if (!ru || !rv || !safe) {
        if (ru) DeleteObject(ru);
        if (rv) DeleteObject(rv);
        if (safe) DeleteObject(safe);
        InvalidateCardRect(hwnd, a);
        InvalidateCardRect(hwnd, b);
        return;
    }
    CombineRgn(ru, ru, rv, RGN_OR);      /* 两帧各自画过的范围 */
    {
        HRGN inter = CreateRectRgnIndirect(&sb);
        if (inter) {
            CombineRgn(inter, inter, safe, RGN_AND);   /* 两头都是纯填充的部分 */
            CombineRgn(ru, ru, inter, RGN_DIFF);
            DeleteObject(inter);
        }
    }
    DeleteObject(safe);
    HRGN rg = ru;
#ifndef NORTHERN_NO_CORNERSBAND
    AddCornerSquares(&rg, a, S(14));   /* 上一帧留在重叠区里的四个角 */
    AddCornerSquares(&rg, b, S(14));   /* 这一帧要画的四个角 */
#endif
    RECT box;
    if (GetRgnBox(rg, &box) != NULLREGION)
        InvalidateRgn(hwnd, rg, TRUE);
    DeleteObject(rg);
    DeleteObject(rv);
}
#endif

/* 走一帧；还在动返回 TRUE，全部到位返回 FALSE（调用方据此停定时器） */
static BOOL ChatAnimStep(HWND hwnd)
{
#ifdef NORTHERN_TEST_HOOKS
    double t0 = PerfMs();
    AnimClosePending();
    AnimRec *rec = NULL;
    if (g_animRecN < (int)(sizeof(g_animRecs) / sizeof(g_animRecs[0]))) {
        rec = &g_animRecs[g_animRecN];
        g_animCur = g_animRecN;
        rec->t = t0;
        rec->gap = (g_animPrevT > 0.0 ? t0 - g_animPrevT : 0.0);
        for (int q = 0; q < DBG_SEG_N; q++) rec->part[q] = 0.0;
        rec->paint = 0.0;
        rec->paints = 0;
    }
    g_animPrevT = t0;
    for (int q = 0; q < DBG_LAYOUT_N; q++) g_dbgAcc[q] = 0.0;
    g_dbgCur = -1;
#endif
    ULONGLONG nowMs = GetTickCount64();
    double dt = (g_animLastMs && nowMs > g_animLastMs) ? (double)(nowMs - g_animLastMs) : 16.0;
    g_animLastMs = nowMs;
    float s = g_sideAnim;
    if (g_sideT < 1.0f) {
        double d = dt > 24.0 ? 24.0 : dt;     /* 帧被拖长了就慢一点收尾，别跳 */
        g_sideT += (float)(d / SIDE_ANIM_MS);
        if (g_sideT > 1.0f) g_sideT = 1.0f;
        float e = g_sideT * g_sideT * (3.0f - 2.0f * g_sideT);   /* smoothstep */
        float to = g_sideVisible ? 1.0f : 0.0f;
        s = g_sideFrom + (to - g_sideFrom) * e;
        if (g_sideT >= 1.0f) s = to;
    }
    float p = EaseTowardMs(g_panelH, g_modePanelOpen ? (float)PanelFullH() : 0.0f, 0.8f, dt);
    float i = EaseTowardMs(g_inputAnim, (float)g_inputLines, 0.02f, dt);
    BOOL moving = (s != g_sideAnim) || (g_sideT < 1.0f) ||
                  (p != g_panelH) || (i != g_inputAnim);
    g_sideAnim = s;
    g_panelH = p;
    g_inputAnim = i;
    g_layoutQuiet = TRUE;
    ChatLayout(hwnd);
    g_layoutQuiet = FALSE;
    if (!moving) ChatFreezeEnd(hwnd);   /* 到站：把真正文放回去 */
#ifdef NORTHERN_TEST_HOOKS
    if (rec) {
        rec->layout = PerfMs() - t0;
        rec->side = g_sideAnim;
        rec->tx = g_dbgTx;
        for (int q = 0; q < DBG_LAYOUT_N; q++) rec->part[q] = g_dbgAcc[q];
    }
#endif
    return moving;
}

/* 打字时输入卡按需长高／缩回，行数变了就开动画，不再直接重排 */
static void ChatSyncComposerHeight(HWND hwnd)
{
    int want = ChatDesiredInputLines(g_chatInput, g_inputTextW);
    if (want == g_inputLines && g_inputAnim == (float)want) return;
    g_inputLines = want;
    ChatAnimStart(hwnd);
}

static void ChatLayout(HWND hwnd)
{
#ifdef NORTHERN_WEB_UI
    (void)hwnd;
    return;             /* 布局由网页接管 */
#endif
    RECT rc;
    GetClientRect(hwnd, &rc);
    int W = rc.right, H = rc.bottom;
    g_chatLayW = W;
    g_chatLayH = H;
    int m = S(20);

    int chipW = S(92);
    DBG_ON(DBG_MOVE_HEAD);
    int xs = W - m - chipW;
    g_chipRect.left = xs;
    g_chipRect.top = S(10);
    g_chipRect.right = xs + chipW;
    g_chipRect.bottom = S(40);
    MoveIfChanged(g_chatModeChip, xs, S(10), chipW, S(30));

    /* 标题行：标题 | 状态/耗时 | 历史折叠 | 模式 chip，中间不再是空白 */
    int histBtnW = S(72);
    int histBtnX = xs - S(8) - histBtnW;
    MoveIfChanged(g_chatSideToggle, histBtnX, S(10), histBtnW, S(30));

    int titleW = S(96);
    MoveIfChanged(g_chatTitle, m, S(11), titleW, S(26));
    ShowIfChanged(g_chatTitle, TRUE);
    if (g_chatInfo) {
        int infoX = m + titleW + S(6);
        int infoW = histBtnX - S(10) - infoX;
        if (infoW < S(80)) infoW = S(80);
        MoveIfChanged(g_chatInfo, infoX, S(14), infoW, S(22));
        ShowIfChanged(g_chatInfo, TRUE);
    }
    DBG_OFF();

    /* 模式设置面板：卡片高度按动画进度长，正文跟着往下滑，不是一下跳下去 */
    DBG_ON(DBG_PANEL);
    int panelFull = PanelFullH();
    int panelH = (int)(g_panelH + 0.5f);
    if (panelH < 0) panelH = 0;
    float panelR = panelFull > 0 ? (float)panelH / (float)panelFull : 0.0f;
    if (panelR > 1.0f) panelR = 1.0f;
    BOOL panelShown = panelH > S(2);
    int top = S(52);
    if (panelShown) {
        g_modePanelRect.left = m;
        g_modePanelRect.top = S(50);
        g_modePanelRect.right = W - m;
        g_modePanelRect.bottom = S(50) + panelH;
        int px = m + S(16), py = S(50) + S(13);
        MoveIfChanged(g_panelLocal, px, py, S(56), S(28));
        MoveIfChanged(g_panelCloud, px + S(62), py, S(56), S(28));
        MoveIfChanged(g_panelHint, px + S(126), py + S(3),
                      W - m - S(16) - (px + S(126)), S(22));

        if (g_cloudMode) {
        int fx = px + S(50);
        int fw = W - m - S(16) - fx;
        int rowH = S(30), rowGap = S(38), row0 = py + S(42);
        int th = FontTextHeight(g_fontSub);
        int showW = S(64), modelW = S(240), btnW = S(62);

        for (int i = 0; i < 3; i++) {
            int ry = row0 + i * rowGap;
            MoveIfChanged(g_panelLabels[i], px, ry + (rowH - th) / 2, S(44), th);
        }

        int urlY = row0, keyY = row0 + rowGap, mdlY = row0 + 2 * rowGap;
        int eh = FontTextHeight(g_fontSmall) + S(2);
        if (eh > rowH) eh = rowH;
        int editY = (rowH - eh) / 2;

        g_pUrlRect.left = fx; g_pUrlRect.top = urlY;
        g_pUrlRect.right = fx + fw; g_pUrlRect.bottom = urlY + rowH;
        MoveIfChanged(g_panelUrl, fx, urlY + editY, fw, eh);

        g_pKeyRect.left = fx; g_pKeyRect.top = keyY;
        g_pKeyRect.right = fx + fw - showW - S(8); g_pKeyRect.bottom = keyY + rowH;
        MoveIfChanged(g_panelKey, fx, keyY + editY, fw - showW - S(8), eh);
        MoveIfChanged(g_panelShow, fx + fw - showW, keyY, showW, rowH);

        g_pModelRect.left = fx; g_pModelRect.top = mdlY;
        g_pModelRect.right = fx + modelW; g_pModelRect.bottom = mdlY + rowH;
        MoveIfChanged(g_panelModel, fx, mdlY, modelW, rowH);
        MoveIfChanged(g_panelFetch, fx + modelW + S(8), mdlY, btnW, rowH);
        MoveIfChanged(g_panelSave, fx + modelW + S(8) + btnW + S(6), mdlY, btnW, rowH);
        }

        /* 卡片和正文之间的间距也一起长出来，避免最后一帧突然顶开 */
        top = S(50) + panelH + (int)(S(10) * panelR + 0.5f);
        /* 卡片还没长到位时，里面的控件先别露出来，否则会浮在半空 */
        BOOL ready = panelH >= panelFull - 2;
        ChatShowPanelControls(ready, ready && g_cloudMode);
    } else {
        SetRectEmpty(&g_modePanelRect);
        ChatShowPanelControls(FALSE, FALSE);
    }
    DBG_OFF();
    /* 输入卡：默认只有一行高，内容多了才长，最多 6 行；
       省下来的高度全部还给正文 */
    int lh = FontTextHeight(g_fontChatText);
    int sideW = (int)(S(200) * g_sideAnim + 0.5f);
    int gap = (int)(S(10) * g_sideAnim + 0.5f);
    BOOL showSide = g_sideAnim > 0.02f;
    int tx = m + (showSide ? sideW + gap : 0);
    int textW = W - m - (tx + S(14)) - S(14);
    g_inputTextW = textW;
#ifdef NORTHERN_TEST_HOOKS
    g_dbgTx = tx;
#endif

    DBG_ON(DBG_LINES);
    int want = ChatDesiredInputLines(g_chatInput, textW);
    if (want != g_inputLines) {
        /* 动画进行中别拿每帧的中间宽度去改行数：宽度一动行数就翻，
           定时器被自己一帧帧点着，输入卡就在原地反复重画。
           行数只在静止时（或 WM_SIZE／EN_CHANGE 那两条路）重新定目标。 */
        if (!g_layoutQuiet) {
            g_inputLines = want;
            ChatAnimStart(hwnd);
        }
    }
    DBG_OFF();
    float lines = g_inputAnim;
    if (lines < 1.0f) lines = 1.0f;
    if (lines > 6.0f) lines = 6.0f;
    int editH = (int)(lines * lh + S(3));
    int inputH = S(8) + editH;
    int toolbarH = S(30);
    int composerH = inputH + toolbarH + S(12);
    int bottom = H - m;
    int transH = bottom - composerH - S(10) - top;
    if (transH < S(120)) transH = S(120);

    DBG_ON(DBG_MOVE_SIDE);
    if (showSide) {
        g_chatSideRect.left = m;
        g_chatSideRect.top = top;
        g_chatSideRect.right = m + sideW;
        g_chatSideRect.bottom = top + transH;
        /* 卡片窄到放不下控件时只画壳，别让宽度算成负数 */
        if (sideW >= S(70)) {
            MoveIfChanged(g_chatHistLabel, m + S(14), top + S(10), sideW - S(60), S(22));
            MoveIfChanged(g_chatNew, m + sideW - S(14) - S(26), top + S(8), S(26), S(26));
            int listBtnY = top + transH - S(34);
            int delW = (sideW - S(28)) / 2;
#ifdef NORTHERN_TEST_HOOKS
            double _dl = PerfMs();
#endif
            MoveIfChanged(g_chatList, m + S(10), top + S(36),
                          sideW - S(20), transH - S(36) - S(40));
#ifdef NORTHERN_TEST_HOOKS
            g_dbgAcc[DBG_LIST] += PerfMs() - _dl;
#endif
            MoveIfChanged(g_chatDelete, m + S(10), listBtnY, delW, S(28));
            MoveIfChanged(g_chatClearAll, m + S(10) + delW + S(8), listBtnY, delW, S(28));
        }
    } else {
        SetRectEmpty(&g_chatSideRect);
    }
    ChatShowSideControls(g_sideAnim > 0.5f);
    DBG_OFF();

    DBG_ON(DBG_MOVE_MAIN);
#ifndef NORTHERN_NO_FREEZE
    RECT cardOld = g_chatTransRect;      /* 快照偏移按旧的卡片位置算 */
#endif
    g_chatTransRect.left = tx;
    g_chatTransRect.top = top;
    g_chatTransRect.right = W - m;
    g_chatTransRect.bottom = top + transH;

#ifdef NORTHERN_TEST_HOOKS
    double _dt = PerfMs();
#endif
    RECT trWant;
    SetRect(&trWant, tx + S(12), top + S(12), W - m - S(12), top + transH - S(12));
#ifndef NORTHERN_NO_FREEZE
    if (g_layoutQuiet) {
        /* 只挪一两个像素（比如打字让输入卡长高一点）就别冻结了：
           冻结要拍快照、藏控件、整窗补一帧，代价比省下的重画还大。 */
        if (!g_frz && !EqualRect(&g_chatTransWant, &trWant)) {
            int ddx = abs((int)trWant.left - (int)g_chatTransWant.left) +
                      abs((int)trWant.top - (int)g_chatTransWant.top) +
                      abs((int)trWant.right - (int)g_chatTransWant.right) +
                      abs((int)trWant.bottom - (int)g_chatTransWant.bottom);
            if (g_chatTransWant.right > g_chatTransWant.left && ddx >= S(3))
                ChatFreezeBegin(hwnd, &cardOld);
        }
    } else {
        ChatFreezeEnd(hwnd);
    }
#endif
    g_chatTransWant = trWant;
    MoveIfChanged(g_chatTranscript, trWant.left, trWant.top,
                  trWant.right - trWant.left, trWant.bottom - trWant.top);
#ifdef NORTHERN_TEST_HOOKS
    g_dbgAcc[DBG_TR] += PerfMs() - _dt;
#endif

    /* 底部一体式输入卡：上面输入，下面工具条 */
    int composerTop = bottom - composerH;
    g_chatInputRect.left = tx;
    g_chatInputRect.top = composerTop;
    g_chatInputRect.right = W - m;
    g_chatInputRect.bottom = bottom;

#ifdef NORTHERN_TEST_HOOKS
    _dt = PerfMs();
#endif
    MoveIfChanged(g_chatInput, tx + S(14), composerTop + S(8), textW, editH);
    MoveIfChanged(g_chatPlaceholder, tx + S(18), composerTop + S(8) + (editH - S(22)) / 2,
                  textW - S(8), S(22));
#ifdef NORTHERN_TEST_HOOKS
    g_dbgAcc[DBG_INP] += PerfMs() - _dt;
#endif

    int ty = composerTop + inputH + S(2);
    ShowIfChanged(g_chatStart, FALSE);

#ifdef NORTHERN_TEST_HOOKS
    _dt = PerfMs();
#endif
    int sendW = S(34);
    int sendX = W - m - S(6) - sendW;
    MoveIfChanged(g_chatSend, sendX, ty, sendW, toolbarH);

    int modelW = S(200);
    int modelX = sendX - S(8) - modelW;
    MoveIfChanged(g_chatModel, modelX, ty, modelW, toolbarH);
#ifdef NORTHERN_TEST_HOOKS
    g_dbgAcc[DBG_REST] += PerfMs() - _dt;
#endif
    DBG_OFF();

    /* 新旧几何一起刷：卡片矩形和正文／输入框这两个子控件矩形，
       上一轮画在哪、这一轮画在哪，两块都失效，才不会有残带子。
       NORTHERN_NO_GHOSTFIX 只给实测用：关掉它就复现旧行为，好做前后对照。 */
    DBG_ON(DBG_GHOST);
#ifndef NORTHERN_NO_GHOSTFIX
    {
        RECT now[6];
        now[0] = g_chatSideRect;
        now[1] = g_chatTransRect;
        now[2] = g_chatInputRect;
        now[3] = g_modePanelRect;
        SetRect(&now[4], tx + S(12), top + S(12), W - m - S(12), top + transH - S(12));
        SetRect(&now[5], tx + S(14), composerTop + S(8),
                tx + S(14) + textW, composerTop + S(8) + editH);
        if (g_lastCardsValid) {
            for (int i = 0; i < 6; i++) {
                /* 正文卡里贴的是位图快照，整块内容每帧都在平移：只刷「变化的边条」
                   会留下一半旧字（左半边还是上一帧/上一张卡的内容）。冻结期间这张卡
                   整个新旧范围都得刷，反正只是一次 BitBlt。 */
                if (i == 1 && g_frz) {
                    InvalidateCardRect(hwnd, &g_lastCards[i]);
                    InvalidateCardRect(hwnd, &now[i]);
                } else {
                    InvalidateCardDelta(hwnd, &g_lastCards[i], &now[i]);
                }
            }
        }
        memcpy(g_lastCards, now, sizeof(now));
        g_lastCardsValid = TRUE;
    }
#endif
    DBG_OFF();

    /* 动画帧里只失效父窗口，控件由 MoveWindow 自己重画，省掉整窗擦一遍 */
    DBG_ON(DBG_REDRAW);
    if (g_layoutQuiet) {
#ifdef NORTHERN_NO_GHOSTFIX
        /* 旧行为（只用来做对照实测）：整窗失效，每帧把整个客户区重画一遍 */
        RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE);
#else
        /* 上面已经把该刷的边条 Invalidate 过了，这里不用再动整窗 */
#endif
    } else {
        RedrawWindow(hwnd, NULL, NULL,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
    DBG_OFF();
}

/* 这张卡跟本次要补的区域有重叠才画。GDI+ 那条圆角路径带着抗锯齿，
   一张大卡动辄几毫秒，动画帧里能省一张是一张。 */
static void PaintCard(HDC hdc, const RECT *up, RECT *card, BOOL visible,
                      COLORREF fill, COLORREF border)
{
    if (!visible) return;
    if (card->right <= card->left || card->bottom <= card->top) return;
    RECT t;
    if (!IntersectRect(&t, up, card)) return;
#ifdef NORTHERN_OLDPAINT
    DrawRoundRect(hdc, card, S(14), fill, border);
#else
    DrawRoundRectLite(hdc, card, S(14), fill, border);
#endif
}

static void ChatPaint(HWND hwnd)
{
    PAINTSTRUCT ps;
#ifdef NORTHERN_TEST_HOOKS
    double pt0 = PerfMs();
#endif
    g_inChatPaint = TRUE;
    HDC hdc = BeginPaint(hwnd, &ps);
#ifdef NORTHERN_TEST_HOOKS
    {
        double now = PerfMs();
        g_dbgAcc[DBG_P_BEGIN] += now - pt0;
        pt0 = now;
    }
    if (g_dbgBoxN < 4) {
        g_dbgBox[g_dbgBoxN][0] = ps.rcPaint.left;
        g_dbgBox[g_dbgBoxN][1] = ps.rcPaint.top;
        g_dbgBox[g_dbgBoxN][2] = ps.rcPaint.right;
        g_dbgBox[g_dbgBoxN][3] = ps.rcPaint.bottom;
        /* 更新区到底是几个矩形：GDI+ 在非矩形裁剪区上会退化成逐像素判断，
           这是「一帧几十毫秒」的头号嫌疑，所以要把它数出来。 */
        HRGN ur = CreateRectRgn(0, 0, 0, 0);
        if (GetUpdateRgn(hwnd, ur, FALSE) != NULLREGION) {
            static char rgbuf[sizeof(RGNDATAHEADER) + 32 * sizeof(RECT)];
            DWORD need = GetRegionData(ur, (DWORD)sizeof(rgbuf), (RGNDATA *)rgbuf);
            int n = 0;
            if (need && need <= (DWORD)sizeof(rgbuf))
                n = (int)((RGNDATA *)rgbuf)->rdh.nCount;
            else if (need)
                n = 99;
            g_dbgBoxR[g_dbgBoxN] = n;
        }
        DeleteObject(ur);
    }
    g_dbgBoxN++;
#endif
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (rc.right != g_chatLayW || rc.bottom != g_chatLayH) {
        ChatLayout(hwnd);
        GetClientRect(hwnd, &rc);
    }
#ifdef NORTHERN_TEST_HOOKS
    {
        double now = PerfMs();
        g_dbgAcc[DBG_P_OTHER] += now - pt0;
        pt0 = now;
    }
#endif
    /* 只补该补的那块，不再整窗刷一遍底色＋三张卡 */
    RECT up = ps.rcPaint;
    if (up.right <= up.left || up.bottom <= up.top) up = rc;
#ifdef NORTHERN_TEST_HOOKS
    double _pf = pt0;
#endif
    FillRect(hdc, &up, g_brushBg);
#ifdef NORTHERN_TEST_HOOKS
    g_dbgAcc[DBG_P_FILL] += PerfMs() - _pf;
    _pf = PerfMs();
#endif
#ifdef NORTHERN_TEST_HOOKS
/* 每张卡单独计时：想知道掉帧到底是哪一张卡的锅 */
#define CARD_T(slot, ...) do { double _a = PerfMs(); __VA_ARGS__; \
                               g_dbgAcc[slot] += PerfMs() - _a; } while (0)
#else
#define CARD_T(slot, ...) do { __VA_ARGS__; } while (0)
#endif
    CARD_T(DBG_P_SIDE,  PaintCard(hdc, &up, &g_chatSideRect, g_sideAnim > 0.02f,
                                 COL_SIDE_CARD, COL_SIDE_CARD));
    CARD_T(DBG_P_TRANS, PaintCard(hdc, &up, &g_chatTransRect, TRUE, COL_CARD, COL_LINE));
    CARD_T(DBG_P_INPUT, PaintCard(hdc, &up, &g_chatInputRect, TRUE, COL_CARD, COL_LINE));
    CARD_T(DBG_P_PANEL, PaintCard(hdc, &up, &g_modePanelRect, g_panelH > S(2),
                                  COL_CARD, COL_LINE));
#ifdef NORTHERN_TEST_HOOKS
    {
        static int dbgPaintN = 0;
        static int dbgPaintOn = -1;
        if (dbgPaintOn < 0) dbgPaintOn = GetEnvironmentVariableW(L"NORTHERN_PAINT_LOG", NULL, 0) > 0;
        if (dbgPaintOn && dbgPaintN < 400) {
            dbgPaintN++;
            FILE *f = fopen("paint.txt", "a");
            if (f) {
                fprintf(f, "%llu\tup=%d,%d,%d,%d\ttr=%d,%d,%d,%d\tside=%d,%d,%d,%d\t"
                           "in=%d,%d,%d,%d\tpanelH=%.1f\tfrz=%d\n",
                        (unsigned long long)GetTickCount64(),
                        (int)up.left, (int)up.top, (int)up.right, (int)up.bottom,
                        (int)g_chatTransRect.left, (int)g_chatTransRect.top,
                        (int)g_chatTransRect.right, (int)g_chatTransRect.bottom,
                        (int)g_chatSideRect.left, (int)g_chatSideRect.top,
                        (int)g_chatSideRect.right, (int)g_chatSideRect.bottom,
                        (int)g_chatInputRect.left, (int)g_chatInputRect.top,
                        (int)g_chatInputRect.right, (int)g_chatInputRect.bottom,
                        (double)g_panelH, (int)g_frz);
                fclose(f);
            }
        }
    }
#endif
#ifdef NORTHERN_TEST_HOOKS
    {
        double now = PerfMs();
        g_dbgAcc[DBG_P_CARD] += now - _pf;
        _pf = now;
    }
#endif
    /* 补间期间正文是冻结的快照：贴到当前卡片位置，超出卡片的部分裁掉 */
    if (g_frz && g_frzBmp) {
        RECT cr = g_chatTransRect;
        RECT clip = { cr.left + S(4), cr.top + S(4), cr.right - S(4), cr.bottom - S(4) };
        int saved = SaveDC(hdc);
        IntersectClipRect(hdc, clip.left, clip.top, clip.right, clip.bottom);
        HDC mdc = CreateCompatibleDC(hdc);
        if (mdc) {
            HGDIOBJ old = SelectObject(mdc, g_frzBmp);
            BitBlt(hdc, cr.left + g_frzDx, cr.top + g_frzDy,
                   g_frzW, g_frzH, mdc, 0, 0, SRCCOPY);
            SelectObject(mdc, old);
            DeleteDC(mdc);
        }
        RestoreDC(hdc, saved);
    }
    if (g_modePanelOpen && g_panelH >= PanelFullH() - 2 && g_cloudMode) {
        HWND focus = GetFocus();
        RECT chips[3] = { g_pUrlRect, g_pKeyRect, g_pModelRect };
        HWND owns[3] = { g_panelUrl, g_panelKey, g_panelModel };
        for (int i = 0; i < 3; i++) {
            if (!chips[i].right) continue;
            BOOL hot = focus && owns[i] && focus == owns[i];
            RECT f = chips[i];
            if (hot) InflateRect(&f, 1, 1);
            DrawRoundRect(hdc, &f, S(8), COL_FIELD_BG,
                          hot ? COL_ACCENT : COL_FIELD_BG);
        }
    }
    EndPaint(hwnd, &ps);
    g_inChatPaint = FALSE;
#ifdef NORTHERN_TEST_HOOKS
    {
        double now = PerfMs();
        g_dbgAcc[DBG_P_END] += now - _pf;
        g_paintMsAcc += now - pt0;
        g_paintCnt++;
    }
#endif
}

static void FillPanelFromConfig(void)
{
    if (g_panelUrl) SetWindowTextW(g_panelUrl, g_cloudUrl);
    if (g_panelKey) SetWindowTextW(g_panelKey, g_cloudKey);
    if (g_panelModel)
        SetWindowTextW(g_panelModel, g_cloudModel[0] ? g_cloudModel : L"选择模型");
    if (g_panelHint) SetWindowTextW(g_panelHint, L"");
}

static void UpdateModePanel(void)
{
    if (g_chatModeChip)
        SetWindowTextW(g_chatModeChip, g_cloudMode ? L"云端 ▾" : L"本地 ▾");

    BOOL showRows = g_modePanelOpen && g_cloudMode;
    HWND rows[] = {
        g_panelUrl, g_panelKey, g_panelShow, g_panelModel,
        g_panelFetch, g_panelSave,
        g_panelLabels[0], g_panelLabels[1], g_panelLabels[2]
    };
    for (int i = 0; i < (int)(sizeof(rows) / sizeof(rows[0])); i++)
        if (rows[i]) ShowWindow(rows[i], showRows ? SW_SHOW : SW_HIDE);

    if (g_modePanelOpen) {
        if (g_panelHint)
            SetWindowTextW(g_panelHint,
                            g_cloudMode ? L"" : L"本地模型从 model 目录自动读取");
        /* 高度可能因为模式变了，交给动画过渡，别一下跳 */
        ChatAnimStart(g_chatWnd);
    }

    if (g_panelLocal) InvalidateRect(g_panelLocal, NULL, TRUE);
    if (g_panelCloud) InvalidateRect(g_panelCloud, NULL, TRUE);
    if (g_chatModeChip) InvalidateRect(g_chatModeChip, NULL, TRUE);
#ifdef NORTHERN_WEB_UI
    WebUiPushPanel();
#endif
}

static void ShowModePanel(BOOL show)
{
    g_modePanelOpen = show;
    HWND common[] = { g_panelLocal, g_panelCloud, g_panelHint };
    HWND rows[] = {
        g_panelUrl, g_panelKey, g_panelShow, g_panelModel,
        g_panelFetch, g_panelSave,
        g_panelLabels[0], g_panelLabels[1], g_panelLabels[2]
    };
    for (int i = 0; i < (int)(sizeof(common) / sizeof(common[0])); i++)
        if (common[i]) ShowWindow(common[i], show ? SW_SHOW : SW_HIDE);

    if (show) {
        FillPanelFromConfig();
        UpdateModePanel();
    } else {
        for (int i = 0; i < (int)(sizeof(rows) / sizeof(rows[0])); i++)
            if (rows[i]) ShowWindow(rows[i], SW_HIDE);
        ChatAnimStart(g_chatWnd);
    }
#ifdef NORTHERN_WEB_UI
    WebUiPushPanel();
#endif
}

static LRESULT CALLBACK ChatWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        g_chatWnd = hwnd;
#ifdef NORTHERN_WEB_UI
        LoadModelProfiles();
        ChatInitModelCombo();
        UpdateModelLabels();
        WebUiCreate(hwnd);              /* WebView2 接管整个客户区 */
        WebUiShowSplash(hwnd);          /* 页面没出来之前先盖一层启动提示 */
        ChatRefreshList();
#ifdef NORTHERN_WEB_UI
        WebUiPushModels();
        WebUiPushPanel();
        WebUiPushWebSearch();
        WebUiPushTools();
#endif
        if (g_cloudMode) {
            ChatAppendSystem(L"云端模式已就绪。点右上角展开设置，填好接口、密钥和模型就能发送；聊天记录只存在本机。");
        } else {
            ChatAppendSystem(L"本地对话已就绪。直接输入开始聊天，内容只存在本机。");
        }
        if (g_sessionCount > 0)
            ChatAppendSystem(L"左侧是历史对话，点一条可以恢复；右键一条能打开、删除或在文件夹里找到。");
        else
            ChatAppendSystem(L"发过消息后，历史对话会出现在标题旁「历史」面板里，右键一条能打开、删除或在文件夹里找到。");
        if (!g_cloudMode)
            PostMessageW(hwnd, WM_APP_MODEL_START, 0, 0);
        return 0;
#endif
        g_chatInputFocused = FALSE;
        MoveMemoReset();
#ifndef NORTHERN_NO_GHOSTFIX
        g_lastCardsValid = FALSE;   /* 新窗口，上一轮的矩形不算数 */
#endif
        if (!g_fontChatTitle) g_fontChatTitle = MakeFont(12, FW_BOLD, L"Microsoft YaHei UI");
        if (!g_fontChatText) g_fontChatText = MakeFont(11, FW_NORMAL, L"Microsoft YaHei UI");

        g_chatTitle = MakeLabel(hwnd, IDC_CHAT_TITLE, L"Northern", g_fontChatTitle);
        SendMessageW(g_chatTitle, WM_SETFONT, (WPARAM)g_fontChatTitle, TRUE);
        g_chatInfo = MakeLabel(hwnd, IDC_CHAT_INFO, L"", g_fontSub);

        g_chatModel = CreateWindowExW(0, L"COMBOBOX", L"",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                      CBS_DROPDOWNLIST | WS_VSCROLL,
                                      0, 0, 0, 0, hwnd,
                                      (HMENU)(INT_PTR)IDC_CHAT_MODEL, g_hInst, NULL);
        SendMessageW(g_chatModel, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_chatModeChip = MakeButton(hwnd, IDC_CHAT_MODECHIP, L"本地 ▾");
        SendMessageW(g_chatModeChip, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_chatSideToggle = MakeButton(hwnd, IDC_CHAT_SIDEBAR, L"历史 ▾");
        SendMessageW(g_chatSideToggle, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_panelLocal = MakeButton(hwnd, IDC_PM_LOCAL, L"本地");
        g_panelCloud = MakeButton(hwnd, IDC_PM_CLOUD, L"云端");
        SendMessageW(g_panelLocal, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        SendMessageW(g_panelCloud, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_panelLabels[0] = MakeLabel(hwnd, 3, L"接口", g_fontSub);
        g_panelLabels[1] = MakeLabel(hwnd, 3, L"密钥", g_fontSub);
        g_panelLabels[2] = MakeLabel(hwnd, 3, L"模型", g_fontSub);

        g_panelUrl = MakeEdit(hwnd, IDC_PM_URL, L"", 0, g_fontSmall);
        SendMessageW(g_panelUrl, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(9), S(9)));
        SetWindowSubclass(g_panelUrl, PanelFieldProc, 1, IDC_PM_SAVE);
        g_panelKey = MakeEdit(hwnd, IDC_PM_KEY, L"", ES_PASSWORD, g_fontSmall);
        /* 掩码字符显式设成圆点，别用系统的默认星号：
           这样 EM_GETPASSWORDCHAR 能反映真实状态，和「显示」按钮的逻辑一致 */
        SendMessageW(g_panelKey, EM_SETPASSWORDCHAR, 0x25CF, 0);
        SendMessageW(g_panelKey, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(9), S(9)));
        SetWindowSubclass(g_panelKey, PanelFieldProc, 1, IDC_PM_SAVE);
        g_panelShow = MakeButton(hwnd, IDC_PM_SHOW, L"显示");
        SendMessageW(g_panelShow, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_panelModel = MakeButton(hwnd, IDC_PM_MODEL, L"选择模型");
        SendMessageW(g_panelModel, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_panelFetch = MakeButton(hwnd, IDC_PM_FETCH, L"获取");
        g_panelSave = MakeButton(hwnd, IDC_PM_SAVE, L"保存");
        SendMessageW(g_panelFetch, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        SendMessageW(g_panelSave, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);

        g_panelHint = MakeLabel(hwnd, 3, L"", g_fontSub);

        ShowModePanel(FALSE);
        UpdateModePanel();
        if (g_chatStart) EnableWindow(g_chatStart, !g_cloudMode);

        LoadModelProfiles();
        ChatInitModelCombo();
        UpdateModelLabels();

        g_chatHistLabel = MakeLabel(hwnd, IDC_CHAT_HISTLABEL, L"历史对话", g_fontSub);
        g_chatList = CreateWindowExW(0, L"LISTBOX", L"",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                     LBS_NOTIFY | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT,
                                     0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHAT_LIST,
                                     g_hInst, NULL);
        SendMessageW(g_chatList, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
        SendMessageW(g_chatList, LB_SETITEMHEIGHT, 0, S(30));
        SetWindowSubclass(g_chatList, ChatListProc, 1, 0);
        g_chatDelete = MakeButton(hwnd, IDC_CHAT_DELETE, L"删除");
        g_chatClearAll = MakeButton(hwnd, IDC_CHAT_CLEARALL, L"清空全部");

        g_chatNew = MakeButton(hwnd, IDC_CHAT_NEW, L"+");
        SendMessageW(g_chatNew, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        g_chatStart = MakeButton(hwnd, IDC_CHAT_START, L"启动模型");
        SendMessageW(g_chatStart, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        g_chatSend = MakeButton(hwnd, IDC_CHAT_SEND, L"↑");
        SendMessageW(g_chatSend, WM_SETFONT, (WPARAM)g_fontChatTitle, TRUE);

        g_chatHint = MakeLabel(hwnd, IDC_CHAT_HINT,
                               L"Enter 发送，Shift+Enter 换行。第一次会加载模型，约 10–15 秒。", g_fontSub);

        g_chatTranscript = CreateWindowExW(0, L"RICHEDIT50W", L"",
                                           WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                                           ES_MULTILINE | ES_READONLY | ES_NOHIDESEL,
                                           0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHAT_TRANSCRIPT,
                                           g_hInst, NULL);
        if (!g_chatTranscript) {
            g_chatTranscript = CreateWindowExW(0, L"EDIT", L"",
                                               WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                                               ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                               0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHAT_TRANSCRIPT,
                                               g_hInst, NULL);
        }
#ifdef NORTHERN_TEST_HOOKS
        if (g_chatTranscript)
            SetWindowSubclass(g_chatTranscript, TransPaintProbe, 1, 0);
#endif
        SendMessageW(g_chatTranscript, WM_SETFONT, (WPARAM)g_fontChatText, TRUE);
        SendMessageW(g_chatTranscript, EM_SETBKGNDCOLOR, 0, (LPARAM)COL_CARD);
        SendMessageW(g_chatTranscript, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(14), S(14)));


        g_chatInput = CreateWindowExW(0, L"EDIT", L"",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                      ES_MULTILINE | ES_AUTOVSCROLL,
                                      0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHAT_INPUT,
                                      g_hInst, NULL);
        SendMessageW(g_chatInput, WM_SETFONT, (WPARAM)g_fontChatText, TRUE);
        SendMessageW(g_chatInput, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(8), S(8)));
        g_chatPlaceholder = CreateWindowExW(WS_EX_TRANSPARENT, L"STATIC",
                L"输入消息，Enter 发送，Shift+Enter 换行",
                WS_CHILD | WS_VISIBLE | SS_LEFT,
                0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
        SendMessageW(g_chatPlaceholder, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
        SetWindowSubclass(g_chatPlaceholder, ChatPlaceholderProc, 1, 0);

        SetWindowSubclass(g_chatInput, ChatInputProc, 1, 0);
        if (g_chatHint) ShowWindow(g_chatHint, SW_HIDE);
        ChatUpdateSendState();

        ChatRefreshList();
        /* 没有历史就别摆一张空卡片占地方；用户手动开合过就不再自动改 */
        g_sideVisible = (g_sessionCount > 0);
        g_sideUserSet = FALSE;
        /* 补间动画的状态量初始是「全开」，初次布局不走补间，所以这里得把它
           直接按到目标位；否则 0 条历史时按钮写着「历史 ▸」（收起），
           卡片却还是摊开占着 200 逻辑像素（r19 的 A 组就是这么抓出来的）。 */
        g_sideAnim = g_sideVisible ? 1.0f : 0.0f;
        g_sideFrom = g_sideAnim;
        g_sideT = 1.0f;
        ChatLayout(hwnd);
        UpdateSideToggle();
        if (g_cloudMode) {
            ChatAppendSystem(L"云端模式已就绪。点右上角展开设置，填好接口、密钥和模型就能发送；聊天记录只存在本机。");
        } else {
            ChatAppendSystem(L"本地对话已就绪。直接输入开始聊天，内容只存在本机。");
        }
        if (g_sessionCount > 0)
            ChatAppendSystem(L"左侧是历史对话，点一条可以恢复；右键一条能打开、删除或在文件夹里找到。");
        else
            ChatAppendSystem(L"发过消息后，历史对话会出现在标题旁「历史」面板里，右键一条能打开、删除或在文件夹里找到。");
        if (!g_cloudMode)
            PostMessageW(hwnd, WM_APP_MODEL_START, 0, 0);
        SetFocus(g_chatInput);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        POINT pt;
        pt.x = (short)LOWORD(lParam);
        pt.y = (short)HIWORD(lParam);
        /* chip 上下那点空隙不属于输入框，点它也要能聚焦到输入框 */
        if (g_modePanelOpen && g_cloudMode) {
            if (g_panelUrl && PtInRect(&g_pUrlRect, pt)) {
                SetFocus(g_panelUrl);
                return 0;
            }
            if (g_panelKey && PtInRect(&g_pKeyRect, pt)) {
                SetFocus(g_panelKey);
                return 0;
            }
        }
        if (g_modePanelOpen && !PtInRect(&g_modePanelRect, pt) &&
            !PtInRect(&g_chipRect, pt))
            ShowModePanel(FALSE);
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE && g_modePanelOpen) {
            ShowModePanel(FALSE);
            return 0;
        }
        break;

    case WM_SIZE:
#ifdef NORTHERN_WEB_UI
        WebUiOnSize(hwnd);
        return 0;
#endif
        ChatLayout(hwnd);
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        mmi->ptMinTrackSize.x = S(860);
        mmi->ptMinTrackSize.y = S(600);
        return 0;
    }

    case WM_PAINT:
#ifdef NORTHERN_WEB_UI
        return DefWindowProcW(hwnd, msg, wParam, lParam);   /* 画面全在 WebView2 里 */
#endif
        ChatPaint(hwnd);
        return 0;

    case WM_ERASEBKGND: {
        /* 这里再刷一遍整窗，ChatPaint 紧跟着还要按更新区画一次——动画帧里
           等于白擦两遍。背景统一交给 ChatPaint。 */
        (void)wParam;
        return 1;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        if (ctl == g_panelUrl || ctl == g_panelKey) {
            SetBkMode(hdc, OPAQUE);
            SetBkColor(hdc, COL_FIELD_BG);
            SetTextColor(hdc, COL_MUTED);
            return (LRESULT)g_brushField;
        }
        BOOL onCard = (ctl == g_chatHistLabel || ctl == g_chatPlaceholder ||
                       GetDlgCtrlID(ctl) == 3);
        if (ctl == g_chatHistLabel) {           /* 侧栏标签用侧栏底色，别露一块白 */
            SetBkMode(hdc, OPAQUE);
            SetBkColor(hdc, COL_SIDE_CARD);
            SetTextColor(hdc, COL_MUTED);
            return (LRESULT)g_brushSide;
        }
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, onCard ? COL_CARD : COL_BG);
        if (ctl == g_chatInfo || ctl == g_chatHint || ctl == g_chatHistLabel ||
            ctl == g_chatPlaceholder || ctl == g_lblModel2 || GetDlgCtrlID(ctl) == 3)
            SetTextColor(hdc, COL_MUTED);
        else
            SetTextColor(hdc, COL_TEXT);
        return (LRESULT)(onCard ? g_brushCard : g_brushBg);
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        if (ctl == g_panelUrl || ctl == g_panelKey) {
            SetTextColor(hdc, COL_TEXT);
            SetBkColor(hdc, COL_FIELD_BG);
            return (LRESULT)g_brushField;
        }
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_CARD);
        return (LRESULT)g_brushCard;
    }

    case WM_CTLCOLORLISTBOX:
        return (LRESULT)g_brushSide;   /* 历史列表在 243 侧栏里 */

    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, COL_CARD);
        SetTextColor(hdc, COL_TEXT);
        return (LRESULT)g_brushCard;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == IDC_CHAT_SEND) {
            ChatSend();
        } else if (id == IDC_CHAT_NEW) {
            ChatNewSession();
            SetFocus(g_chatInput);
        } else if (id == IDC_CHAT_START) {
            if (LocalServerRunning()) {
                ChatAppendSystem(L"✓ 本地模型已就绪，可以发送了。");
            } else {
                EnsureLocalServer();
                ChatAppendSystem(L"正在后台加载本地模型，约 10–15 秒，就绪后会提示。");
                ChatWaitModel();
            }
        } else if (id == IDC_CHAT_INPUT && code == EN_CHANGE) {
            ChatUpdatePlaceholder();
            ChatUpdateSendState();
            ChatSyncComposerHeight(hwnd);
        } else if (id == IDC_CHAT_INPUT && code == EN_SETFOCUS) {
            g_chatInputFocused = TRUE;
            ChatUpdatePlaceholder();
        } else if (id == IDC_CHAT_INPUT && code == EN_KILLFOCUS) {
            g_chatInputFocused = FALSE;
            ChatUpdatePlaceholder();
        } else if (id == IDC_CHAT_MODECHIP) {
            ShowModePanel(!g_modePanelOpen);
        } else if (id == IDC_CHAT_SIDEBAR) {
            g_sideVisible = !g_sideVisible;
            g_sideUserSet = TRUE;
            UpdateSideToggle();
            ChatSideAnimBegin(hwnd);
            SetFocus(g_chatInput);
        } else if (id == IDC_PM_LOCAL) {
            SetCloudMode(FALSE);
            UpdateModePanel();
        } else if (id == IDC_PM_CLOUD) {
            SetCloudMode(TRUE);
            UpdateModePanel();
        } else if (id == IDC_PM_SHOW) {
            static BOOL shown = FALSE;
            shown = !shown;
            SendMessageW(g_panelKey, EM_SETPASSWORDCHAR, shown ? 0 : 0x25CF, 0);
            SetWindowTextW(g_panelShow, shown ? L"隐藏" : L"显示");
            InvalidateRect(g_panelKey, NULL, TRUE);
        } else if (id == IDC_PM_MODEL) {
            HMENU menu = CreatePopupMenu();
            if (menu) {
                for (int i = 0; i < g_cloudModelCount; i++)
                    AppendMenuW(menu, MF_STRING, i + 1, g_cloudModels[i]);
                if (g_cloudModelCount == 0)
                    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"（先获取模型）");
                RECT r;
                GetWindowRect(g_panelModel, &r);
                int pick = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTALIGN,
                                               r.right, r.bottom, 0, hwnd, NULL);
                DestroyMenu(menu);
                if (pick > 0 && pick <= g_cloudModelCount) {
                    StringCchCopyW(g_cloudModel, 128, g_cloudModels[pick - 1]);
                    SetWindowTextW(g_panelModel, g_cloudModel);
                }
            }
        } else if (id == IDC_PM_FETCH) {
            WCHAR url[512], key[512], err[160] = L"";
            GetWindowTextW(g_panelUrl, url, 512);
            GetWindowTextW(g_panelKey, key, 512);
            TrimW(url);
            int n = FetchCloudModels(url, key, err, 160);
            if (n > 0) {
                StringCchCopyW(g_cloudModel, 128, g_cloudModels[0]);
                SetWindowTextW(g_panelModel, g_cloudModel);
                SaveCloudModels();
                if (g_cloudMode) {
                    SaveCloudConfig();
                    ChatInitModelCombo();
                    UpdateModelLabels();
                }
                WCHAR okmsg[96];
                StringCchPrintfW(okmsg, 96, L"已获取 %d 个模型", n);
                if (g_panelHint) SetWindowTextW(g_panelHint, okmsg);
            } else if (g_panelHint) {
                SetWindowTextW(g_panelHint, err);
            }
        } else if (id == IDC_PM_SAVE) {
            WCHAR url[512], key[512], vh[256], vp[512];
            int vport = 0;
            BOOL vtls = FALSE;
            GetWindowTextW(g_panelUrl, url, 512);
            GetWindowTextW(g_panelKey, key, 512);
            TrimW(url);
            TrimW(key);
            if (!ParseEndpoint(url, vh, 256, &vport, &vtls, vp, 512)) {
                if (g_panelHint) SetWindowTextW(g_panelHint, L"地址要写成完整的 http(s)://主机/路径");
                return 0;
            }
            StringCchCopyW(g_cloudUrl, 512, url);
            StringCchCopyW(g_cloudKey, 512, key);
            SaveCloudConfig();
            if (!g_cloudMode) SetCloudMode(TRUE);
            ChatInitModelCombo();
            UpdateModelLabels();
            UpdateModePanel();
            if (g_panelHint) SetWindowTextW(g_panelHint, L"已保存");
        } else if (id == IDC_CHAT_MODEL && code == CBN_SELCHANGE) {
            ChatSwitchModel((int)SendMessageW(g_chatModel, CB_GETCURSEL, 0, 0));
            SetFocus(g_chatInput);
        } else if (id == IDC_CHAT_LIST && code == LBN_SELCHANGE) {
            if (g_chatBusy) {
                ChatAppendSystem(L"正在生成回复，完成后再切换会话。");
                ChatRefreshList();
                return 0;
            }
            int idx = (int)SendMessageW(g_chatList, LB_GETCURSEL, 0, 0);
            if (idx >= 0 && idx < g_sessionCount &&
                wcscmp(g_sessions[idx].id, g_chatSession) != 0)
                ChatLoadSession(g_sessions[idx].id);
            SetFocus(g_chatInput);
        } else if (id == IDC_CHAT_DELETE) {
            ChatDeleteSelected();
        } else if (id == IDC_CHAT_CLEARALL) {
            ChatClearAllSessions();
        } else if ((id == IDC_PM_URL || id == IDC_PM_KEY) &&
                   (code == EN_SETFOCUS || code == EN_KILLFOCUS)) {
            if (g_modePanelOpen) InvalidateRect(hwnd, &g_modePanelRect, TRUE);
        } else if (id == IDC_PM_MODEL && (code == BN_SETFOCUS || code == BN_KILLFOCUS)) {
            if (g_modePanelOpen) InvalidateRect(hwnd, &g_modePanelRect, TRUE);
        }
        return 0;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT *dis = (DRAWITEMSTRUCT *)lParam;
        if (dis->CtlID == IDC_CHAT_LIST)
            DrawChatListItem(dis);
        else
            DrawButtonItem(dis);
        return TRUE;
    }

#ifdef NORTHERN_TEST_HOOKS
    case WM_APP_TEST_SELMODEL:
        /* 测试专用：把下拉选中改成 lParam 指的那个模型，再走正常切换流程 */
        if (g_chatModel) SendMessageW(g_chatModel, CB_SETCURSEL, (WPARAM)lParam, 0);
        ChatSwitchModel((int)lParam);
        return 0;
#ifdef NORTHERN_WEB_UI
    case WM_APP + 60:
        /* Web UI 测试：执行 NORTHERN_TIMING_DIR\js_cmd.json 里的那条网页消息 */
        WebUiTestJsCmd();
        return 0;
    case WM_APP + 61:
        /* Web UI 测试：把网页 body.innerText 写到 NORTHERN_TIMING_DIR\dom.txt */
        WebUiDumpDom();
        return 0;
    case WM_APP + 62:
        /* Web UI 测试：执行 js_run.js，结果写 dom.txt */
        WebUiRunJsFile();
        return 0;
#endif
    case WM_APP_TEST_FLUSH:
        TestFlush(hwnd);
        return 0;
    case WM_APP_TEST_ANIMRESET:
        AnimClosePending();
        g_animRecN = 0;
        g_animPrevT = -1.0;
        g_paintMsAcc = 0.0;
        g_paintCnt = 0;
        g_dbgBoxN = 0;
        for (int q = DBG_LAYOUT_N; q < DBG_SEG_N; q++) g_dbgAcc[q] = 0.0;
        return 0;
    case WM_APP_TEST_ANIMDUMP:
        AnimDump(hwnd);
        return 0;
    case WM_APP_TEST_ANIMHOLD: {
        /* 把补间钉死在给定比例（lParam＝千分比），定时器停掉，中间几何就一直
           摆在屏幕上。这样能把「界面上现在这个样子」和「同一几何整窗重画之后」
           做对照——旧帧留下的圆弧只有这么量才露得出来：PrintWindow 自己会把
           整窗重画一遍，落定状态又会被最后一次非补间布局刷干净，两头都看不见。 */
        KillTimer(hwnd, TIMER_LAYOUT_ANIM);
        float f = (float)lParam / 1000.0f;
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;
        float to = g_sideVisible ? 1.0f : 0.0f;
        float from = to > 0.5f ? 0.0f : 1.0f;
        float e = f * f * (3.0f - 2.0f * f);
        g_sideFrom = from;
        g_sideT = 1.0f;
        g_sideAnim = from + (to - from) * e;
        g_panelH = (g_modePanelOpen ? (float)PanelFullH() : 0.0f) * e;   /* 面板也一起钉 */
        g_layoutQuiet = TRUE;
        ChatLayout(hwnd);
        g_layoutQuiet = FALSE;
        return 0;
    }
    case WM_APP_TEST_TRANSPAINT:
        if (wParam == 0) { g_transPaints = 0; return 0; }
        return g_transPaints;
    case WM_APP_TEST_CARDS: {
        /* 把四张卡的矩形＋客户区在屏幕上的位置写出来，
           截图对照脚本据此精确裁到角上，不用猜坐标。 */
        WCHAR dir[MAX_PATH];
        if (GetEnvironmentVariableW(L"NORTHERN_TIMING_DIR", dir, MAX_PATH) > 0 && dir[0]) {
            WCHAR path[MAX_PATH];
            StringCchPrintfW(path, MAX_PATH, L"%ls\\cards.txt", dir);
            FILE *fp = _wfopen(path, L"w");
            if (fp) {
                RECT wr, cr;
                POINT pt = { 0, 0 };
                GetWindowRect(hwnd, &wr);
                GetClientRect(hwnd, &cr);
                ClientToScreen(hwnd, &pt);
                fprintf(fp, "win=%d,%d,%d,%d client=%d,%d org=%d,%d dpi=%d anim=%.3f\n",
                        (int)wr.left, (int)wr.top, (int)wr.right, (int)wr.bottom,
                        (int)cr.right, (int)cr.bottom,
                        (int)pt.x, (int)pt.y, g_dpi, (double)g_sideAnim);
                fprintf(fp, "side=%d,%d,%d,%d\n", (int)g_chatSideRect.left,
                        (int)g_chatSideRect.top, (int)g_chatSideRect.right,
                        (int)g_chatSideRect.bottom);
                fprintf(fp, "trans=%d,%d,%d,%d\n", (int)g_chatTransRect.left,
                        (int)g_chatTransRect.top, (int)g_chatTransRect.right,
                        (int)g_chatTransRect.bottom);
                fprintf(fp, "input=%d,%d,%d,%d\n", (int)g_chatInputRect.left,
                        (int)g_chatInputRect.top, (int)g_chatInputRect.right,
                        (int)g_chatInputRect.bottom);
                fprintf(fp, "panel=%d,%d,%d,%d\n", (int)g_modePanelRect.left,
                        (int)g_modePanelRect.top, (int)g_modePanelRect.right,
                        (int)g_modePanelRect.bottom);
                fclose(fp);
            }
        }
        return 0;
    }
#endif

    case WM_APP_MODEL_START:
        /* 窗口已经画出来了再拉起本地服务，启动过程不挡界面 */
#ifdef NORTHERN_TEST_HOOKS
        TestStage("start:enter");
#endif
        if (!g_cloudMode) {
            InvalidateLocalProbe();
#ifdef NORTHERN_TEST_HOOKS
            TestStage("start:probe");
#endif
            if (LocalServerRunning()) {
                ChatAppendSystem(L"✓ 本地模型已就绪，可以发送了。");
            } else {
                EnsureLocalServer();
#ifdef NORTHERN_TEST_HOOKS
                TestStage("start:spawn");
#endif
                ChatAppendSystem(L"正在后台加载本地模型，约 10–15 秒，就绪后会提示，这期间可以先打字。");
                ChatWaitModel();
#ifdef NORTHERN_TEST_HOOKS
                TestStage("start:waitQueued");
#endif
            }
        }
        return 0;

    case WM_APP_CHAT_MODEL:
        g_chatWaitActive = FALSE;
        if (g_chatInfo) SetWindowTextW(g_chatInfo, L"");
        if (g_cloudMode)
            return 0;
        if (wParam == 1) {
            ChatAppendSystem(L"✓ 本地模型已就绪，可以发送了。");
        } else if (wParam == 2) {
            WCHAR note[320];
            StringCchPrintfW(note, 320,
                L"模型没起来，刚启动就退出了（退出码 %lu）。原因写在 %ls，把这条发给我也行。",
                (unsigned long)(DWORD)(DWORD_PTR)lParam, EngineLogNote());
            ChatAppendSystem(note);
        } else {
            WCHAR note[320];
            StringCchPrintfW(note, 320,
                L"模型 90 秒还没就绪，点「启动模型」重试；加载进度和报错写在 %ls。", EngineLogNote());
            ChatAppendSystem(note);
        }
        return 0;

    case WM_TIMER:
#ifdef NORTHERN_WEB_UI
        if (wParam == 4711) {
            WebUiTickSplash();
            return 0;
        }
#endif
        if (wParam == TIMER_LAYOUT_ANIM) {
            /* 补间一帧；三个值都到位就把定时器停掉，平时不占 CPU */
            if (!ChatAnimStep(hwnd)) KillTimer(hwnd, TIMER_LAYOUT_ANIM);
            return 0;
        }
        if (wParam == TIMER_LOCAL_IDLE) {
            KillTimer(hwnd, TIMER_LOCAL_IDLE);
            if (g_cloudMode && g_modelOwned) {
                StopLocalServerBackground(FALSE);
                ChatAppendSystem(L"本地模型空转 5 分钟，已释放显存；要用点「本地」会自动重载。");
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_APP_CHAT_DELTA: {
        ChatDeltaMsg *dm = (ChatDeltaMsg *)lParam;
        if (!dm) return 0;
        if (wcscmp(dm->session, g_chatSession) != 0) {
            free(dm);       /* 后台会话的流式内容不进当前视图 */
            return 0;
        }
        WCHAR *w = dm->text;
        if (!w[0]
#ifdef NORTHERN_WEB_UI
            || !g_streamActive
#else
            || !g_streamActive || !g_chatTranscript || !IsWindow(g_chatTranscript)
#endif
        ) {
            free(dm);
            return 0;
        }
        if (!g_streamHeadDone) {
            ChatAppendRun(L"AI：", 3, COL_ACCENT, TRUE, FALSE, FALSE, 11);
            g_streamStart = TransEndIndex();
            g_streamHeadDone = TRUE;
            g_streamTFirst = GetTickCount();
            g_stBold = g_stItalic = FALSE;
            g_stStar = 0;
            if (g_chatInfo) SetWindowTextW(g_chatInfo, L"正在生成…");
        }
        g_scrollToEnd = ChatNearBottom();
        int n = (int)wcslen(w);
        ChatStreamAppend(w);
        g_streamChars += n;
        if (g_scrollToEnd) SendMessageW(g_chatTranscript, EM_SCROLLCARET, 0, 0);
        free(dm);
        return 0;
    }

    case WM_APP_CHAT_REPLY: {
        ChatReply *rep = (ChatReply *)lParam;
        BOOL ok = (BOOL)wParam;
        BOOL current = !rep || !rep->session[0] || !wcscmp(rep->session, g_chatSession);
        if (rep && rep->session[0]) JobRemove(rep->session);
        else g_chatBusy = JobCount() > 0;
#ifdef NORTHERN_WEB_UI
        WebUiBusy(JobBusyFor(g_chatSession));
#endif
        EnableWindow(g_chatSend, TRUE);

        if (rep && !current) {
            /* 后台会话完成：答案写回它自己的记录，不碰当前界面 */
            if (ok && rep->text) {
                WCHAR *b2 = NULL;
                WCHAR ops[3][80];
                SplitOptions(rep->text, &b2, ops);
                SaveReplyToSession(rep->session, b2 ? b2 : rep->text);
                free(b2);
            } else if (rep->text) {
                SaveReplyToSession(rep->session, rep->text);
            }
            ChatRefreshList();
#ifdef NORTHERN_WEB_UI
            ChatAppendSystem(L"· 另一个会话的回复已完成，切回那个会话就能看到。");
#endif
            if (JobCount() == 0) {
                g_streamActive = FALSE;
                g_streamHeadDone = FALSE;
            }
            free(rep->text);
            free(rep);
            return 0;
        }

        if (rep) {
            g_scrollToEnd = ChatNearBottom();
#ifdef NORTHERN_WEB_UI
            if (ok && rep->text) {
                /* 网页里流式那段已经上过格式了：先撤掉，再按 markdown 重排一次 */
                WCHAR *body = NULL;
                WCHAR opts[3][80];
                int optN = SplitOptions(rep->text, &body, opts);
                const WCHAR *disp = body ? body : rep->text;
                WebUiStreamReset();
                if (g_streamActive && g_streamHeadDone)
                    ChatAppendMarkdown(L"", disp, COL_TEXT);
                else
                    ChatAppendAI(disp);
                if (optN > 0) WebUiAppendOptions(optN, opts);
                ChatAddMsg(L"assistant", disp);
                free(body);
                ChatSaveSession();
                ChatShowStat(rep->text);
                if (rep->stopped)
                    ChatAppendSystem(L"已停止生成。");
                else if (rep->truncated)
                    ChatAppendSystem(L"回答在中途断了，上面是没说完的部分。");
            } else {
                WebUiStreamReset();
                ChatAppendSystem(rep->text ? rep->text : L"生成失败。");
            }
#else
            if (ok && rep->text) {
                BOOL redrawn = FALSE;
                WCHAR *body = NULL;
                WCHAR opts[3][80];
                int optN = SplitOptions(rep->text, &body, opts);
                (void)optN;
                const WCHAR *disp = body ? body : rep->text;
                int tlen = TransEndIndex();
                if (g_streamActive && g_streamHeadDone &&
                    g_streamStart >= 0 && g_streamStart <= tlen) {
                    /* 流式阶段是纯文本，收完把这段换成 markdown 版 */
                    SendMessageW(g_chatTranscript, EM_SETSEL,
                                 (WPARAM)g_streamStart, (LPARAM)-1);
                    SendMessageW(g_chatTranscript, EM_REPLACESEL, FALSE, (LPARAM)L"");
                    ChatAppendMarkdown(L"", disp, COL_TEXT);
                    redrawn = TRUE;
                }
                if (!redrawn) ChatAppendAI(disp);
                ChatAddMsg(L"assistant", disp);
                free(body);
                ChatSaveSession();
                ChatShowStat(rep->text);
                if (rep->stopped)
                    ChatAppendSystem(L"已停止生成。");
                else if (rep->truncated)
                    ChatAppendSystem(L"回答在中途断了，上面是没说完的部分。");
            } else {
                if (g_streamActive && g_streamHeadDone) {
                    /* 半截正文连同「AI：」一起擦掉，只留一句提示 */
                    int head = g_streamStart - 3;
                    if (head < 0) head = 0;
                    SendMessageW(g_chatTranscript, EM_SETSEL, (WPARAM)head, (LPARAM)-1);
                    SendMessageW(g_chatTranscript, EM_REPLACESEL, FALSE, (LPARAM)L"");
                }
                ChatAppendSystem(rep->text ? rep->text : L"生成失败。");
                if (g_chatInfo) SetWindowTextW(g_chatInfo, L"");
            }
#endif
            g_streamActive = FALSE;
            g_streamHeadDone = FALSE;
            free(rep->text);
            free(rep);
        } else {
            g_streamActive = FALSE;
            g_streamHeadDone = FALSE;
            if (g_chatInfo) SetWindowTextW(g_chatInfo, L"");
        }
        SetFocus(g_chatInput);
        return 0;
    }

    case WM_CLOSE:
        if (g_chatMsgCount) ChatSaveSession();
        DestroyWindow(hwnd);
        if (g_hMain && IsWindow(g_hMain)) DestroyWindow(g_hMain);
        return 0;

    case WM_DESTROY:
        McpStopAll();
        KillTimer(hwnd, TIMER_LAYOUT_ANIM);
        if (g_frzBmp) { DeleteObject(g_frzBmp); g_frzBmp = NULL; }
        g_frz = FALSE;
        ChatFreeMsgs();
        g_chatWaitActive = FALSE;
        g_chatWnd = NULL;
        g_chatTranscript = NULL;
        g_chatInput = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void OpenChatWindow(void)
{
    if (g_chatWnd && IsWindow(g_chatWnd)) {
        ShowWindow(g_chatWnd, SW_SHOWNORMAL);
        SetForegroundWindow(g_chatWnd);
        if (g_hMain) ShowWindow(g_hMain, SW_HIDE);
        return;
    }

    int w = S(1000), h = S(680);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + (work.right - work.left - w) / 2;
    int y = work.top + (work.bottom - work.top - h) / 2;

#ifdef NORTHERN_NOCOMPOSITE
    /* 只给实测用：关掉整窗合成，看那 36ms 是不是 DWM 重定向表面要的 */
    HWND hwnd = CreateWindowExW(0, L"NaLangChatWnd", L"Northern 对话",
#else
    HWND hwnd = CreateWindowExW(WS_EX_COMPOSITED, L"NaLangChatWnd", L"Northern 对话",
#endif
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                x, y, w, h, NULL, NULL, g_hInst, NULL);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        if (g_hMain) ShowWindow(g_hMain, SW_HIDE);
    } else {
        WCHAR msg[160];
        StringCchPrintfW(msg, 160,
                         L"[错误] 打开本地对话失败，错误码 %lu（聊天窗口类注册：%d）。",
                         GetLastError(), g_chatClassOk);
        AppendLog(msg);
    }
}

/* ---------------- 界面工具 ---------------- */

static void SetStatus(StatusKind kind, const WCHAR *text)
{
    g_statusKind = kind;
    if (text) {
        StringCchCopyW(g_statusText, 64, text);
        if (g_hMain && IsWindow(g_hMain)) InvalidateRect(g_hMain, &g_statusRect, FALSE);
    }
}

static void SetFooter(const WCHAR *text)
{
    if (g_footer) SetWindowTextW(g_footer, text);
}

static void UpdateButtons(void)
{
    BOOL idle = !g_running && !g_checking;
    if (g_btnStart) EnableWindow(g_btnStart, idle);
    if (g_btnStop) EnableWindow(g_btnStop, g_running);
    if (g_btnCheck) EnableWindow(g_btnCheck, idle);
    if (g_btnTg) EnableWindow(g_btnTg, g_botUser[0] != 0);
}

static HFONT MakeFont(int pt, int weight, const WCHAR *face)
{
    return CreateFontW(-MulDiv(pt, g_dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static HWND MakeLabel(HWND parent, int id, const WCHAR *text, HFONT font)
{
    HWND h = CreateWindowExW(0, L"STATIC", text,
                             WS_CHILD | WS_VISIBLE | SS_LEFT,
                             0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, g_hInst, NULL);
    if (h && font) SendMessageW(h, WM_SETFONT, (WPARAM)font, TRUE);
    return h;
}

static HWND MakeEdit(HWND parent, int id, const WCHAR *text, DWORD extraStyle, HFONT font)
{
    HWND h = CreateWindowExW(0, L"EDIT", text,
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT |
                             ES_AUTOHSCROLL | extraStyle,
                             0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, g_hInst, NULL);
    if (h && font) SendMessageW(h, WM_SETFONT, (WPARAM)font, TRUE);
    return h;
}

static LRESULT CALLBACK ButtonHoverProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                        UINT_PTR id, DWORD_PTR ref)
{
    (void)id;
    (void)ref;
    if (msg == WM_MOUSEMOVE) {
        if (g_hoverHwnd != h) {
            HWND old = g_hoverHwnd;
            g_hoverHwnd = h;
            g_hoverBtn = (int)GetDlgCtrlID(h);
            if (old && IsWindow(old)) InvalidateRect(old, NULL, TRUE);
            InvalidateRect(h, NULL, TRUE);
            TRACKMOUSEEVENT tme;
            memset(&tme, 0, sizeof(tme));
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = h;
            TrackMouseEvent(&tme);
        }
    } else if (msg == WM_MOUSELEAVE) {
        if (g_hoverHwnd == h) {
            g_hoverHwnd = NULL;
            g_hoverBtn = 0;
            InvalidateRect(h, NULL, TRUE);
        }
    } else if (msg == WM_NCDESTROY) {
        if (g_hoverHwnd == h) {
            g_hoverHwnd = NULL;
            g_hoverBtn = 0;
        }
        RemoveWindowSubclass(h, ButtonHoverProc, 1);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

static HWND MakeButton(HWND parent, int id, const WCHAR *text)
{
    HWND h = CreateWindowExW(0, L"BUTTON", text,
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                             0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, g_hInst, NULL);
    if (h) {
        SendMessageW(h, WM_SETFONT, (WPARAM)g_fontBase, TRUE);
        SetWindowSubclass(h, ButtonHoverProc, 1, 0);
    }
    return h;
}

/* ---- 圆角抗锯齿：GDI+ 平面 API（动态加载，失败退回 GDI） ---- */
typedef struct { DWORD ver; void *dbg; BOOL sbt; BOOL sec; } GpStartupInput;
static HMODULE gpDll;
static ULONG_PTR gpToken;
static BOOL gpTried = FALSE;
static int (WINAPI *GpStartup)(ULONG_PTR *, const GpStartupInput *, void *);
static void (WINAPI *GpShutdown)(ULONG_PTR);
static int (WINAPI *GpFromHDC)(HDC, void **);
static int (WINAPI *GpDelGraphics)(void *);
static int (WINAPI *GpCreatePath)(int, void **);
static int (WINAPI *GpDelPath)(void *);
static int (WINAPI *GpStartFigure)(void *);
static int (WINAPI *GpCloseFigure)(void *);
static int (WINAPI *GpArc)(void *, float, float, float, float, float, float);
static int (WINAPI *GpLine)(void *, float, float, float, float);
static int (WINAPI *GpSetClipRect)(void *, float, float, float, float, int);
static int (WINAPI *GpSolidFill)(DWORD, void **);
static int (WINAPI *GpDelBrush)(void *);
static int (WINAPI *GpFillPath)(void *, void *, void *);
static int (WINAPI *GpCreatePen)(DWORD, float, int, void **);
static int (WINAPI *GpDelPen)(void *);
static int (WINAPI *GpDrawPath)(void *, void *, void *);
static int (WINAPI *GpSmoothing)(void *, int);

static void GpInit(void)
{
    if (gpTried) return;
    gpTried = TRUE;
    gpDll = LoadLibraryW(L"gdiplus.dll");
    if (!gpDll) return;
#define GP_FN(var, name) var = (void *)GetProcAddress(gpDll, name)
    GP_FN(GpStartup, "GdiplusStartup");
    GP_FN(GpShutdown, "GdiplusShutdown");
    GP_FN(GpFromHDC, "GdipCreateFromHDC");
    GP_FN(GpDelGraphics, "GdipDeleteGraphics");
    GP_FN(GpCreatePath, "GdipCreatePath");
    GP_FN(GpDelPath, "GdipDeletePath");
    GP_FN(GpStartFigure, "GdipStartPathFigure");
    GP_FN(GpCloseFigure, "GdipClosePathFigure");
    GP_FN(GpArc, "GdipAddPathArc");
    GP_FN(GpLine, "GdipAddPathLine");
    GP_FN(GpSetClipRect, "GdipSetClipRect");
    GP_FN(GpSolidFill, "GdipCreateSolidFill");
    GP_FN(GpDelBrush, "GdipDeleteBrush");
    GP_FN(GpFillPath, "GdipFillPath");
    GP_FN(GpCreatePen, "GdipCreatePen1");
    GP_FN(GpDelPen, "GdipDeletePen");
    GP_FN(GpDrawPath, "GdipDrawPath");
    GP_FN(GpSmoothing, "GdipSetSmoothingMode");
#undef GP_FN
    if (!GpStartup || !GpFromHDC || !GpCreatePath || !GpArc) {
        FreeLibrary(gpDll);
        gpDll = NULL;
        return;
    }
    GpStartupInput in;
    memset(&in, 0, sizeof(in));
    in.ver = 1;
    if (GpStartup(&gpToken, &in, NULL) != 0) {
        FreeLibrary(gpDll);
        gpDll = NULL;
    }
}

static DWORD GpArgb(COLORREF c)
{
    return 0xFF000000 | ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
}

static void RoundRectGdi(HDC hdc, RECT *rc, int radius, COLORREF fill, COLORREF border)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBr = SelectObject(hdc, br);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    RoundRect(hdc, rc->left, rc->top, rc->right, rc->bottom, radius, radius);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

static void DrawRoundRect(HDC hdc, RECT *rc, int radius, COLORREF fill, COLORREF border)
{
    GpInit();
    if (!gpDll) { RoundRectGdi(hdc, rc, radius, fill, border); return; }

    void *g = NULL;
    if (GpFromHDC(hdc, &g) != 0 || !g) { RoundRectGdi(hdc, rc, radius, fill, border); return; }

    float x = (float)rc->left, y = (float)rc->top;
    float w = (float)(rc->right - rc->left), h = (float)(rc->bottom - rc->top);
    float r = (float)radius;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 0) r = 0;

    void *path = NULL;
    GpCreatePath(0, &path);
    GpSmoothing(g, 4); /* SmoothingModeAntiAlias */
    if (path) {
        float d = r * 2;
        GpStartFigure(path);
        GpArc(path, x, y, d, d, 180, 90);
        GpArc(path, x + w - d, y, d, d, 270, 90);
        GpArc(path, x + w - d, y + h - d, d, d, 0, 90);
        GpArc(path, x, y + h - d, d, d, 90, 90);
        GpCloseFigure(path);

        void *brush = NULL;
        GpSolidFill(GpArgb(fill), &brush);
        if (brush) GpFillPath(g, brush, path);

        if (border != fill) {
            void *pen = NULL;
            GpCreatePen(GpArgb(border), 1.0f, 0, &pen);
            if (pen) {
                GpDrawPath(g, pen, path);
                GpDelPen(pen);
            }
        }
        if (brush) GpDelBrush(brush);
        GpDelPath(path);
    }
    GpDelGraphics(g);
}

#ifndef NORTHERN_OLDPAINT
/* ---- 卡片四角的精灵图缓存 ----
   上面那套「中间走 GDI、四角走 GDI+」已经把一张卡从 20~40ms 压到 3~7ms，
   但动画的帧预算只有 15ms，机器一忙（15~24ms）就还得掉帧。
   剩下的开销全在「往窗口 DC 上做带区域裁剪的抗锯齿扇形」这一件事上，
   而半径和颜色根本不随帧变——四个角的图样是固定的。于是渲一次存成
   带 alpha 的小位图，帧里只剩 4 次 (2r+3) 见方的混合。

   能不能这么做，取决于 GDI+ 往 32 位 DIB section 里写的是直通 alpha
   还是预乘 alpha。本机实测（tmp\gpprobe4.c + 下面这三行数字）：
   透明底画 50% 不透明的白，得到的字节是 B=G=R=32、A=32（不是 R=255），
   也就是已经按 alpha 乘过了 —— 正好是 AlphaBlend(AC_SRC_ALPHA) 要的格式。
   另外还量到 GDI+ 的抗锯齿对「正好压在像素边界上的边」会给相邻两格各
   一半覆盖度（画出去半格），这个特性在两条路径里是同一份代码产生的，
   所以合成结果跟原来直接画在窗口上逐像素一致。 */

/* 角序号 i：0 右下、1 左下、2 左上、3 右上。 */
static const float c_cornerXf[4] = { 0, -1, 0, 1 };   /* 弧末端相对圆心的方向 */
static const float c_cornerYf[4] = { 1, 0, -1, 0 };
static const float c_cornerAng[4] = { 0, 90, 180, 270 };

/* 画第 i 个角：圆心 (cx,cy)、半径 fr 的四分之一圆盘＋那 1px 弧边。
   直接往窗口画和离屏渲精灵图都走这一个函数，两条路才不会长得不一样。 */
static void CornerOne(void *gp, int i, float cx, float cy, float fr,
                      void *brush, void *pen)
{
    void *path = NULL;
    if (GpCreatePath(0, &path) != 0 || !path) return;
    GpStartFigure(path);
    GpArc(path, cx - fr, cy - fr, fr * 2, fr * 2, c_cornerAng[i], 90);
    GpLine(path, cx + c_cornerXf[i] * fr, cy + c_cornerYf[i] * fr, cx, cy);
    GpCloseFigure(path);
    if (brush) GpFillPath(gp, brush, path);
    GpDelPath(path);
    if (pen) {
        void *arc = NULL;
        if (GpCreatePath(0, &arc) == 0 && arc) {
            GpStartFigure(arc);
            GpArc(arc, cx - fr, cy - fr, fr * 2, fr * 2, c_cornerAng[i], 90);
            GpDrawPath(gp, pen, arc);
            GpDelPath(arc);
        }
    }
}

#ifndef NORTHERN_NOSPRITE
#define CORNER_SLOTS 4

typedef struct {
    int r;                  /* 角半径；精灵图边长 = 2r+3 */
    COLORREF fill, border;
    BOOL line;
    HBITMAP bmp[4];         /* 跟 CornerOne 的 i 同序 */
    unsigned long stamp;    /* 最近用过，满了就淘汰最久没用的那个槽 */
} CornerSet;

static CornerSet g_cset[CORNER_SLOTS];
static unsigned long g_csetTick;
static HDC g_csetMem;                     /* 选精灵图进去给 AlphaBlend 当源 */
static int (WINAPI *g_blendFn)(HDC, int, int, int, int, HDC, int, int, int, int,
                               BLENDFUNCTION);
static BOOL g_csetTried;

static void CornerLoad(void)
{
    if (g_csetTried) return;
    g_csetTried = TRUE;
    HMODULE m = LoadLibraryW(L"msimg32.dll");
    /* 故意不 FreeLibrary：函数指针得一直能用，反正就一个模块 */
    if (m) g_blendFn = (void *)GetProcAddress(m, "AlphaBlend");
}

static void CornerFree(CornerSet *cs)
{
    for (int i = 0; i < 4; i++) {
        if (cs->bmp[i]) DeleteObject(cs->bmp[i]);
        cs->bmp[i] = NULL;
    }
    cs->r = 0;
}

/* 命中就返回缓存，没命中就现渲一份塞进槽里；拿不到（没 msimg32、
   GDI+ 不可用、位图创建失败）返回 NULL，调用方退回直接渲染。 */
static const CornerSet *CornerGet(int r, COLORREF fill, COLORREF border, BOOL line)
{
    if (r < 2 || !g_blendFn) return NULL;
    for (int s = 0; s < CORNER_SLOTS; s++) {
        CornerSet *cs = &g_cset[s];
        if (cs->r == r && cs->fill == fill && cs->border == border && cs->line == line) {
            cs->stamp = ++g_csetTick;
            return cs;
        }
    }
    GpInit();
    if (!gpDll || !GpFillPath || !GpDrawPath) return NULL;
    if (!g_csetMem) g_csetMem = CreateCompatibleDC(NULL);
    if (!g_csetMem) return NULL;

    int slot = -1;
    for (int s = 0; s < CORNER_SLOTS; s++)
        if (g_cset[s].r == 0) { slot = s; break; }
    if (slot < 0) {
        slot = 0;
        for (int s = 1; s < CORNER_SLOTS; s++)
            if (g_cset[s].stamp < g_cset[slot].stamp) slot = s;
        CornerFree(&g_cset[slot]);
    }
    CornerSet *cs = &g_cset[slot];
    int side = 2 * r + 3;
    void *brush = NULL, *pen = NULL;
    if (GpSolidFill(GpArgb(fill), &brush) != 0) brush = NULL;
    if (line && GpCreatePen(GpArgb(border), 1.0f, 0, &pen) != 0) pen = NULL;
    BOOL ok = TRUE;
    for (int i = 0; i < 4 && ok; i++) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = side;
        bi.bmiHeader.biHeight = -side;      /* 顶朝下：跟窗口 DC 同一个方向 */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void *bits = NULL;
        HBITMAP bmp = CreateDIBSection(g_csetMem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!bmp || !bits) { ok = FALSE; break; }
        memset(bits, 0, (size_t)side * side * 4);   /* 全透明：A=0，RGB 也清零 */
        HBITMAP prev = SelectObject(g_csetMem, bmp);
        void *gp = NULL;
        if (GpFromHDC(g_csetMem, &gp) != 0 || !gp) {
            SelectObject(g_csetMem, prev);
            DeleteObject(bmp);
            ok = FALSE;
            break;
        }
        GpSmoothing(gp, 4);
        CornerOne(gp, i, (float)(r + 1), (float)(r + 1), (float)r, brush, pen);
        GpDelGraphics(gp);
        /* 换下来之后再读／用，缓冲里才是最终内容 */
        SelectObject(g_csetMem, prev);
        cs->bmp[i] = bmp;                   /* 位图归这个槽所有 */
    }
    if (pen) GpDelPen(pen);
    if (brush) GpDelBrush(brush);
    if (!ok) { CornerFree(cs); return NULL; }
    cs->r = r;
    cs->fill = fill;
    cs->border = border;
    cs->line = line;
    cs->stamp = ++g_csetTick;
    return cs;
}
#endif /* !NORTHERN_NOSPRITE */

/* 大卡片（正文／输入／历史那三张）专用的画法。
   上面 DrawRoundRect 把整条圆角路径交给 GDI+ 抗锯齿：面积一大就贵得离谱，
   实测在真窗口 DC（更新区是窄条带）上一张卡 20~40ms，动画只有 20 帧。
   但真正需要抗锯齿的只有四个角（各 r×r），中间全是水平／垂直的直边，
   GDI 一笔就能画实。这里就按这个拆开：中间 FillRect＋四条直线走 GDI，
   四个角优先用上面那份精灵图（帧里只做 4 次小混合），
   精灵图不可用时才现场渲那四个角，并把 GDI+ 的裁剪限制在这一小块上。
   外观跟原来一致（圆角半径、颜色、1px 边框都没变），只是直边从
   「半像素灰」变成「整像素实」，看着更利落一点。 */
static void DrawRoundRectLite(HDC hdc, const RECT *rcIn, int radius,
                              COLORREF fill, COLORREF border)
{
    RECT rcf = *rcIn;
    GpInit();
    if (!gpDll || !GpLine || !GpSetClipRect) {
        RoundRectGdi(hdc, &rcf, radius, fill, border);
        return;
    }
    int x = rcf.left, y = rcf.top;
    int w = rcf.right - rcf.left, h = rcf.bottom - rcf.top;
    if (w <= 0 || h <= 0) return;
    int r = radius;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 2) { RoundRectGdi(hdc, &rcf, radius, fill, border); return; }
    /* 半径被夹小的是「卡片正被动画压窄」那种临时形状，
       为它建精灵图反而每帧重建，不如直接渲。 */
    BOOL canSprite = (r == radius);

    static HBRUSH sFill;
    static COLORREF sFillFor;
    if (!sFill || sFillFor != fill) {
        if (sFill) DeleteObject(sFill);
        sFill = CreateSolidBrush(fill);
        sFillFor = fill;
    }
    /* 中间通高一条，左右各中段一条：三块矩形就把方形主体铺满 */
    RECT t;
    t.left = x + r;      t.top = y;         t.right = x + w - r; t.bottom = y + h;
    FillRect(hdc, &t, sFill);
    t.left = x;          t.top = y + r;     t.right = x + r;     t.bottom = y + h - r;
    FillRect(hdc, &t, sFill);
    t.left = x + w - r;  t.top = y + r;     t.right = x + w;     t.bottom = y + h - r;
    FillRect(hdc, &t, sFill);

    BOOL line = (border != fill);
    if (line) {
        static HPEN sPen;
        static COLORREF sPenFor;
        if (!sPen || sPenFor != border) {
            if (sPen) DeleteObject(sPen);
            sPen = CreatePen(PS_SOLID, 1, border);
            sPenFor = border;
        }
        HPEN old = (HPEN)SelectObject(hdc, sPen);
        int bk = SetBkMode(hdc, TRANSPARENT);
        /* 上下左右各一条：左右两条落在矩形外侧那一像素上，跟原来
           GDI+ 那条「骑在边界上」的 1px 画笔实际压住的列一致（实测对过，
           画在 right-1 会让右边框整体往里挪 1 像素）。 */
        MoveToEx(hdc, x + r, y, NULL);           LineTo(hdc, x + w - r, y);
        MoveToEx(hdc, x + r, y + h, NULL);       LineTo(hdc, x + w - r, y + h);
        MoveToEx(hdc, x, y + r, NULL);           LineTo(hdc, x, y + h - r);
        MoveToEx(hdc, x + w, y + r, NULL);       LineTo(hdc, x + w, y + h - r);
        SetBkMode(hdc, bk);
        SelectObject(hdc, old);
    }

    /* 四个角：i=0 右下、1 左下、2 左上、3 右上。
       先看缓存，命中就只做 4 次小混合，一帧里根本不再碰 GDI+。 */
    RECT clip;
    GetClipBox(hdc, &clip);
    float fr = (float)r;
#ifndef NORTHERN_NOSPRITE
    const CornerSet *cs = NULL;
    if (canSprite) {
        CornerLoad();
        cs = CornerGet(r, fill, border, line);
    }
    if (cs) {
        BLENDFUNCTION bf;
        memset(&bf, 0, sizeof bf);
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;      /* 每像素透明度全看精灵图自己的 alpha */
        bf.AlphaFormat = AC_SRC_ALPHA;
        int side = 2 * r + 3;
        for (int i = 0; i < 4; i++) {
            int cx = (i == 0 || i == 3) ? x + w - r : x + r;
            int cy = (i < 2) ? y + h - r : y + r;
            int dx = cx - r - 1, dy = cy - r - 1;
            if (dx + side <= clip.left || dx >= clip.right ||
                dy + side <= clip.top || dy >= clip.bottom) continue;   /* 这块根本不在更新区 */
            HBITMAP prev = SelectObject(g_csetMem, cs->bmp[i]);
            g_blendFn(hdc, dx, dy, side, side, g_csetMem, 0, 0, side, side, bf);
            SelectObject(g_csetMem, prev);
        }
        return;
    }
#else
    (void)canSprite;
#endif
    /* 缓存不可用（没 msimg32、半径正被动画夹小、位图没建起来）：
       退回原来那条「现场渲四个角」的路，仍然把 GDI+ 的裁剪限制在这一小块上。
       取交集还是替换实测同速（同一负载下每帧重画都在 9~24ms 之间晃，
       差别看不出来），但取交集不会越过窗口原有裁剪去画子窗口底下那块，
       所以用 Intersect。 */
    void *gp = NULL;
    if (GpFromHDC(hdc, &gp) != 0 || !gp) return;
    GpSmoothing(gp, 4);
    void *brush = NULL, *pen = NULL;
    GpSolidFill(GpArgb(fill), &brush);
    if (line) GpCreatePen(GpArgb(border), 1.0f, 0, &pen);
    for (int i = 0; i < 4; i++) {
        float cx = (float)(i == 0 || i == 3 ? x + w - r : x + r);
        float cy = (float)(i < 2 ? y + h - r : y + r);
        RECT sq = { (int)(cx - fr) - 1, (int)(cy - fr) - 1,
                    (int)(cx + fr) + 2, (int)(cy + fr) + 2 };
        if (sq.right <= clip.left || sq.left >= clip.right ||
            sq.bottom <= clip.top || sq.top >= clip.bottom) continue;
        GpSetClipRect(gp, (float)sq.left, (float)sq.top,
                      (float)(sq.right - sq.left), (float)(sq.bottom - sq.top),
                      2 /* CombineModeIntersect */);
        CornerOne(gp, i, cx, cy, fr, brush, pen);
    }
    if (pen) GpDelPen(pen);
    if (brush) GpDelBrush(brush);
    GpDelGraphics(gp);
}
#endif /* !NORTHERN_OLDPAINT */

typedef struct { COLORREF bg, fg, border; } BtnStyle;

static BtnStyle ButtonStyle(int id, BOOL disabled, BOOL pressed, BOOL hovered)
{
    BtnStyle s;
    if (disabled) {
        s.bg = RGB(243, 244, 246);
        s.fg = RGB(156, 163, 175);
        s.border = RGB(229, 231, 235);
        return s;
    }
    if (id == IDC_CHAT_MODECHIP || id == IDC_CHAT_SIDEBAR) {
        /* 标题行的「历史」「本地/云端」不要外框：静止时和标题栏同色，
           只有鼠标移到上面才浮出一点灰，看着就是两个文字按钮 */
        s.bg = pressed ? RGB(224, 224, 224)
                       : (hovered ? RGB(233, 233, 233) : COL_BG);
        s.fg = COL_MUTED;
        s.border = s.bg;
        return s;
    }
    if (id == IDC_PM_LOCAL || id == IDC_PM_CLOUD) {
        BOOL active = (id == IDC_PM_LOCAL) ? !g_cloudMode : g_cloudMode;
        s.bg = active ? RGB(230, 230, 230)
                      : (pressed ? RGB(236, 236, 236)
                                 : (hovered ? RGB(244, 244, 244) : COL_CARD));
        s.fg = active ? COL_TEXT : COL_MUTED;
        s.border = s.bg;
        return s;
    }
    if (id == IDC_PM_MODEL) {
        s.bg = pressed ? RGB(233, 233, 233)
                       : (hovered ? RGB(240, 240, 240) : COL_FIELD_BG);
        s.fg = COL_TEXT;
        s.border = s.bg;
        return s;
    }
    if (id == IDC_PM_FETCH || id == IDC_PM_SAVE || id == IDC_PM_SHOW) {
        s.bg = pressed ? RGB(229, 229, 229) : (hovered ? RGB(240, 240, 240) : COL_CARD);
        s.fg = COL_MUTED;
        s.border = s.bg;
        return s;
    }
    if (id == IDC_CHAT_SEND) {
        /* LM Studio 的发送键是蓝底白箭头 */
        s.bg = pressed ? RGB(8, 72, 190) : (hovered ? COL_ACCENT_DARK : COL_ACCENT);
        s.fg = RGB(255, 255, 255);
        s.border = s.bg;
    } else if (id == IDC_CHAT_NEW || id == IDC_CHAT_START ||
               id == IDC_CHAT_DELETE || id == IDC_CHAT_CLEARALL) {
        /* 侧栏里的文字按钮：底色跟侧栏一致，悬停才浮一点灰 */
        s.bg = pressed ? RGB(224, 224, 224)
                       : (hovered ? RGB(232, 232, 232) : COL_SIDE_CARD);
        s.fg = COL_MUTED;
        s.border = s.bg;
    } else if (id == IDC_BTN_START || id == IDC_BTN_CHAT) {
        s.bg = (pressed || hovered) ? COL_ACCENT_DARK : COL_ACCENT;
        s.fg = RGB(255, 255, 255);
        s.border = s.bg;
    } else if (id == IDC_BTN_STOP) {
        s.bg = pressed ? RGB(254, 202, 202) : RGB(254, 226, 226);
        s.fg = COL_RED;
        s.border = RGB(252, 165, 165);
    } else {
        s.bg = pressed ? RGB(213, 213, 213) : (hovered ? RGB(224, 224, 224) : RGB(235, 235, 235));
        s.fg = COL_TEXT;
        s.border = s.bg;
    }
    return s;
}

static void DrawButtonItem(const DRAWITEMSTRUCT *dis)
{
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    BOOL disabled = (dis->itemState & ODS_DISABLED) != 0;
    BOOL pressed = (dis->itemState & ODS_SELECTED) != 0;
    BtnStyle st = ButtonStyle(dis->CtlID, disabled, pressed,
                              g_hoverBtn == (int)dis->CtlID);

    /* 先把按钮矩形填成父窗口底色，圆角外侧就不会露出黑/灰角 */
    COLORREF under = COL_CARD;
    if (dis->hwndItem == g_chatDelete || dis->hwndItem == g_chatClearAll ||
        dis->hwndItem == g_chatNew || dis->hwndItem == g_chatStart)
        under = COL_SIDE_CARD;      /* 侧栏按钮的圆角外面是 243，不是白 */
    if (dis->hwndItem == g_btnChat || dis->hwndItem == g_btnModel ||
        dis->hwndItem == g_btnSave || dis->hwndItem == g_btnCheck ||
        dis->hwndItem == g_btnTg || dis->hwndItem == g_btnStop ||
        dis->hwndItem == g_btnStart ||
        dis->hwndItem == g_chatModeChip || dis->hwndItem == g_chatSideToggle)
        under = COL_BG;
    HBRUSH underBr = CreateSolidBrush(under);
    FillRect(hdc, &rc, underBr);
    DeleteObject(underBr);

    DrawRoundRect(hdc, &rc, S(10), st.bg, st.border);

    WCHAR text[128];
    GetWindowTextW(dis->hwndItem, text, 128);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, st.fg);

    HFONT font = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    HGDIOBJ oldFont = font ? SelectObject(hdc, font) : NULL;
    if (dis->CtlID == IDC_PM_MODEL) {
        RECT tr = rc;
        tr.left += S(12);
        tr.right -= S(26);
        DrawTextW(hdc, text, -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        RECT ar = rc;
        ar.left = rc.right - S(24);
        SetTextColor(hdc, COL_MUTED);
        DrawTextW(hdc, L"▾", -1, &ar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (oldFont) SelectObject(hdc, oldFont);
}

/* ---------------- 布局 ---------------- */

static void Layout(HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    int W = rc.right, H = rc.bottom;
    g_mainLayW = W;
    g_mainLayH = H;
    int m = S(20);
    int cardW = W - 2 * m;

    int pillW = S(106);
    {
        HDC dc = GetDC(hwnd);
        if (dc) {
            HGDIOBJ oldFont = SelectObject(dc, g_fontPill);
            SIZE sz;
            if (GetTextExtentPoint32W(dc, g_statusText, (int)wcslen(g_statusText), &sz))
                pillW = sz.cx + S(34);
            SelectObject(dc, oldFont);
            ReleaseDC(hwnd, dc);
        }
        if (pillW < S(96)) pillW = S(96);
        if (pillW > W / 3) pillW = W / 3;
    }
    g_statusRect.left = W - m - pillW;
    g_statusRect.top = S(10);
    g_statusRect.right = W - m;
    g_statusRect.bottom = S(10) + S(30);

    MoveWindow(g_title, m, S(6), S(360), S(36), TRUE);
    int subX = m + S(362);
    int subW = W - m - pillW - S(14) - subX;
    if (subW < S(140)) subW = S(140);
    MoveWindow(g_sub, subX, S(18), subW, S(24), TRUE);

    int c1y = S(54);
    int c1h = S(120);
    g_card1.left = m;
    g_card1.top = c1y;
    g_card1.right = W - m;
    g_card1.bottom = c1y + c1h;

    MoveWindow(g_lblSection, m + S(16), c1y + S(12), S(220), S(24), TRUE);
    MoveWindow(g_lblModel1, m + S(16), c1y + S(46), cardW - S(32), S(26), TRUE);
    MoveWindow(g_lblModel2, m + S(16), c1y + S(78), cardW - S(32), S(22), TRUE);

    int actionY = c1y + c1h + S(14);
    MoveWindow(g_btnChat, m, actionY, S(170), S(40), TRUE);
    MoveWindow(g_btnModel, m + S(178), actionY + S(3), S(110), S(34), TRUE);

    int logY = actionY + S(40) + S(14);
    int footerH = S(20);
    int logBottom = H - footerH - S(18);
    g_card2.left = m;
    g_card2.top = logY;
    g_card2.right = W - m;
    g_card2.bottom = logBottom;

    int cardH = logBottom - logY;
    MoveWindow(g_lblLog, m + S(14), logY + S(8), S(200), S(24), TRUE);

    int clearW = S(64), dirW = S(136), guideW = S(92), bh = S(28);
    int bx = W - m - S(14) - clearW;
    MoveWindow(g_btnClear, bx, logY + S(7), clearW, bh, TRUE);
    bx -= S(8) + dirW;
    MoveWindow(g_btnDir, bx, logY + S(7), dirW, bh, TRUE);
    bx -= S(8) + guideW;
    MoveWindow(g_btnGuide, bx, logY + S(7), guideW, bh, TRUE);

    MoveWindow(g_log, m + S(10), logY + S(42), cardW - S(20), cardH - S(52), TRUE);

    MoveWindow(g_footer, m, H - footerH - S(8), W - 2 * m, footerH, TRUE);

    RedrawWindow(hwnd, NULL, NULL,
                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

/* ---------------- 操作 ---------------- */

static void CollectUI(void)
{
    GetWindowTextW(g_edToken, g_cfg.token, 512);
    GetWindowTextW(g_edProxy, g_cfg.proxy, 256);
    GetWindowTextW(g_edUrl, g_cfg.url, 512);
    GetWindowTextW(g_edKeys, g_cfg.keys, 4096);
    GetWindowTextW(g_edAdmin, g_cfg.admin, 512);
    GetWindowTextW(g_edMxl, g_cfg.modelXl, 128);
    GetWindowTextW(g_edMtb, g_cfg.modelTurbo, 128);
}

static BOOL SaveFromUI(BOOL silent)
{
    CollectUI();
    if (!SaveConfig()) {
        if (!silent)
            MessageBoxW(g_hMain, L"写入 .env 失败，请检查目录权限。",
                        L"保存失败", MB_ICONERROR);
        return FALSE;
    }
    return TRUE;
}

static void DoSave(void)
{
    if (SaveFromUI(FALSE)) {
        SetFooter(L"配置已保存到 .env");
        AppendLog(L"[系统] 配置已保存。");
    }
}

static void DoCheck(void)
{
    if (g_running || g_checking) return;
    if (!SaveFromUI(TRUE)) return;

    BOOL local = SendMessageW(g_chkLocal, BM_GETCHECK, 0, 0) == BST_CHECKED ||
                 IsLocalUrl(g_cfg.url);
    if (local && !LocalServerRunning()) {
        EnsureLocalServer();
        AppendLog(L"[本地] 模型加载中，约 15 秒后再点「自检连接」。");
        SetFooter(L"本地模型加载中…");
        return;
    }

    SetStatus(STATUS_BUSY, L"自检中");
    SetFooter(L"正在检查 Telegram 和 AI 接口…");
    AppendLog(L"[自检] 开始检查连接…");

    g_checking = TRUE;
    UpdateButtons();
    InvalidateRect(g_btnCheck, NULL, TRUE);

    if (!SpawnNode(L"check.js", TRUE)) {
        g_checking = FALSE;
        SetStatus(STATUS_IDLE, L"就绪");
        SetFooter(L"自检未能启动");
        UpdateButtons();
    }
}

static void DoStart(void)
{
    if (g_running || g_checking) return;

    CollectUI();
    if (!g_cfg.token[0]) {
        MessageBoxW(g_hMain,
            L"请先填写 Telegram Token。\n\n在 Telegram 里找 @BotFather，"
            L"发送 /newbot，按提示创建机器人后复制 token。",
            L"缺少配置", MB_ICONWARNING);
        return;
    }
    if (!g_cfg.keys[0] || !g_cfg.url[0]) {
        MessageBoxW(g_hMain, L"请先填写 API 地址和 API 密钥。",
                    L"缺少配置", MB_ICONWARNING);
        return;
    }
    if (!SaveFromUI(FALSE)) return;

    BOOL local = SendMessageW(g_chkLocal, BM_GETCHECK, 0, 0) == BST_CHECKED ||
                 IsLocalUrl(g_cfg.url);
    if (local)
        EnsureLocalServer();

    SetStatus(STATUS_BUSY, L"启动中");
    SetFooter(L"正在启动机器人…");
    AppendLog(L"[系统] 启动机器人…");

    g_stopping = FALSE;
    g_running = TRUE;
    UpdateButtons();

    if (!SpawnNode(L"src\\index.js", FALSE)) {
        g_running = FALSE;
        SetStatus(STATUS_ERROR, L"启动失败");
        SetFooter(L"启动失败，查看日志");
        UpdateButtons();
        return;
    }
    SetTimer(g_hMain, 1, 1200, NULL);
}

static void DoStop(void)
{
    if (!g_running) return;
    g_stopping = TRUE;
    SetStatus(STATUS_BUSY, L"停止中");
    SetFooter(L"正在停止…");
    AppendLog(L"[系统] 正在停止机器人…");
    TerminateBot();
}

static void DoClearLog(void)
{
    if (!g_log) return;
    SetWindowTextW(g_log, L"");
}

static void DoOpenGuide(void)
{
    if (GetFileAttributesW(g_guidePath) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(g_hMain, L"同目录下没有找到「使用说明.md」。",
                    L"提示", MB_ICONINFORMATION);
        return;
    }
    ShellExecuteW(NULL, L"open", g_guidePath, NULL, g_appDir, SW_SHOWNORMAL);
}

static void DoOpenDir(void)
{
    ShellExecuteW(NULL, L"open", g_appDir, NULL, NULL, SW_SHOWNORMAL);
}

static void DoOpenTelegram(void)
{
    if (!g_botUser[0]) {
        MessageBoxW(g_hMain, L"先点「自检连接」，识别到机器人的 @用户名 后这里就能直接打开。",
                    L"还没有识别到机器人", MB_ICONINFORMATION);
        return;
    }
    WCHAR url[256];
    StringCchPrintfW(url, 256, L"tg://resolve?domain=%ls", g_botUser);
    ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL);
}

static void ApplyPasswordMask(void)
{
    BOOL show = SendMessageW(g_chkShow, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SendMessageW(g_edToken, EM_SETPASSWORDCHAR, show ? 0 : 0x25CF, 0);
    SendMessageW(g_edKeys, EM_SETPASSWORDCHAR, show ? 0 : 0x25CF, 0);
    InvalidateRect(g_edToken, NULL, TRUE);
    InvalidateRect(g_edKeys, NULL, TRUE);
}

static void ToggleLocalMode(void)
{
    BOOL on = SendMessageW(g_chkLocal, BM_GETCHECK, 0, 0) == BST_CHECKED;
    WCHAR cur[4096];
    GetWindowTextW(g_edKeys, cur, 4096);

    if (on) {
        if (wcscmp(cur, L"ollama") != 0)
            StringCchCopyW(g_savedCloudKeys, 4096, cur);

        SetWindowTextW(g_edUrl, L"http://127.0.0.1:8080/v1/chat/completions");
        SetWindowTextW(g_edKeys, L"ollama");
        SetWindowTextW(g_edMxl, L"northern");
        SetWindowTextW(g_edMtb, L"northern");
        SetWindowTextW(g_sub, L"本地 Gemma 4 26B-A4B · 本机运行");
        AppendLog(L"[本地] 已切换到本地模型（Vulkan 后端）。");
        EnsureLocalServer();
    } else {
        SetWindowTextW(g_edUrl, L"https://api.deepseek.com/chat/completions");
        SetWindowTextW(g_edMxl, L"deepseek-chat");
        SetWindowTextW(g_edMtb, L"deepseek-chat");
        SetWindowTextW(g_edKeys, g_savedCloudKeys);
        SetWindowTextW(g_sub, L"Telegram 机器人 · DeepSeek 通道");
        AppendLog(L"[云端] 已切换到 DeepSeek 官方接口。");
        StopLocalServer();
        if (LocalServerRunning())
            AppendLog(L"[本地] 模型服务由外部启动，保持运行。");
    }
    SetFooter(L"配置有改动，记得点「保存配置」");
}

/* ---------------- 窗口过程 ---------------- */

static void CreateControls(HWND hwnd)
{
    g_title = MakeLabel(hwnd, IDC_TITLE, L"Northern", g_fontTitle);
    g_sub = MakeLabel(hwnd, IDC_SUBTITLE, L"本地 Gemma 4 26B-A4B · 本机运行", g_fontSub);

    g_status = NULL;

    g_lblSection = MakeLabel(hwnd, IDC_LBL_SECTION, L"本地模型", g_fontSection);

    g_lblToken = MakeLabel(hwnd, IDC_LBL_TOKEN, L"Telegram Token", g_fontBase);
    g_edToken = MakeEdit(hwnd, IDC_ED_TOKEN, g_cfg.token, ES_PASSWORD, g_fontBase);
    g_lblProxy = MakeLabel(hwnd, IDC_LBL_PROXY, L"本地代理", g_fontBase);
    g_edProxy = MakeEdit(hwnd, IDC_ED_PROXY, g_cfg.proxy, 0, g_fontBase);

    g_lblUrl = MakeLabel(hwnd, IDC_LBL_URL, L"API 地址", g_fontBase);
    g_edUrl = MakeEdit(hwnd, IDC_ED_URL, g_cfg.url, 0, g_fontBase);

    g_lblKeys = MakeLabel(hwnd, IDC_LBL_KEYS, L"API 密钥", g_fontBase);
    g_edKeys = MakeEdit(hwnd, IDC_ED_KEYS, g_cfg.keys, ES_PASSWORD, g_fontBase);
    g_lblAdmin = MakeLabel(hwnd, IDC_LBL_ADMIN, L"管理员 ID", g_fontBase);
    g_edAdmin = MakeEdit(hwnd, IDC_ED_ADMIN, g_cfg.admin, 0, g_fontBase);

    g_lblMxl = MakeLabel(hwnd, IDC_LBL_MXL, L"模型 XL", g_fontBase);
    g_edMxl = MakeEdit(hwnd, IDC_ED_MXL, g_cfg.modelXl, 0, g_fontBase);
    g_lblMtb = MakeLabel(hwnd, IDC_LBL_MTB, L"模型 Turbo", g_fontBase);
    g_edMtb = MakeEdit(hwnd, IDC_ED_MTB, g_cfg.modelTurbo, 0, g_fontBase);

    g_chkShow = CreateWindowExW(0, L"BUTTON", L"显示密钥",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHK_SHOW, g_hInst, NULL);
    SendMessageW(g_chkShow, WM_SETFONT, (WPARAM)g_fontSub, TRUE);

    g_chkLocal = CreateWindowExW(0, L"BUTTON", L"本地模型",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_CHK_LOCAL, g_hInst, NULL);
    SendMessageW(g_chkLocal, WM_SETFONT, (WPARAM)g_fontSub, TRUE);

    g_lblHint = MakeLabel(hwnd, IDC_LBL_HINT,
                          L"配置保存在项目根目录的 .env，密钥不会显示在日志里。", g_fontSub);

    g_lblModel1 = MakeLabel(hwnd, IDC_LBL_MODEL1,
                            L"Gemma 4 26B-A4B · Q4_K_M · 32K 上下文", g_fontBase);
    g_lblModel2 = MakeLabel(hwnd, IDC_LBL_MODEL2,
                            L"接口 127.0.0.1:8080 · 点「打开对话」开始，模型会自动加载", g_fontSub);

    g_btnSave = MakeButton(hwnd, IDC_BTN_SAVE, L"保存配置");
    g_btnCheck = MakeButton(hwnd, IDC_BTN_CHECK, L"自检连接");
    g_btnTg = MakeButton(hwnd, IDC_BTN_TG, L"打开 Telegram");
    g_btnChat = MakeButton(hwnd, IDC_BTN_CHAT, L"打开对话");
    g_btnModel = MakeButton(hwnd, IDC_BTN_MODEL, L"启动模型");
    g_btnStop = MakeButton(hwnd, IDC_BTN_STOP, L"停止机器人");
    g_btnStart = MakeButton(hwnd, IDC_BTN_START, L"启动机器人");
    SendMessageW(g_btnStart, WM_SETFONT, (WPARAM)g_fontSection, TRUE);
    SendMessageW(g_btnChat, WM_SETFONT, (WPARAM)g_fontSection, TRUE);

    g_lblLog = MakeLabel(hwnd, IDC_LBL_LOG, L"运行日志", g_fontSection);
    g_btnGuide = MakeButton(hwnd, IDC_BTN_GUIDE, L"使用说明");
    g_btnDir = MakeButton(hwnd, IDC_BTN_DIR, L"打开项目目录");
    g_btnClear = MakeButton(hwnd, IDC_BTN_CLEAR, L"清空");

    LoadLibraryW(L"Msftedit.dll");
    g_log = CreateWindowExW(0, L"RICHEDIT50W", L"",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                            ES_MULTILINE | ES_READONLY | ES_NOHIDESEL,
                            0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_LOG, g_hInst, NULL);
    if (!g_log) {
        g_log = CreateWindowExW(0, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                                ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_LOG, g_hInst, NULL);
        g_rich = FALSE;
    } else {
        g_rich = TRUE;
        SendMessageW(g_log, EM_SETBKGNDCOLOR, 0, (LPARAM)COL_LOG_BG);
        SendMessageW(g_log, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(10), S(10)));
    }
    SendMessageW(g_log, WM_SETFONT, (WPARAM)g_fontLog, TRUE);

    g_footer = MakeLabel(hwnd, IDC_FOOTER, L"就绪", g_fontSub);

    g_edits[0] = g_edToken;
    g_edits[1] = g_edProxy;
    g_edits[2] = g_edUrl;
    g_edits[3] = g_edKeys;
    g_edits[4] = g_edAdmin;
    g_edits[5] = g_edMxl;
    g_edits[6] = g_edMtb;

    ApplyPasswordMask();

    HWND hidden[] = {
        g_lblToken, g_edToken, g_lblProxy, g_edProxy, g_lblUrl, g_edUrl,
        g_lblKeys, g_edKeys, g_lblAdmin, g_edAdmin, g_lblMxl, g_edMxl,
        g_lblMtb, g_edMtb, g_chkShow, g_chkLocal, g_lblHint,
        g_btnSave, g_btnCheck, g_btnTg, g_btnStop, g_btnStart
    };
    for (int i = 0; i < (int)(sizeof(hidden) / sizeof(hidden[0])); i++)
        ShowWindow(hidden[i], SW_HIDE);

    UpdateButtons();
}

static void PaintWindow(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc;
    GetClientRect(hwnd, &rc);
    if (rc.right != g_mainLayW || rc.bottom != g_mainLayH) {
        Layout(hwnd);
        GetClientRect(hwnd, &rc);
    }
    FillRect(hdc, &rc, g_brushBg);

    DrawRoundRect(hdc, &g_card1, S(14), COL_CARD, COL_LINE);
    DrawRoundRect(hdc, &g_card2, S(14), COL_CARD, COL_LINE);

    {
        COLORREF bg, fg;
        switch (g_statusKind) {
        case STATUS_BUSY:  bg = RGB(254, 243, 199); fg = RGB(146, 64, 14); break;
        case STATUS_RUN:   bg = RGB(209, 250, 229); fg = RGB(4, 120, 87); break;
        case STATUS_ERROR: bg = RGB(254, 226, 226); fg = RGB(185, 28, 28); break;
        default:           bg = RGB(229, 231, 235); fg = RGB(55, 65, 81); break;
        }
        DrawRoundRect(hdc, &g_statusRect, S(15), bg, bg);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, fg);
        HGDIOBJ oldFont = SelectObject(hdc, g_fontPill);
        DrawTextW(hdc, g_statusText, -1, &g_statusRect,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oldFont);
    }

    /* 输入框的外框：圆角描边，编辑控件本身无边框 */
    HPEN pen = CreatePen(PS_SOLID, 1, COL_FIELD_LINE);
    HBRUSH br = CreateSolidBrush(COL_CARD);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBr = SelectObject(hdc, br);
    for (int i = 0; i < 7; i++) {
        if (!g_edits[i] || !IsWindowVisible(g_edits[i])) continue;
        RECT r;
        GetWindowRect(g_edits[i], &r);
        MapWindowPoints(NULL, hwnd, (LPPOINT)&r, 2);
        InflateRect(&r, S(2), S(2));
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, S(6), S(6));
    }
    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBr);
    DeleteObject(pen);
    DeleteObject(br);

    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE: {
        g_hMain = hwnd;
        HDC screen = GetDC(NULL);
        g_dpi = GetDeviceCaps(screen, LOGPIXELSY);
        ReleaseDC(NULL, screen);
        if (g_dpi <= 0) g_dpi = 96;

        g_fontTitle = MakeFont(17, FW_BOLD, L"Microsoft YaHei UI");
        g_fontSub = MakeFont(9, FW_NORMAL, L"Microsoft YaHei UI");
        g_fontSection = MakeFont(10, FW_BOLD, L"Microsoft YaHei UI");
        g_fontBase = MakeFont(9, FW_NORMAL, L"Microsoft YaHei UI");
        g_fontPill = MakeFont(9, FW_BOLD, L"Microsoft YaHei UI");
        g_fontLog = MakeFont(9, FW_NORMAL, L"Consolas");
    g_fontSmall = MakeFont(9, FW_NORMAL, L"Microsoft YaHei UI");

        g_brushBg = CreateSolidBrush(COL_BG);
        g_brushCard = CreateSolidBrush(COL_CARD);
        g_brushSide = CreateSolidBrush(COL_SIDE_CARD);
        g_brushDark = CreateSolidBrush(COL_LOG_BG);
        g_brushField = CreateSolidBrush(COL_FIELD_BG);

        LoadConfig();
        CreateControls(hwnd);
        UpdateModelLabels();
        if (g_cloudMode) SetStatus(STATUS_RUN, L"云端模式");
        if (IsLocalUrl(g_cfg.url)) {
            SendMessageW(g_chkLocal, BM_SETCHECK, BST_CHECKED, 0);
        } else {
            StringCchCopyW(g_savedCloudKeys, 4096, g_cfg.keys);
        }
        Layout(hwnd);

        AppendLog(L"欢迎使用 Northern。");
        AppendLog(L"点「打开对话」开始聊天；本地模式下模型未加载时会自动启动。");
        AppendLog(L"聊天记录保存在 data\\chats，关窗口不会丢；聊天窗右上角可以切换模型。");
        return 0;
    }

    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wParam, &rc, g_brushBg);
        return 1;
    }

    case WM_PAINT:
        PaintWindow(hwnd);
        return 0;

    case WM_SIZE:
        Layout(hwnd);
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        mmi->ptMinTrackSize.x = S(900);
        mmi->ptMinTrackSize.y = S(680);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        BOOL onBg = (ctl == g_title || ctl == g_sub || ctl == g_footer);
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, onBg ? COL_BG : COL_CARD);
        if (ctl == g_lblHint)
            SetTextColor(hdc, COL_MUTED);
        else
            SetTextColor(hdc, COL_TEXT);
        return (LRESULT)(onBg ? g_brushBg : g_brushCard);
    }

    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        int cid = GetDlgCtrlID(ctl);
        BOOL onCard = (cid == IDC_BTN_GUIDE || cid == IDC_BTN_DIR || cid == IDC_BTN_CLEAR);
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, onCard ? COL_CARD : COL_BG);
        SetTextColor(hdc, COL_TEXT);
        return (LRESULT)(onCard ? g_brushCard : g_brushBg);
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        SetBkMode(hdc, OPAQUE);
        if (ctl == g_log && !g_rich) {
            SetTextColor(hdc, RGB(215, 222, 233));
            SetBkColor(hdc, COL_LOG_BG);
            return (LRESULT)g_brushDark;
        }
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_CARD);
        return (LRESULT)g_brushCard;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        switch (id) {
        case IDC_BTN_SAVE:    DoSave(); break;
        case IDC_BTN_CHECK:   DoCheck(); break;
        case IDC_BTN_TG:      DoOpenTelegram(); break;
        case IDC_BTN_CHAT:    AppendLog(L"[系统] 打开本地对话窗口…"); OpenChatWindow(); break;
        case IDC_BTN_MODEL:
            AppendLog(L"[本地] 正在启动模型服务…");
            EnsureLocalServer();
            break;
        case IDC_BTN_STOP:    DoStop(); break;
        case IDC_BTN_START:   DoStart(); break;
        case IDC_BTN_GUIDE:   DoOpenGuide(); break;
        case IDC_BTN_DIR:     DoOpenDir(); break;
        case IDC_BTN_CLEAR:   DoClearLog(); break;
        case IDC_CHK_SHOW:
            if (code == BN_CLICKED) ApplyPasswordMask();
            break;
        case IDC_CHK_LOCAL:
            if (code == BN_CLICKED) ToggleLocalMode();
            break;
        default: break;
        }
        return 0;
    }

    case WM_DRAWITEM:
        DrawButtonItem((const DRAWITEMSTRUCT *)lParam);
        return TRUE;

    case WM_APP_LOG: {
        WCHAR *text = (WCHAR *)lParam;
        if (text) {
            AppendLog(text);
            free(text);
        }
        return 0;
    }

    case WM_APP_DONE: {
        BOOL isCheck = (BOOL)wParam;
        DWORD code = (DWORD)lParam;

        if (isCheck) {
            g_checking = FALSE;
            if (g_checkProc) { CloseHandle(g_checkProc); g_checkProc = NULL; }
            if (g_checkJob) { CloseHandle(g_checkJob); g_checkJob = NULL; }
            UpdateButtons();
            if (code == 0) {
                SetStatus(STATUS_IDLE, L"就绪");
                SetFooter(L"自检通过，可以启动机器人");
                AppendLog(L"[自检] 完成。");
            } else {
                SetStatus(STATUS_ERROR, L"自检未通过");
                SetFooter(L"自检未通过，请按日志修改配置");
                AppendLog(L"[自检] 未通过。");
            }
            InvalidateRect(g_btnCheck, NULL, TRUE);
        } else {
            g_running = FALSE;
            if (g_botProc) { CloseHandle(g_botProc); g_botProc = NULL; }
            if (g_botJob) { CloseHandle(g_botJob); g_botJob = NULL; }
            KillTimer(hwnd, 1);
            UpdateButtons();
            if (g_stopping || code == 0) {
                SetStatus(STATUS_IDLE, L"已停止");
                SetFooter(L"机器人已停止");
                AppendLog(L"[系统] 机器人已停止。");
            } else {
                SetStatus(STATUS_ERROR, L"异常退出");
                WCHAR msg[128];
                StringCchPrintfW(msg, 128, L"机器人异常退出（代码 %lu），查看日志", code);
                SetFooter(msg);
                StringCchPrintfW(msg, 128, L"[错误] 机器人进程退出，代码 %lu。", code);
                AppendLog(msg);
            }
            g_stopping = FALSE;
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == 1) {
            KillTimer(hwnd, 1);
            if (g_running) {
                SetStatus(STATUS_RUN, L"运行中");
                SetFooter(L"机器人运行中，按「停止机器人」结束");
                AppendLog(L"[系统] 机器人已启动。在 Telegram 里发 /start 开始使用。");
            }
        }
        return 0;

    case WM_CLOSE:
        if (g_running || g_checking) {
            if (MessageBoxW(hwnd, L"机器人/自检还在运行，退出会一并停止。确定退出吗？",
                            L"确认退出", MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        TerminateBot();
        TerminateCheck();
        StopLocalServer();
        if (g_chatWnd && IsWindow(g_chatWnd))
            DestroyWindow(g_chatWnd);
        if (g_botProc) { CloseHandle(g_botProc); g_botProc = NULL; }
        if (g_botJob) { CloseHandle(g_botJob); g_botJob = NULL; }
        if (g_checkProc) { CloseHandle(g_checkProc); g_checkProc = NULL; }
        if (g_checkJob) { CloseHandle(g_checkJob); g_checkJob = NULL; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ---------------- 入口 ---------------- */

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR cmdLine, int show)
{
    (void)hPrev;
    (void)cmdLine;
    g_hInst = hInst;

    WCHAR envPort[16];
    if (GetEnvironmentVariableW(L"NORTHERN_PORT", envPort, 16) > 0) {
        int v = _wtoi(envPort);
        if (v >= 1024 && v <= 65535) g_port = v;
    }

    HANDLE mutex = NULL;
#ifndef NORTHERN_NO_SINGLETON
    mutex = CreateMutexW(NULL, TRUE, L"NorthernConsole_SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"Northern 已经在运行了。", L"提示",
                    MB_ICONINFORMATION);
        return 0;
    }
#endif

    GetModuleFileNameW(NULL, g_appDir, MAX_PATH);
    WCHAR *slash = wcsrchr(g_appDir, L'\\');
    if (slash) *slash = 0;
    StringCchPrintfW(g_envPath, MAX_PATH, L"%ls\\.env", g_appDir);
    StringCchPrintfW(g_guidePath, MAX_PATH, L"%ls\\使用说明.md", g_appDir);
    PrepareModelEnv();
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);   /* 本地端口探测用 */
    StartVulkanDetect();      /* 后台先探好显卡，省得切换本地模式时等它 */
    LoadCloudConfig();
    LoadProto();
    LoadTurboGetConfig();
    LoadCtxLimit();
    LoadWebSearch();
    LoadTools();
    LoadMcpConfig();
    if (g_toolsOn) McpStartAsync();
    LoadModelProfiles();

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"NaLangBotConsoleWnd";
    if (!RegisterClassExW(&wc)) return 1;

    WNDCLASSEXW chatClass;
    memset(&chatClass, 0, sizeof(chatClass));
    chatClass.cbSize = sizeof(chatClass);
    chatClass.lpfnWndProc = ChatWndProc;
    chatClass.hInstance = hInst;
    chatClass.hCursor = LoadCursorW(NULL, IDC_ARROW);
    chatClass.hIcon = wc.hIcon;
    chatClass.hIconSm = wc.hIconSm;
    chatClass.hbrBackground = NULL;
    chatClass.lpszClassName = L"NaLangChatWnd";
    g_chatClassOk = RegisterClassExW(&chatClass) != 0;


    HDC screen = GetDC(NULL);
    int dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(NULL, screen);
    if (dpi <= 0) dpi = 96;

    int w = MulDiv(1000, dpi, 96);
    int h = MulDiv(760, dpi, 96);

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int maxW = work.right - work.left - MulDiv(40, dpi, 96);
    int maxH = work.bottom - work.top - MulDiv(40, dpi, 96);
    if (w > maxW) w = maxW;
    if (h > maxH) h = maxH;
    int x = work.left + (work.right - work.left - w) / 2;
    int y = work.top + (work.bottom - work.top - h) / 2;

    HWND hwnd = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_COMPOSITED, L"NaLangBotConsoleWnd",
                                L"Northern",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                x, y, w, h,
                                NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    OpenChatWindow();
    if (!g_chatWnd) {
        ShowWindow(hwnd, show);
        UpdateWindow(hwnd);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (mutex) CloseHandle(mutex);
    WSACleanup();
    return (int)msg.wParam;
}
