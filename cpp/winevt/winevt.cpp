// AppObs 阶段 0 探针 2/3 的纯 C++ 版：用户会话侧窗口/前台事件打印。
//
// 与 C# 的 src/win-evt 一一对应：
//   SetWinEventHook(WINEVENT_OUTOFCONTEXT) + RegisterShellHookWindow，只落 hwnd/tid/pid/时间。
// 要回答的问题：WinEvent 是否漏、Shell hook 是否重复、一次双击对应几条窗口事件。
//
// 注意：本工具必须跑在交互用户会话里（Session 0 服务收不到任何用户桌面事件）。
#include "common.h"

#include <windows.h>

#include <map>
#include <set>
#include <string>
#include <vector>

using namespace appobs;

namespace {

constexpr DWORD kWinEventMinObject = EVENT_OBJECT_CREATE;     // 0x8000
constexpr DWORD kWinEventMaxObject = EVENT_OBJECT_UNCLOAKED;  // 0x8018

Clock g_clock;
JsonlWriter* g_sink = nullptr;
bool g_objects = true;
int g_maxObjectEvents = 200000;
int g_durationSeconds = 0;
bool g_showHelp = false;
std::wstring g_outPath = L"out\\win-evt.jsonl";
std::wstring g_countersPath = L"out\\win-evt.counters.json";

UINT g_shellHookMsg = 0;
HWINEVENTHOOK g_hookForeground = nullptr;
HWINEVENTHOOK g_hookObjects = nullptr;
BOOL g_shellHookOk = FALSE;

uint64_t g_written = 0;
uint64_t g_dropped = 0;
uint64_t g_objectEvents = 0;
std::map<std::string, uint64_t> g_counts;
std::set<HWND> g_distinctWindows;

std::string KindOfWinEvent(DWORD ev) {
    switch (ev) {
        case EVENT_SYSTEM_FOREGROUND: return "Foreground";
        case EVENT_OBJECT_CREATE: return "ObjCreate";
        case EVENT_OBJECT_DESTROY: return "ObjDestroy";
        case EVENT_OBJECT_SHOW: return "ObjShow";
        case EVENT_OBJECT_HIDE: return "ObjHide";
        case EVENT_OBJECT_CLOAKED: return "ObjCloaked";
        case EVENT_OBJECT_UNCLOAKED: return "ObjUncloaked";
        default: {
            char b[24]{};
            _snprintf_s(b, sizeof(b), _TRUNCATE, "Event0x%X", ev);
            return b;
        }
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
            if (code == HSHELL_MONITORCHANGED) return "ShellMonitorChanged";
            {
                char b[24]{};
                _snprintf_s(b, sizeof(b), _TRUNCATE, "Shell0x%X", code);
                return b;
            }
    }
}

void Emit(const std::string& kind, HWND hwnd, DWORD tid, DWORD eventTimeMs, const char* via) {
    const int64_t qpc = g_clock.now();

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    const std::string cls = ToUtf8(ClassNameOf(hwnd));
    const std::string title = ToUtf8(MaskTitle(TitleOf(hwnd)));
    const bool visible = IsWindowVisible(hwnd) != FALSE;
    const bool topLevel = GetAncestor(hwnd, GA_ROOT) == hwnd;
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool toolWindow = (exStyle & WS_EX_TOOLWINDOW) != 0;

    char hwndText[24]{};
    _snprintf_s(hwndText, sizeof(hwndText), _TRUNCATE, "0x%llX",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));

    JsonObject o("win-evt", kind, qpc, g_clock);
    o.str("hwnd", hwndText)
        .num("tid", tid)
        .num("pid", pid)
        .str("class", cls)
        .str("titleMasked", title)
        .boolean("visible", visible)
        .boolean("topLevel", topLevel);
    if (toolWindow) o.boolean("toolWindow", true);
    o.str("via", via);
    if (eventTimeMs != 0) o.num("eventTimeMs", eventTimeMs);

