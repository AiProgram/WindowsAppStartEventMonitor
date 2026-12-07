// AppObs 简化实现 —— 融合器（纯 C++）
//
// 输入：etw-proc / collector 的进程事实 + agent 的窗口事实
// 输出：launch 记录（只到 t1c 首次可见） + 覆盖率报告
//
// 本版三处增强（对应「低代价三项」）：
//   1. UWP 宿主跳转：agent 给出 appPid 时，用它代替 ApplicationFrameHost 的 PID 做归因
//   2. PPID 归并：B 级不再「时间窗里抓第一个」，而是按 父PID / 父进程名 收敛
//   3. T0 折中：用 GetLastInputInfo 的最后输入时刻做区间估计（不装输入钩子）
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace appobs;

namespace {

// ---------------------------------------------------------------- 极简扁平 JSON 读取
class FlatJson {
public:
    static bool parse(std::string_view line, FlatJson& out) {
        size_t i = 0;
        auto skipWs = [&] { while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i; };
        skipWs();
        if (i >= line.size() || line[i] != '{') return false;
        ++i;
        while (i < line.size()) {
            skipWs();
            if (i < line.size() && line[i] == '}') return true;
            if (i >= line.size() || line[i] != '"') return false;
            std::string key;
            if (!readString(line, i, key)) return false;
            skipWs();
            if (i >= line.size() || line[i] != ':') return false;
            ++i;
            skipWs();
            if (i >= line.size()) return false;

            std::string value;
            if (line[i] == '"') {
                if (!readString(line, i, value)) return false;
            } else if (line[i] == '{' || line[i] == '[') {
                if (!skipNested(line, i)) return false;
                value = "<nested>";
            } else {
                const size_t start = i;
                while (i < line.size() && line[i] != ',' && line[i] != '}' && line[i] != '\r') ++i;
                value = std::string(line.substr(start, i - start));
                while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
            }
            out.kv_[key] = value;

            skipWs();
            if (i < line.size() && line[i] == ',') { ++i; continue; }
            if (i < line.size() && line[i] == '}') return true;
        }
        return true;
    }

    const std::string* get(std::string_view key) const {
        auto it = kv_.find(std::string(key));
        return it == kv_.end() ? nullptr : &it->second;
    }
    std::string str(std::string_view key) const { const auto* v = get(key); return v ? *v : std::string(); }
    int64_t num(std::string_view key) const { const auto* v = get(key); return v ? _strtoi64(v->c_str(), nullptr, 10) : 0; }
    bool boolean(std::string_view key) const { const auto* v = get(key); return v && (*v == "true" || *v == "1"); }

private:
    static bool readString(std::string_view line, size_t& i, std::string& out) {
        if (i >= line.size() || line[i] != '"') return false;
        ++i;
        out.clear();
        while (i < line.size()) {
            const char c = line[i++];
            if (c == '\\' && i < line.size()) {
                const char e = line[i++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    default: out += e; break;
                }
            } else if (c == '"') {
                return true;
            } else {
                out += c;
            }
        }
        return false;
    }

    static bool skipNested(std::string_view line, size_t& i) {
        int depth = 0;
        while (i < line.size()) {
            const char c = line[i];
            if (c == '"') {
                ++i;
                while (i < line.size()) {
                    if (line[i] == '\\') { i += 2; continue; }
                    if (line[i] == '"') { ++i; break; }
                    ++i;
                }
                continue;
            }
            if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') {
                --depth;
                if (depth == 0) { ++i; return true; }
            }
            ++i;
        }
        return false;
    }

    std::map<std::string, std::string> kv_;
};

// ---------------------------------------------------------------- 数据
struct ProcStart {
    int64_t qpc = 0;
    uint32_t pid = 0, ppid = 0;
    std::string exe, imagePath, packageFullName, handleProbe;
};

