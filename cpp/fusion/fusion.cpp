// AppObs 简化实现 —— 融合器（纯 C++）
//
// 输入：etw-proc 的 JSONL（进程事实） + agent 的 JSONL（窗口/前台事实）
// 输出：launch 记录（只到 t1c 首次可见） + 覆盖率报告
//
// 刻意接受的简化：不做 t1e（内容稳定）与 t1f（可交互）的正式判定，
// 只保留 GetGUIThreadInfo/SendMessageTimeout 的近似值，并在每条记录里标 degraded。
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
// 只处理我们自己的输出格式：一层对象、值是字符串/数字/布尔/null。
// 遇到嵌套（比如 RawEvent 的 payload 对象）整段跳过。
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

    std::string str(std::string_view key) const {
        const std::string* v = get(key);
        return v ? *v : std::string();
    }

    int64_t num(std::string_view key) const {
        const std::string* v = get(key);
        return v ? _strtoi64(v->c_str(), nullptr, 10) : 0;
    }

    bool boolean(std::string_view key) const {
        const std::string* v = get(key);
        return v && *v == "true";
    }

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
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'u': {
                        if (i + 4 <= line.size()) {
                            const std::string hex(line.substr(i, 4));
                            const unsigned cp = static_cast<unsigned>(strtoul(hex.c_str(), nullptr, 16));
                            i += 4;
                            // 本项目只输出 UTF-8 原字符，极少走到这里；做最简处理
                            if (cp < 0x80) out += static_cast<char>(cp);
                        }
                        break;
                    }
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
    std::string exe, imagePath, packageFullName;
    std::string handleProbe;
};

struct WindowEvent {
    int64_t qpc = 0;
    std::string kind, hwnd, cls, titleMasked;
    uint32_t pid = 0;
    bool visible = false, cloaked = false, topLevel = false, queueBusy = false;
    int64_t guiFlags = 0;
    double respondMs = -1.0;
};

struct Constraints {
    int64_t freq = 10'000'000;
    int64_t t0LookbackMs = 1500;
    int64_t launchWindowMs = 5000;
    int64_t dedupeMs = 300;
};

const std::set<std::string>& InfraExes() {
    static const std::set<std::string> s = {
        "svchost.exe", "conhost.exe", "csrss.exe", "wininit.exe", "winlogon.exe", "smss.exe",
        "services.exe", "lsass.exe", "dwm.exe", "fontdrvhost.exe", "RuntimeBroker.exe",
        "SearchProtocolHost.exe", "SearchFilterHost.exe", "sihost.exe", "taskhostw.exe", "ctfmon.exe",
        "WmiPrvSE.exe", "dllhost.exe", "audiodg.exe", "spoolsv.exe", "SearchIndexer.exe",
        "backgroundTaskHost.exe", "ShellExperienceHost.exe", "StartMenuExperienceHost.exe",
        "TextInputHost.exe", "ApplicationFrameHost.exe", "SystemSettings.exe", "LockApp.exe",
        "MoUsoCoreWorker.exe", "SecurityHealthSystray.exe", "msedgeupdate.exe", "MicrosoftEdgeUpdate.exe",
        "etw-proc.exe", "win-evt.exe", "probe-report.exe", "ident.exe", "agent.exe",
    };
    return s;
}

bool IsInfra(const std::string& exe) {
    if (exe.empty()) return true;
    std::string lower = exe;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(tolower(ch)); });
    for (const auto& e : InfraExes()) {
        std::string le = e;
        std::transform(le.begin(), le.end(), le.begin(), [](unsigned char ch) { return static_cast<char>(tolower(ch)); });
        if (le == lower) return true;
    }
    return false;
}

int64_t MsToTicks(int64_t ms, int64_t freq) { return ms * freq / 1000; }

int64_t g_qpcFreq = 10'000'000;

double TicksToMs(int64_t ticks) { return static_cast<double>(ticks) * 1000.0 / static_cast<double>(g_qpcFreq); }

