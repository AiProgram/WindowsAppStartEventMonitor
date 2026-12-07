// AppObs 简化实现 —— 用户会话侧 agent（纯 C++ / 纯 Win32，无 UIA、无 COM、无 .NET）
//
// 职责只有一件事：把「用户语义」变成带 QPC 时间戳的结构化元组。
//   1. SetWinEventHook(WINEVENT_OUTOFCONTEXT)：FOREGROUND + OBJECT_CREATE/SHOW/DESTROY/CLOAKED
//   2. RegisterShellHookWindow：HSHELL_WINDOWCREATED/ACTIVATED/...
//   3. 纯 Win32 的「可交互」近似：GetGUIThreadInfo + SendMessageTimeout(WM_NULL)
//
// 上行有两条路（本 demo 同时提供，便于验证）：
//   - JSONL 落盘（离线对账、与 C# 探针直接比较）
//   - TraceLogging ETW 自报（生产形态：服务在自己的 ETW 会话里直接收，不需要命名管道）
#include "common.h"

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <TraceLoggingProvider.h>

#include <string>
#include <vector>
#include <atomic>

TRACELOGGING_DEFINE_PROVIDER(g_hAgentProvider, "AiProgram.AppObs.Agent",
                             (0x7f3a2b1c, 0x8d4e, 0x4c9a, 0x9b, 0x21, 0x5e, 0x7a, 0x11, 0x2f, 0x33, 0x44));

using namespace appobs;

namespace {

constexpr UINT kWinEventMinObject = EVENT_OBJECT_CREATE;      // 0x8000
constexpr UINT kWinEventMaxObject = EVENT_OBJECT_UNCLOAKED;   // 0x8018

Clock g_clock;
JsonlWriter* g_sink = nullptr;
bool g_objects = true;
bool g_traceLogging = false;
UINT g_shellHookMsg = 0;
uint64_t g_emitted = 0;
uint64_t g_dropped = 0;

std::string KindOfWinEvent(DWORD ev) {
    switch (ev) {
        case EVENT_SYSTEM_FOREGROUND: return "Foreground";
        case EVENT_OBJECT_CREATE: return "ObjCreate";
        case EVENT_OBJECT_DESTROY: return "ObjDestroy";
        case EVENT_OBJECT_SHOW: return "ObjShow";
        case EVENT_OBJECT_HIDE: return "ObjHide";
        case EVENT_OBJECT_CLOAKED: return "ObjCloaked";
        case EVENT_OBJECT_UNCLOAKED: return "ObjUncloaked";
        default: return "WinEvent0x" + [ev] { char b[16]; _snprintf_s(b, sizeof(b), _TRUNCATE, "%X", ev); return std::string(b); }();
    }
}

std::string KindOfShellHook(int code) {
    switch (code) {
        case HSHELL_WINDOWCREATED: return "ShellWindowCreated";
        case HSHELL_WINDOWDESTROYED: return "ShellWindowDestroyed";
        case HSHELL_WINDOWACTIVATED: return "ShellWindowActivated";
        case HSHELL_REDRAW: return "ShellRedraw";
        case HSHELL_WINDOWREPLACING: return "ShellWindowReplacing";
        case HSHELL_WINDOWREPLACED: return "ShellWindowReplaced";
        default:
            if (code == (HSHELL_WINDOWACTIVATED | HSHELL_HIGHBIT)) return "ShellRudeAppActivated";
            if (code == (HSHELL_REDRAW | HSHELL_HIGHBIT)) return "ShellFlash";
            return "ShellHook0x" + [code] { char b[16]; _snprintf_s(b, sizeof(b), _TRUNCATE, "%X", code); return std::string(b); }();
    }
}

bool IsTopLevel(HWND hwnd) { return GetAncestor(hwnd, GA_ROOT) == hwnd; }

bool IsCloaked(HWND hwnd) {
    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) return cloaked != 0;
    return false;
}

// 「可交互」近似：前台线程的输入队列是否还有未处理输入 + 窗口是否还响应消息。
// 这是替代 UIA IsEnabled/IsKeyboardFocusable 的纯 Win32 手段，属启发式，必须如实标注。
DWORD QueryGuiFlags(DWORD* outActivePid) {
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (!GetGUIThreadInfo(GetWindowThreadProcessId(GetForegroundWindow(), outActivePid), &gti)) {
        if (outActivePid) *outActivePid = 0;
        return 0;
    }
    return gti.flags;
}

double PingWindow(HWND hwnd) {
    if (!hwnd) return -1.0;
    const int64_t t0 = g_clock.now();
    DWORD_PTR result = 0;
    SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &result);
    return g_clock.ms(g_clock.now() - t0);
}