struct WindowEvent {
    int64_t qpc = 0;
    std::string kind, hwnd, cls, titleMasked;
    uint32_t pid = 0, hostPid = 0, appPid = 0;
    bool visible = false, cloaked = false, topLevel = false, queueBusy = false;
    int64_t inputAgeMs = -1, t0InputQpc = -1;
    double respondMs = -1.0;
};

int64_t g_qpcFreq = 10'000'000;

int64_t MsToTicks(int64_t ms) { return ms * g_qpcFreq / 1000; }
double TicksToMs(int64_t ticks) { return static_cast<double>(ticks) * 1000.0 / static_cast<double>(g_qpcFreq); }

const std::set<std::string>& InfraExes() {
    static const std::set<std::string> s = {
        "svchost.exe", "conhost.exe", "csrss.exe", "wininit.exe", "winlogon.exe", "smss.exe",
        "services.exe", "lsass.exe", "dwm.exe", "fontdrvhost.exe", "RuntimeBroker.exe",
        "SearchProtocolHost.exe", "SearchFilterHost.exe", "sihost.exe", "taskhostw.exe", "ctfmon.exe",
        "WmiPrvSE.exe", "dllhost.exe", "audiodg.exe", "spoolsv.exe", "SearchIndexer.exe",
        "backgroundTaskHost.exe", "ShellExperienceHost.exe", "StartMenuExperienceHost.exe",
        "TextInputHost.exe", "ApplicationFrameHost.exe", "SystemSettings.exe", "LockApp.exe",
        "MoUsoCoreWorker.exe", "SecurityHealthSystray.exe", "msedgeupdate.exe", "MicrosoftEdgeUpdate.exe",
        "etw-proc.exe", "win-evt.exe", "probe-report.exe", "ident.exe", "agent.exe", "collector.exe",
    };
    return s;
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return s;
}

bool IsInfra(const std::string& exe) {
    if (exe.empty()) return true;
    const std::string lower = Lower(exe);
    for (const auto& e : InfraExes()) if (Lower(e) == lower) return true;
    return false;
}