std::string P(const std::string& s) { return s.empty() ? "-" : s; }

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = (p / 100.0) * (v.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(lo + 1, v.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring etwPath = L"out\\etw-proc.jsonl";
    std::wstring agentPath = L"out\\agent-cpp.jsonl";
    std::wstring outJsonl = L"out\\launches-cpp.jsonl";
    std::wstring outMd = L"out\\coverage-cpp.md";

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--etw") { if (++i < argc) etwPath = argv[i]; }
        else if (a == L"--agent") { if (++i < argc) agentPath = argv[i]; }
        else if (a == L"-o") { if (++i < argc) outJsonl = argv[i]; }
        else if (a == L"--md") { if (++i < argc) outMd = argv[i]; }
        else if (a == L"-h" || a == L"--help") {
            wprintf(L"fusion (C++ 简化实现)\n\n  --etw <路径>    etw-proc.jsonl\n  --agent <路径>  agent-cpp.jsonl\n  -o <路径>       launch 记录输出\n  --md <路径>     覆盖率报告输出\n");
            return 0;
        }
    }

    // ---- 读进程事实 ----
    std::vector<ProcStart> starts;
    {
        std::ifstream in(etwPath);
        if (!in) { fwprintf(stderr, L"读不到 %s\n", etwPath.c_str()); return 1; }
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

    // ---- 读窗口事实 ----
    std::vector<WindowEvent> events;
    {
        std::ifstream in(agentPath);
        if (!in) { fwprintf(stderr, L"读不到 %s\n", agentPath.c_str()); return 1; }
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
            e.visible = j.boolean("visible");
            e.cloaked = j.boolean("cloaked");
            e.topLevel = j.boolean("topLevel");
            e.queueBusy = j.boolean("queueBusy");
            e.guiFlags = j.num("guiFlags");
            const std::string* r = j.get("respondMs");
            e.respondMs = r ? atof(r->c_str()) : -1.0;
            events.push_back(std::move(e));
        }
        std::sort(events.begin(), events.end(), [](const WindowEvent& a, const WindowEvent& b) { return a.qpc < b.qpc; });
    }

    { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); g_qpcFreq = f.QuadPart; }
    Constraints c;

    // ---- T0：前台切换 + Shell 激活，同 hwnd 去重 ----
    struct Action { int64_t qpc; std::string hwnd, cls; uint32_t pid; };
    std::vector<Action> actions;
    for (const auto& e : events) {
        if (e.kind != "Foreground" && e.kind != "ShellWindowActivated" && e.kind != "ShellRudeAppActivated") continue;
        if (!actions.empty()) {
            const auto& last = actions.back();
            if (last.hwnd == e.hwnd && (e.qpc - last.qpc) < MsToTicks(c.dedupeMs, c.freq)) continue;
        }
        actions.push_back({e.qpc, e.hwnd, e.cls, e.pid});
    }

    const int64_t lookback = MsToTicks(c.t0LookbackMs, c.freq);
    const int64_t window = MsToTicks(c.launchWindowMs, c.freq);

    struct Launch {
        int64_t t0 = 0, t1a = -1, t1b = -1, t1c = -1;
        uint32_t pid = 0;
        std::string verdict, exe, display, hwnd, cls, launchKind;
        double confidence = 0.0;
        bool queueBusy = false;
        double respondMs = -1.0;
    };
    std::vector<Launch> launches;

    for (const auto& a : actions) {
        Launch L;
        L.t0 = a.qpc;
        L.pid = a.pid;
        L.hwnd = a.hwnd;
        L.cls = a.cls;
        L.confidence = 0.35;  // 有 T0 就拿这 0.35

        const ProcStart* samePid = nullptr;
        const ProcStart* anyApp = nullptr;
        for (const auto& s : starts) {
            if (s.qpc < a.qpc - lookback || s.qpc > a.qpc + window) continue;
            if (!samePid && s.pid == a.pid) samePid = &s;
            if (!anyApp && !IsInfra(s.exe)) anyApp = &s;
        }

        double attr = 0.0;
        if (samePid) {
            L.verdict = "A";
            L.t1a = samePid->qpc;
            L.exe = samePid->exe;
            L.launchKind = "newInstance";
            attr = 1.0;
        } else if (anyApp) {
            L.verdict = "B";
            L.exe = anyApp->exe;
            L.launchKind = "newInstance";
            attr = 0.6;
        } else {
            L.verdict = "C";
            L.launchKind = "reused";
            attr = 0.4;
        }
        L.confidence += 0.25 * attr;

        // 身份完整度（服务侧已用句柄取到路径/包身份）
        double identity = 0.0;
        if (samePid) {
            if (!samePid->imagePath.empty() && !samePid->exe.empty()) identity = 1.0;
            if (!samePid->packageFullName.empty()) identity = 1.0;
        } else if (!L.exe.empty()) {
            identity = 0.6;
        }
        L.confidence += 0.2 * identity;

        // 稳定判据：本简化版明确不提供（UIA 已砍）→ 这 0.2 拿不到
        L.confidence += 0.0;

        // T1b/T1c：只看窗口侧，按 pid 归并
        for (const auto& e : events) {
            if (e.pid != L.pid) continue;
            if (e.qpc < a.qpc - lookback || e.qpc > a.qpc + window) continue;
            if (L.t1b < 0 && (e.kind == "ObjCreate" || e.kind == "ShellWindowCreated") && e.topLevel) L.t1b = e.qpc;
            if (L.t1c < 0 && e.visible && !e.cloaked && e.topLevel &&
                (e.kind == "ObjShow" || e.kind == "Foreground" || e.kind == "ShellWindowActivated")) {
                L.t1c = e.qpc;
                L.queueBusy = e.queueBusy;
                L.respondMs = e.respondMs;
            }
        }

        L.display = L.exe;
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
        line += ",\"launchKind\":\"" + L.launchKind + "\"";
        line += ",\"app\":\"" + JsonEscape(L.display) + "\"";
        line += ",\"t0\":" + std::to_string(L.t0);
        line += ",\"t1a\":" + (L.t1a >= 0 ? std::to_string(L.t1a) : "null");
        line += ",\"t1b\":" + (L.t1b >= 0 ? std::to_string(L.t1b) : "null");
        line += ",\"t1c\":" + (L.t1c >= 0 ? std::to_string(L.t1c) : "null");
        char dur[64];
        _snprintf_s(dur, sizeof(dur), _TRUNCATE, "\"durVisibleMs\":%.1f", L.t1c >= 0 ? TicksToMs(L.t1c - L.t0) : -1.0);
        line += "," + std::string(dur);
        char conf[64];
        _snprintf_s(conf, sizeof(conf), _TRUNCATE, "\"confidence\":%.2f", L.confidence);
        line += "," + std::string(conf);
        line += ",\"queueBusy\":";
        line += L.queueBusy ? "true" : "false";
        char resp[64];
        _snprintf_s(resp, sizeof(resp), _TRUNCATE, "\"respondMs\":%.1f", L.respondMs);
        line += "," + std::string(resp);
        line += ",\"missing\":[\"t1e\",\"t1f\"],\"degraded\":[\"uia:disabled\",\"t1e:unobserved\",\"t1f:heuristic\"]";
        line += "}";
        out.write(line);
    }
    out.close();

    // ---- 报告 ----
    // t1c−t0 会受 T0 定义影响（前台事件可能晚于窗口出现，因此可能为负）；
    // t1c−t1a（进程创建 → 首次可见）才是与 T0 无关、可跨样本比较的启动耗时。
    std::vector<double> durFromT0, durFromProc;
    for (const auto& L : launches) {
        if (L.t1c >= 0) durFromT0.push_back(TicksToMs(L.t1c - L.t0));
        if (L.t1c >= 0 && L.t1a >= 0) durFromProc.push_back(TicksToMs(L.t1c - L.t1a));
    }

    size_t a = 0, b = 0, cc = 0;
    for (const auto& L : launches) { if (L.verdict == "A") ++a; else if (L.verdict == "B") ++b; else ++cc; }
    double confSum = 0.0;
    for (const auto& L : launches) confSum += L.confidence;

    std::ofstream md(outMd);
    const Clock reportClock;
    md << "# 阶段 0 · 简化实现（C++ / 无 UIA）实测\n\n";
    md << "> 生成时间：" << reportClock.toIso(reportClock.now()) << "\n\n";
    md << "## 1. 覆盖结论\n\n";
    md << "| 指标 | 值 |\n|---|---|\n";
    md << "| 用户动作（T0 去重） | " << launches.size() << " |\n";
    md << "| A 级（ETW+agent 同 PID） | " << a << " |\n";
    md << "| B 级（窗口 pid 不同） | " << b << " |\n";
    md << "| C 级（复用，无进程事件） | " << cc << " |\n";
    md << "| 进程创建总数 | " << starts.size() << " |\n";
    md << "| t1c-t0 P50 / P95 (受 T0 定义影响，可能为负) | " << Percentile(durFromT0, 50) << " ms / " << Percentile(durFromT0, 95) << " ms |\n";
    md << "| **t1c-t1a P50 / P95** (进程创建到首次可见) | **" << Percentile(durFromProc, 50) << " ms / " << Percentile(durFromProc, 95) << " ms** |\n";
    md << "| 平均 confidence | " << (launches.empty() ? 0.0 : confSum / launches.size()) << " |\n";
    md << "| 明确 degraded | `uia:disabled` `t1e:unobserved` `t1f:heuristic` |\n\n";

    md << "## 2. 时间线（t0 → t1a → t1b → t1c）\n\n";
    md << "| # | 应用 | 结论 | t1a−t0 | t1b−t0 | t1c−t0 | t1c−t1a | 队列忙 | 响应 | confidence |\n";
    md << "|---|---|---|---|---|---|---|---|---|---|\n";
    idx = 0;
    for (const auto& L : launches) {
        ++idx;
        auto delta = [&](int64_t t) {
            if (t < 0) return std::string("-");
            char buf[32];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.0f", TicksToMs(t - L.t0));
            return std::string(buf);
        };
        auto delta2 = [&](int64_t ticks) {
            char buf[32];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.0f", TicksToMs(ticks));
            return std::string(buf);
        };
        md << "| " << idx << " | " << P(L.display) << " | " << L.verdict << " | " << delta(L.t1a) << " | "
           << delta(L.t1b) << " | " << delta(L.t1c) << " | " << (L.t1a >= 0 && L.t1c >= 0 ? delta2(L.t1c - L.t1a) : std::string("-")) << " | " << (L.queueBusy ? "是" : "否") << " | "
           << (L.respondMs >= 0 ? std::to_string(static_cast<int>(L.respondMs)) + "ms" : "-") << " | "
           << L.confidence << " |\n";
    }
    md.close();

    printf("launch 记录: %s\n覆盖率报告 : %s\n", ToUtf8(outJsonl).c_str(), ToUtf8(outMd).c_str());
    return 0;
}