// UWP/WinUI 的三方窗口：真正的应用进程在 ApplicationFrameHost 的子窗口里。
// 这一步替代了 UIA 的 WindowOpenedEvent，纯 Win32。
struct ChildProbe {
    DWORD pid = 0;
    std::wstring cls;
};

BOOL CALLBACK EnumChildProc(HWND child, LPARAM param) {
    auto* out = reinterpret_cast<std::vector<ChildProbe>*>(param);
    ChildProbe p;
    GetWindowThreadProcessId(child, &p.pid);
    p.cls = ClassNameOf(child);
    out->push_back(std::move(p));
    return TRUE;
}

DWORD ResolveUwpAppPid(HWND frameWindow, DWORD hostPid) {
    std::vector<ChildProbe> kids;
    EnumChildWindows(frameWindow, EnumChildProc, reinterpret_cast<LPARAM>(&kids));
    // 优先 CoreWindow（UWP 内容宿主），否则任取一个不同 PID 的子窗口
    for (const auto& k : kids) {
        if (k.pid != 0 && k.pid != hostPid && k.cls.find(L"CoreWindow") != std::wstring::npos) return k.pid;
    }
    for (const auto& k : kids) {
        if (k.pid != 0 && k.pid != hostPid) return k.pid;
    }
    return 0;
}

// T0 折中方案：不装输入钩子，用「最后一次输入」的时间戳做区间估计。
// 精度受 GetTickCount 约 15.6ms 量化限制，但不能得到按键内容，安全评审风险最低。
struct LastInput {
    int64_t t0Qpc = -1;
    int64_t ageMs = -1;
};

LastInput QueryLastInput(const Clock& clock) {
    LastInput r;
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return r;
    const DWORD now = GetTickCount();
    const DWORD age = now - lii.dwTime;   // 32 位回绕语义与系统一致
    r.ageMs = static_cast<int64_t>(age);
    r.t0Qpc = clock.now() - static_cast<int64_t>(age) * clock.freq() / 1000;
    return r;
}