// 用户动作的常见发起者：由它拉起进程时，归因置信度介于 A 与纯时间窗之间
bool IsUserLauncher(const std::string& exe) {
    static const std::set<std::string> s = {
        "explorer.exe", "cmd.exe", "powershell.exe", "pwsh.exe", "windowsterminal.exe",
        "startmenuexperiencehost.exe", "shellexperiencehost.exe", "applicationframehost.exe",
        "searchapp.exe", "searchhost.exe", "taskmgr.exe",
    };
    return s.count(Lower(exe)) > 0;
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = (p / 100.0) * (v.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(lo + 1, v.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

struct Action {
    int64_t evQpc = 0;      // 窗口事件的 QPC（去重用）
    int64_t t0 = 0;         // 采用的 T0（可能是最后一次输入时刻）
    std::string t0Source;   // lastInput | foreground
    std::string hwnd, cls;
    uint32_t windowPid = 0; // 窗口所属 PID（UWP 时是 ApplicationFrameHost）
    uint32_t effPid = 0;    // 归因用的 PID（UWP 时是真实应用进程）
};

struct Launch {
    int64_t t0 = 0, t1a = -1, t1b = -1, t1c = -1;
    uint32_t pid = 0;
    std::string verdict, t0Source, app, cls, launchKind;
    double confidence = 0.0;
    bool queueBusy = false;
    double respondMs = -1.0;
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring etwPath = L"out\\etw-proc.jsonl";
    std::wstring agentPath = L"out\\agent-cpp.jsonl";
    std::wstring outJsonl = L"out\\launches-cpp.jsonl";
    std::wstring outMd = L"out\\coverage-cpp.md";
    std::wstring title = L"C++ 简化实现（无 UIA）";

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--etw") { if (++i < argc) etwPath = argv[i]; }
        else if (a == L"--agent") { if (++i < argc) agentPath = argv[i]; }
        else if (a == L"-o") { if (++i < argc) outJsonl = argv[i]; }
        else if (a == L"--md") { if (++i < argc) outMd = argv[i]; }
        else if (a == L"--title") { if (++i < argc) title = argv[i]; }
        else if (a == L"-h" || a == L"--help") {
            printf("fusion (C++ 简化实现)\n\n  --etw <路径>   进程事实 JSONL\n  --agent <路径> 窗口事实 JSONL\n  -o <路径>      launch 记录输出\n  --md <路径>    覆盖率报告输出\n");
            return 0;
        }
    }

    { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); g_qpcFreq = f.QuadPart; }

    // ---- 读进程事实 ----
    std::vector<ProcStart> starts;
    {
        std::ifstream in(etwPath);
        if (!in) { printf("读不到 %s\n", ToUtf8(etwPath).c_str()); return 1; }
        std::string line;
        while (std::getline(in, line)) {
            if (line.find("\"kind\":\"ProcessStart\"") == std::string::npos) continue;
            FlatJson j;
            if (!FlatJson::parse(line, j)) continue;
            ProcStart p;
            p.qpc = j.num("qpc");
            p.pid = static_cast<uint32_t>(j.num("pid"));
            p.ppid = static_cast<uint32_t>(j.num("ppid"));
            p.exe = j.str("exe");
            p.imagePath = j.str("imagePath");
            p.packageFullName = j.str("packageFullName");
            p.handleProbe = j.str("handleProbe");
            starts.push_back(std::move(p));
        }
        std::sort(starts.begin(), starts.end(), [](const ProcStart& a, const ProcStart& b) { return a.qpc < b.qpc; });
    }

    // pid -> exe（用于判断「谁拉起了它」）
    std::map<uint32_t, std::string> exeOfPid;
    for (const auto& s : starts) exeOfPid[s.pid] = s.exe;

    // ---- 读窗口事实 ----
    std::vector<WindowEvent> events;
    {
        std::ifstream in(agentPath);
        if (!in) { printf("读不到 %s\n", ToUtf8(agentPath).c_str()); return 1; }
        std::string line;
        while (std::getline(in, line)) {
            FlatJson j;
            if (!FlatJson::parse(line, j)) continue;
            WindowEvent e;
            e.qpc = j.num("qpc");
            e.kind = j.str("kind");
            e.hwnd = j.str("hwnd");
            e.cls = j.str("class");
            e.titleMasked = j.str("titleMasked");
            e.pid = static_cast<uint32_t>(j.num("pid"));
            e.hostPid = static_cast<uint32_t>(j.num("hostPid"));
            e.appPid = static_cast<uint32_t>(j.num("appPid"));
            e.visible = j.boolean("visible");
            e.cloaked = j.boolean("cloaked");
            e.topLevel = j.boolean("topLevel");
            e.queueBusy = j.boolean("queueBusy");
            if (const auto* v = j.get("inputAgeMs")) e.inputAgeMs = _strtoi64(v->c_str(), nullptr, 10);
            if (const auto* v = j.get("t0InputQpc")) e.t0InputQpc = _strtoi64(v->c_str(), nullptr, 10);
            if (const auto* v = j.get("respondMs")) e.respondMs = atof(v->c_str());
            events.push_back(std::move(e));
        }
        std::sort(events.begin(), events.end(), [](const WindowEvent& a, const WindowEvent& b) { return a.qpc < b.qpc; });
    }

    // UWP 跳转：窗口 PID 是 ApplicationFrameHost，但 appPid 可能出现在该 hwnd 的任意事件上，
    // 因此按 hwnd 建全局映射，而不是只看前台那一条。
    std::map<std::string, uint32_t> appPidOfHwnd;
    for (const auto& e : events) {
        if (e.appPid != 0 && e.appPid != e.pid) appPidOfHwnd[e.hwnd] = e.appPid;
    }

    const int64_t lookback = MsToTicks(1500);
    const int64_t window = MsToTicks(5000);
    const int64_t dedupe = MsToTicks(300);

    // ---- T0：前台切换 + Shell 激活 ----
    std::vector<Action> actions;
    for (const auto& e : events) {
        if (e.kind != "Foreground" && e.kind != "ShellWindowActivated" && e.kind != "ShellRudeAppActivated") continue;
        if (!actions.empty()) {
            const auto& last = actions.back();
            if (last.hwnd == e.hwnd && (e.qpc - last.evQpc) < dedupe) continue;
        }
        Action a;
        a.evQpc = e.qpc;
        a.hwnd = e.hwnd;
        a.cls = e.cls;
        a.windowPid = e.pid;
        a.effPid = e.pid;
        if (e.appPid != 0 && e.appPid != e.pid) a.effPid = e.appPid;          // 前台事件自带
        else if (auto it = appPidOfHwnd.find(e.hwnd); it != appPidOfHwnd.end()) a.effPid = it->second;  // 同 hwnd 其他事件
        // T0 判据：只有「人点的」才用最后输入时刻。
        // 两个条件同时成立才算：① 最后一次输入在 300ms 内；② 该窗口确实是新出现的。
        // 否则判定为「程序拉的」，回退到前台事件时刻 —— 脚本用 Start-Process 拉起时属于后者。
        // 判据②：该动作对应的进程（含 UWP 跳转后的 appPid）在输入之后出现了新窗口。
        // 不能只比前台那个 hwnd —— UWP 的新窗口是 ApplicationFrameHost 用另一个 hwnd 开的。
        bool humanDriven = false;
        if (e.t0InputQpc > 0 && e.inputAgeMs >= 0 && e.inputAgeMs <= 300) {
            for (const auto& w : events) {
                if (w.kind != "ObjCreate" && w.kind != "ObjShow" && w.kind != "ShellWindowCreated") continue;
                if (w.qpc < e.t0InputQpc - MsToTicks(100)) continue;
                if (w.qpc > e.t0InputQpc + MsToTicks(2000)) continue;
                const uint32_t wEffPid = (w.appPid != 0 && w.appPid != w.pid) ? w.appPid : w.pid;
                if (wEffPid == a.effPid || w.pid == a.effPid) { humanDriven = true; break; }
            }
        }
        if (humanDriven) {
            // GetTickCount 只有约 15.6ms 量化，推算出的输入时刻可能略微晚于它引发的窗口事件，
            // 这里钳到事件时刻，避免出现「T0 晚于 T1b」这种倒挂。
            a.t0 = (e.t0InputQpc < e.qpc) ? e.t0InputQpc : e.qpc;
            a.t0Source = "lastInput";
        } else {
            a.t0 = e.qpc;
            a.t0Source = "foreground";
        }
        actions.push_back(std::move(a));
    }

    // ---- 归因 ----
    std::vector<Launch> launches;
    for (const auto& a : actions) {
        Launch L;
        L.t0 = a.t0;
        L.t0Source = a.t0Source;
        L.pid = a.effPid;
        L.cls = a.cls;
        L.confidence = 0.35;  // 有 T0

        const ProcStart* samePid = nullptr;   // A：窗口 PID 直接命中
        const ProcStart* childOfWin = nullptr; // B1：由窗口所属进程拉起
        const ProcStart* byLauncher = nullptr; // B2：由已知用户发起者拉起
        for (const auto& s : starts) {
            if (s.qpc < a.t0 - lookback || s.qpc > a.t0 + window) continue;
            if (!samePid && s.pid == a.effPid) samePid = &s;
            if (!childOfWin && a.effPid != 0 && s.ppid == a.effPid && !IsInfra(s.exe)) childOfWin = &s;
            if (!byLauncher && !IsInfra(s.exe)) {
                auto it = exeOfPid.find(s.ppid);
                if (it != exeOfPid.end() && IsUserLauncher(it->second)) byLauncher = &s;
            }
        }

        double attr = 0.0;
        const ProcStart* chosen = nullptr;
        if (samePid) {
            L.verdict = "A";
            chosen = samePid;
            attr = 1.0;
        } else if (childOfWin) {
            L.verdict = "B1";
            chosen = childOfWin;
            attr = 0.8;
        } else if (byLauncher) {
            L.verdict = "B2";
            chosen = byLauncher;
            attr = 0.55;
        } else {
            L.verdict = "C";
            attr = 0.4;
        }

        if (chosen) {
            L.app = chosen->exe;
            L.t1a = chosen->qpc;
            L.launchKind = "newInstance";
        } else {
            L.launchKind = "reused";
        }
        L.confidence += 0.25 * attr;

        // 身份完整度：有路径/包身份即满分
        if (chosen) {
            const bool hasPath = !chosen->imagePath.empty() && !chosen->exe.empty();
            const bool hasPkg = !chosen->packageFullName.empty();
            L.confidence += 0.2 * (hasPath || hasPkg ? 1.0 : 0.0);
        }
        // 稳定判据（t1e/t1f）不提供，这 0.2 固定拿不到

        // T1b / T1c：按归因后的 PID 找窗口事件
        for (const auto& e : events) {
            const uint32_t effPid = (e.appPid != 0 && e.appPid != e.pid) ? e.appPid : e.pid;
            if (effPid != L.pid && e.pid != L.pid) continue;
            if (e.qpc < a.t0 - lookback || e.qpc > a.t0 + window) continue;
            if (L.t1b < 0 && (e.kind == "ObjCreate" || e.kind == "ShellWindowCreated") && e.topLevel) L.t1b = e.qpc;
            if (L.t1c < 0 && e.visible && !e.cloaked && e.topLevel &&
                (e.kind == "ObjShow" || e.kind == "Foreground" || e.kind == "ShellWindowActivated")) {
                L.t1c = e.qpc;
                L.queueBusy = e.queueBusy;
                L.respondMs = e.respondMs;
            }
        }

        if (L.t1a >= 0 && L.t1c >= 0 && L.t1c < L.t1a) {
            // 窗口在进程创建之前就可见，说明这条不是该进程的窗口，不能拿来当启动耗时
            L.t1c = -1;
        }
        launches.push_back(std::move(L));
    }

    // ---- 写 launch 记录 ----
    JsonlWriter out(outJsonl);
    size_t idx = 0;
    for (const auto& L : launches) {
        ++idx;
        char id[32];
        _snprintf_s(id, sizeof(id), _TRUNCATE, "L%04zu", idx);
        std::string line = "{";
        line += "\"launchId\":\"" + std::string(id) + "\"";
        line += ",\"pid\":" + std::to_string(L.pid);
        line += ",\"verdict\":\"" + L.verdict + "\"";
        line += ",\"t0Source\":\"" + L.t0Source + "\"";
        line += ",\"launchKind\":\"" + L.launchKind + "\"";
        line += ",\"app\":\"" + JsonEscape(L.app) + "\"";
        line += ",\"t0\":" + std::to_string(L.t0);
        line += ",\"t1a\":" + (L.t1a >= 0 ? std::to_string(L.t1a) : "null");
        line += ",\"t1b\":" + (L.t1b >= 0 ? std::to_string(L.t1b) : "null");
        line += ",\"t1c\":" + (L.t1c >= 0 ? std::to_string(L.t1c) : "null");
        char buf[96];
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, ",\"durVisibleFromT0Ms\":%.1f", L.t1c >= 0 ? TicksToMs(L.t1c - L.t0) : -1.0);
        line += buf;
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, ",\"durVisibleFromProcMs\":%.1f", (L.t1c >= 0 && L.t1a >= 0) ? TicksToMs(L.t1c - L.t1a) : -1.0);
        line += buf;
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, ",\"confidence\":%.2f", L.confidence);
        line += buf;
        line += ",\"queueBusy\":";
        line += L.queueBusy ? "true" : "false";
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, ",\"respondMs\":%.1f", L.respondMs);
        line += buf;
        line += ",\"missing\":[\"t1e\",\"t1f\"],\"degraded\":[\"uia:disabled\",\"t1e:unobserved\",\"t1f:heuristic\"]";
        line += "}";
        out.write(line);
    }
    out.close();

    // ---- 报告 ----
    std::vector<double> fromT0, fromProc;
    for (const auto& L : launches) {
        if (L.t1c >= 0) fromT0.push_back(TicksToMs(L.t1c - L.t0));
        if (L.t1c >= 0 && L.t1a >= 0) fromProc.push_back(TicksToMs(L.t1c - L.t1a));
    }

    size_t nA = 0, nB1 = 0, nB2 = 0, nC = 0, nInput = 0;
    for (const auto& L : launches) {
        if (L.verdict == "A") ++nA;
        else if (L.verdict == "B1") ++nB1;
        else if (L.verdict == "B2") ++nB2;
        else ++nC;
        if (L.t0Source == "lastInput") ++nInput;
    }
    double confSum = 0.0;
    for (const auto& L : launches) confSum += L.confidence;

    std::ofstream md(outMd);
    const Clock reportClock;
    md << "# " << ToUtf8(title) << " · 实测\n\n";
    md << "> 生成时间：" << reportClock.toIso(reportClock.now()) << "\n\n";
    md << "## 1. 覆盖结论\n\n";
    md << "| 指标 | 值 |\n|---|---|\n";
    md << "| 用户动作（T0 去重） | " << launches.size() << " |\n";
    md << "| A 级（窗口 PID 直接命中进程） | " << nA << " |\n";
    md << "| B1 级（由窗口所属进程拉起，含 UWP 跳转后） | " << nB1 << " |\n";
    md << "| B2 级（由 explorer/cmd 等已知发起者拉起） | " << nB2 << " |\n";
    md << "| C 级（复用，无进程事件） | " << nC << " |\n";
    md << "| T0 取自最后一次输入（GetLastInputInfo） | " << nInput << " / " << launches.size() << " |\n";
    md << "| t1c−t0 P50 / P95 | " << Percentile(fromT0, 50) << " ms / " << Percentile(fromT0, 95) << " ms |\n";
    md << "| **t1c−t1a P50 / P95** | **" << Percentile(fromProc, 50) << " ms / " << Percentile(fromProc, 95) << " ms** |\n";
    md << "| 平均 confidence | " << (launches.empty() ? 0.0 : confSum / launches.size()) << " |\n";
    md << "| degraded | `uia:disabled` `t1e:unobserved` `t1f:heuristic` |\n\n";

    md << "## 2. 时间线\n\n";
    md << "| # | 应用 | 结论 | T0 来源 | t1a−t0 | t1b−t0 | t1c−t0 | t1c−t1a | confidence |\n";
    md << "|---|---|---|---|---|---|---|---|---|\n";
    idx = 0;
    for (const auto& L : launches) {
        ++idx;
        auto d = [&](int64_t t) {
            if (t < 0) return std::string("-");
            char b[32];
            _snprintf_s(b, sizeof(b), _TRUNCATE, "%.0f", TicksToMs(t - L.t0));
            return std::string(b);
        };
        auto d2 = [&](int64_t ticks) {
            char b[32];
            _snprintf_s(b, sizeof(b), _TRUNCATE, "%.0f", TicksToMs(ticks));
            return std::string(b);
        };
        md << "| " << idx << " | " << (L.app.empty() ? "-" : L.app) << " | " << L.verdict << " | " << L.t0Source
           << " | " << d(L.t1a) << " | " << d(L.t1b) << " | " << d(L.t1c) << " | "
           << ((L.t1a >= 0 && L.t1c >= 0) ? d2(L.t1c - L.t1a) : std::string("-")) << " | " << L.confidence << " |\n";
    }
    md.close();

    printf("launch 记录: %s\n覆盖率报告 : %s\n", ToUtf8(outJsonl).c_str(), ToUtf8(outMd).c_str());
    return 0;
}