    g_sink->write(o.done());
    ++g_written;
    ++g_counts[kind];
    if (g_distinctWindows.size() < 4096) g_distinctWindows.insert(hwnd);
}

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD idThread, DWORD msEventTime) {
    if (hwnd == nullptr) return;
    if (event != EVENT_SYSTEM_FOREGROUND) {
        if (!g_objects) return;
        // 主报告 §2：系统会为控件/插入符/工具栏也发这些事件，必须过滤
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
        if (GetAncestor(hwnd, GA_ROOT) != hwnd) return;
        ++g_objectEvents;
        if (g_maxObjectEvents > 0 && g_objectEvents > static_cast<uint64_t>(g_maxObjectEvents)) {
            if (++g_dropped % 5000 == 1)
                printf("[win-evt] WARN  对象事件超过上限 %d，后续丢弃（只计数）。\n", g_maxObjectEvents);
            return;
        }
    }
    Emit(KindOfWinEvent(event), hwnd, idThread, msEventTime, "winevent");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_shellHookMsg != 0 && msg == g_shellHookMsg) {
        const int code = static_cast<int>(wParam) & 0x7FFF;
        const HWND target = reinterpret_cast<HWND>(lParam);
        if (target) Emit(KindOfShellHook(code), target, 0, 0, "shellhook");
        return 0;
    }
    if (msg == WM_TIMER) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void PrintUsage() {
    printf("winevt (C++ 版) —— 阶段 0 探针：WinEvent(out-of-context) + Shell hook 窗口事件打印\n\n");
    printf("用法: winevt.exe [选项]\n\n");
    printf("  -d, --duration <秒>   采集时长；0 或不给 = 直到 Ctrl+C\n");
    printf("  -o, --out <路径>      JSONL 输出（默认 out\\win-evt.jsonl）\n");
    printf("      --counters <路径> 计数器输出（默认 out\\win-evt.counters.json）\n");
    printf("      --no-objects      只订阅前台 + Shell hook（不做 OBJECT_* 风暴）\n");
    printf("      --max-object-events <n> 对象事件上限，超出只计数不落盘（默认 200000）\n");
    printf("  -h, --help            显示本帮助\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"-d" || a == L"--duration") { if (++i < argc) g_durationSeconds = _wtoi(argv[i]); }
        else if (a == L"-o" || a == L"--out") { if (++i < argc) g_outPath = argv[i]; }
        else if (a == L"--counters") { if (++i < argc) g_countersPath = argv[i]; }
        else if (a == L"--no-objects") { g_objects = false; }
        else if (a == L"--max-object-events") { if (++i < argc) g_maxObjectEvents = _wtoi(argv[i]); }
        else if (a == L"-h" || a == L"--help" || a == L"/?") { g_showHelp = true; }
        else { ErrLine(std::wstring(L"[win-evt] 未知参数: ") + a); g_showHelp = true; }
    }
    if (g_showHelp) { PrintUsage(); return 0; }

    JsonlWriter sink(g_outPath);
    if (!sink.ok()) {
        ErrLine(L"[win-evt] 无法写 " + g_outPath);
        return 3;
    }
    g_sink = &sink;

    const HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* kClass = L"AppObsCppWinEvtSink";

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc)) {
        ErrLine(L"[win-evt] RegisterClassEx 失败: " + std::to_wstring(GetLastError()));
        return 3;
    }

    // 隐藏的顶层窗口：Shell hook 需要与本桌面关联的窗口来收 SHELLHOOK 消息
    HWND hwnd = CreateWindowExW(0, kClass, L"AppObsProbe", 0, 0, 0, 0, 0,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        ErrLine(L"[win-evt] CreateWindowEx 失败: " + std::to_wstring(GetLastError()));
        return 3;
    }

    g_shellHookMsg = RegisterWindowMessageW(L"SHELLHOOK");

    // 与 C# 版一致用 OUTOFCONTEXT；额外 SKIPOWNPROCESS 是为了不让探针自己的隐藏窗口
    // 混进对象事件流（C# 版没有这条，属于本版的刻意差异，记录在文档里）。
    g_hookForeground = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                       nullptr, OnWinEvent, 0, 0,
                                       WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_hookForeground == nullptr)
        printf("[win-evt] WARN  SetWinEventHook(FOREGROUND) 失败, GetLastError=%lu\n", GetLastError());

    if (g_objects) {
        g_hookObjects = SetWinEventHook(kWinEventMinObject, kWinEventMaxObject,
                                        nullptr, OnWinEvent, 0, 0,
                                        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        if (g_hookObjects == nullptr)
            printf("[win-evt] WARN  SetWinEventHook(OBJECT) 失败, GetLastError=%lu\n", GetLastError());
    }

    g_shellHookOk = RegisterShellHookWindow(hwnd);
    if (!g_shellHookOk)
        printf("[win-evt] WARN  RegisterShellHookWindow 失败, GetLastError=%lu（无此信号仍可继续）\n", GetLastError());

    printf("[win-evt] 输出     : %s\n", ToUtf8(g_outPath).c_str());
    printf("[win-evt] 时长     : %s\n", g_durationSeconds > 0 ? "定时" : "Ctrl+C");
    printf("[win-evt] 对象事件 : %s\n", g_objects ? "开（CREATE/SHOW/HIDE/DESTROY/CLOAKED）" : "关");
    printf("[win-evt] 钩子     : foreground=%s, objects=%s, shellhook=%s\n",
           g_hookForeground ? "ok" : "fail", g_hookObjects ? "ok" : "off", g_shellHookOk ? "ok" : "fail");
    printf("[win-evt] 开始采集 —— 现在去双击几个应用。\n");

    if (g_durationSeconds > 0) SetTimer(hwnd, 1, static_cast<UINT>(g_durationSeconds) * 1000, nullptr);

    // 真正的消息泵：out-of-context 回调与 SHELLHOOK 消息都投递到这个队列
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_shellHookOk) DeregisterShellHookWindow(hwnd);
    if (g_hookForeground) UnhookWinEvent(g_hookForeground);
    if (g_hookObjects) UnhookWinEvent(g_hookObjects);

    sink.close();

    // ---- 计数器 JSON（结构与 C# 版保持一致，probe-report 直接摊平）----
    std::string js;
    js += "{\n";
    js += "  \"tool\": \"win-evt\",\n";
    js += "  \"impl\": \"cpp\",\n";
    js += "  \"durationMs\": " + std::to_string(static_cast<long long>(g_durationSeconds) * 1000) + ",\n";
    js += "  \"recordsWritten\": " + std::to_string(g_written) + ",\n";
    js += "  \"dropped\": " + std::to_string(g_dropped) + ",\n";
    js += "  \"objectEvents\": " + std::to_string(g_objectEvents) + ",\n";
    js += "  \"distinctWindows\": " + std::to_string(g_distinctWindows.size()) + ",\n";

    if (g_counts.empty()) {
        js += "  \"counts\": {},\n";
    } else {
        js += "  \"counts\": {\n";
        size_t i = 0;
        for (const auto& kv : g_counts) {
            js += "    \"" + JsonEscape(kv.first) + "\": " + std::to_string(kv.second);
            js += (++i < g_counts.size()) ? ",\n" : "\n";
        }
        js += "  },\n";
    }
    js += "  \"hooks\": {\n";
    js += "    \"foreground\": " + std::string(g_hookForeground ? "true" : "false") + ",\n";
    js += "    \"objects\": " + std::string(g_hookObjects ? "true" : "false") + ",\n";
    js += "    \"shellHook\": " + std::string(g_shellHookOk ? "true" : "false") + "\n";
    js += "  }\n";
    js += "}\n";

    WriteTextUtf8(g_countersPath, js);

    printf("\n================ 采集结束 ================\n");
    for (const auto& kv : g_counts) printf("  %-26s = %llu\n", kv.first.c_str(), static_cast<unsigned long long>(kv.second));
    printf("  distinctWindows            = %zu\n", g_distinctWindows.size());
    printf("  records                    = %llu (dropped %llu)\n",
           static_cast<unsigned long long>(g_written), static_cast<unsigned long long>(g_dropped));
    printf("==========================================\n");
    return 0;
}