void Emit(const std::string& kind, HWND hwnd, DWORD tid, const char* via) {
    const int64_t qpc = g_clock.now();
    DWORD pid = 0;
    if (hwnd) GetWindowThreadProcessId(hwnd, &pid);

    const std::string cls = ToUtf8(ClassNameOf(hwnd));
    const std::string title = ToUtf8(MaskTitle(TitleOf(hwnd)));
    const bool visible = hwnd && IsWindowVisible(hwnd);
    const bool topLevel = hwnd && IsTopLevel(hwnd);
    const bool cloaked = hwnd && IsCloaked(hwnd);

    JsonObject o("agent", kind, qpc, g_clock);
    o.num("pid", pid).num("tid", tid).str("via", via).str("class", cls).str("titleMasked", title);
    o.boolean("visible", visible).boolean("topLevel", topLevel).boolean("cloaked", cloaked);

    char hwndText[24];
    _snprintf_s(hwndText, sizeof(hwndText), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
    o.str("hwnd", hwndText);

    // UWP：窗口 PID 是 ApplicationFrameHost，真正的应用进程在子窗口里
    DWORD appPid = 0;
    if (cls == "ApplicationFrameWindow" || cls == "Windows.UI.Core.CoreWindow") {
        appPid = ResolveUwpAppPid(hwnd, pid);
    }
    if (appPid != 0 && appPid != pid) {
        o.num("hostPid", static_cast<int64_t>(pid));
        o.num("appPid", static_cast<int64_t>(appPid));
    }

    const bool isForeground = kind == "Foreground";
    if (isForeground) {
        DWORD activePid = 0;
        const DWORD guiFlags = QueryGuiFlags(&activePid);
        o.num("guiFlags", static_cast<int64_t>(guiFlags));
        o.real("respondMs", PingWindow(hwnd));
        // QS_* 位：有未处理输入说明队列还忙，可交互判据要打折扣
        o.boolean("queueBusy", (guiFlags & (QS_KEY | QS_MOUSEBUTTON | QS_MOUSEMOVE | QS_PAINT | QS_SENDMESSAGE)) != 0);

        // T0 折中：最后一次输入的时刻（不含按键内容），供 fusion 做区间估计
        const LastInput li = QueryLastInput(g_clock);
        if (li.t0Qpc > 0) {
            o.num("inputAgeMs", li.ageMs);
            o.num("t0InputQpc", li.t0Qpc);
        }
    }

    const std::string line = o.done();
    g_sink->write(line);
    ++g_emitted;

    if (g_traceLogging) {
        TraceLoggingWrite(g_hAgentProvider, "WindowEvent",
                          TraceLoggingString(kind.c_str(), "kind"),
                          TraceLoggingUInt32(pid, "pid"),
                          TraceLoggingString(hwndText, "hwnd"),
                          TraceLoggingBool(visible, "visible"),
                          TraceLoggingBool(cloaked, "cloaked"),
                          TraceLoggingInt64(qpc, "qpc"));
    }
}

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD idThread, DWORD) {
    if (event != EVENT_SYSTEM_FOREGROUND) {
        if (!g_objects) return;
        // 主报告 §2：控件/插入符/工具栏都会发这些事件，必须按 OBJID_WINDOW + 顶层窗口过滤
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
        if (!hwnd || !IsTopLevel(hwnd)) return;
    }
    if (!hwnd) return;
    Emit(KindOfWinEvent(event), hwnd, idThread, "winevent");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_shellHookMsg != 0 && msg == g_shellHookMsg) {
        const int code = static_cast<int>(wParam) & 0x7FFF;
        const HWND target = reinterpret_cast<HWND>(lParam);
        if (target) Emit(KindOfShellHook(code), target, 0, "shellhook");
        return 0;
    }
    if (msg == WM_TIMER) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void PrintUsage() {
    printf("agent (C++ 简化实现) —— 无 UIA 的窗口/前台事件采集\n\n");
    printf("用法: agent.exe [选项]\n\n");
    printf("  -d, --duration <秒>   采集时长；0 或不给 = 直到 Ctrl+C\n");
    printf("  -o, --out <路径>      JSONL 输出（默认 out\\agent-cpp.jsonl）\n");
    printf("      --no-objects      只订阅前台 + Shell hook（不做 OBJECT_* 风暴）\n");
    printf("      --tl              同时用 TraceLogging 自报 ETW（生产形态的上行通道）\n");
    printf("  -h, --help            显示本帮助\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    int durationSeconds = 0;
    std::wstring outPath = L"out\\agent-cpp.jsonl";

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"-d" || a == L"--duration") { if (++i < argc) durationSeconds = _wtoi(argv[i]); }
        else if (a == L"-o" || a == L"--out") { if (++i < argc) outPath = argv[i]; }
        else if (a == L"--no-objects") { g_objects = false; }
        else if (a == L"--tl") { g_traceLogging = true; }
        else if (a == L"-h" || a == L"--help") { PrintUsage(); return 0; }
    }

    if (g_traceLogging) TraceLoggingRegister(g_hAgentProvider);

    JsonlWriter sink(outPath);
    if (!sink.ok()) {
        fwprintf(stderr, L"无法写输出文件: %s\n", outPath.c_str());
        return 3;
    }
    g_sink = &sink;

    const HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* kClass = L"AppObsCppAgentSink";

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc)) {
        fwprintf(stderr, L"RegisterClassEx 失败: %lu\n", GetLastError());
        return 3;
    }

    HWND hwnd = CreateWindowExW(0, kClass, L"AppObsCppAgent", 0, 0, 0, 0, 0,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        fwprintf(stderr, L"CreateWindowEx 失败: %lu\n", GetLastError());
        return 3;
    }

    g_shellHookMsg = RegisterWindowMessageW(L"SHELLHOOK");

    HWINEVENTHOOK hFg = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                        nullptr, OnWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    HWINEVENTHOOK hObj = nullptr;
    if (g_objects) {
        hObj = SetWinEventHook(kWinEventMinObject, kWinEventMaxObject,
                               nullptr, OnWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    const BOOL shellOk = RegisterShellHookWindow(hwnd);

    printf("[agent] 输出      : %s\n", ToUtf8(outPath).c_str());
    printf("[agent] 时长      : %s\n", durationSeconds > 0 ? "定时" : "Ctrl+C");
    printf("[agent] 钩子      : foreground=%s objects=%s shellhook=%s tl=%s\n",
           hFg ? "ok" : "fail", hObj ? "ok" : "off", shellOk ? "ok" : "fail", g_traceLogging ? "on" : "off");

    if (durationSeconds > 0) SetTimer(hwnd, 1, static_cast<UINT>(durationSeconds) * 1000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (shellOk) DeregisterShellHookWindow(hwnd);
    if (hFg) UnhookWinEvent(hFg);
    if (hObj) UnhookWinEvent(hObj);
    sink.close();
    if (g_traceLogging) TraceLoggingUnregister(g_hAgentProvider);

    printf("[agent] 记录 %llu 条\n", static_cast<unsigned long long>(g_emitted));
    return 0;
}
