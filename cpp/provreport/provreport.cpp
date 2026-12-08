// AppObs 阶段 0 探针 3/3 的纯 C++ 版：把 etwproc 与 winevt 的 JSONL 按 QPC 时间轴合并，
// 生成「信号覆盖率表」—— 阶段 0 的唯一交付物，用来决定后续设计是否需要改。
//
// 与 C# 的 src/probe-report 一一对应，输出结构与章节完全一致，方便两版直接 diff。
// 刻意不引第三方 JSON 库：只需要「读一行扁平 JSON + 摊平计数器对象」。
#include "common.h"

#include <windows.h>
#include <winver.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <map>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")

using namespace appobs;

namespace {

// ---------------------------------------------------------------- 极小 JSON 读取
// 只要能表示「对象 / 数组 / 标量」就够，不追求通用性。
struct JValue;
using JObject = std::vector<std::pair<std::string, JValue>>;

struct JValue {
    enum class Type { Null, Bool, Num, Str, Arr, Obj };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string text;  // Str 的字符串值 / Num 的原始字面量（保真，避免浮点重排）
    std::vector<JValue> arr;
    JObject obj;

    bool isObj() const { return type == Type::Obj; }
    bool isArr() const { return type == Type::Arr; }
};

const JValue* Member(const JValue& v, const char* key) {
    if (v.type != JValue::Type::Obj) return nullptr;
    for (const auto& kv : v.obj) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

std::string MemberStr(const JValue& v, const char* key) {
    const JValue* m = Member(v, key);
    if (m == nullptr) return {};
    if (m->type == JValue::Type::Str) return m->text;
    if (m->type == JValue::Type::Num) return m->text;
    return {};
}

int64_t MemberInt(const JValue& v, const char* key) {
    const JValue* m = Member(v, key);
    if (m == nullptr || m->type != JValue::Type::Num) return 0;
    return _strtoi64(m->text.c_str(), nullptr, 10);
}

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool parse(JValue& out) {
        skip();
        if (!value(out)) return false;
        skip();
        return true;
    }

private:
    void skip() {
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++i_;
            else break;
        }
    }

    bool value(JValue& out) {
        skip();
        if (i_ >= s_.size()) return false;
        const char c = s_[i_];
        if (c == '{') return object(out);
        if (c == '[') return array(out);
        if (c == '"') {
            out.type = JValue::Type::Str;
            return string(out.text);
        }
        if (c == 't' || c == 'f') {
            if (s_.compare(i_, 4, "true") == 0) { out.type = JValue::Type::Bool; out.boolean = true; i_ += 4; return true; }
            if (s_.compare(i_, 5, "false") == 0) { out.type = JValue::Type::Bool; out.boolean = false; i_ += 5; return true; }
            return false;
        }
        if (c == 'n') {
            if (s_.compare(i_, 4, "null") == 0) { out.type = JValue::Type::Null; i_ += 4; return true; }
            return false;
        }
        return number(out);
    }

    bool object(JValue& out) {
        out.type = JValue::Type::Obj;
        ++i_;  // '{'
        skip();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        for (;;) {
            skip();
            std::string key;
            if (!string(key)) return false;
            skip();
            if (i_ >= s_.size() || s_[i_] != ':') return false;
            ++i_;
            JValue v;
            if (!value(v)) return false;
            out.obj.emplace_back(std::move(key), std::move(v));
            skip();
            if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            return false;
        }
    }

    bool array(JValue& out) {
        out.type = JValue::Type::Arr;
        ++i_;  // '['
        skip();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        for (;;) {
            JValue v;
            if (!value(v)) return false;
            out.arr.push_back(std::move(v));
            skip();
            if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            return false;
        }
    }

    bool string(std::string& out) {
        skip();
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        out.clear();
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '\\' && i_ < s_.size()) {
                const char e = s_[i_++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        // 只需要 BMP：按 UTF-8 自己编
                        if (i_ + 4 > s_.size()) return false;
                        unsigned cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s_[i_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                            else return false;
                        }
                        if (cp < 0x80) {
                            out += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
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

    bool number(JValue& out) {
        const size_t start = i_;
        if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) ++i_;
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '-' || c == '+') ++i_;
            else break;
        }
        if (i_ == start) return false;
        out.type = JValue::Type::Num;
        out.text = std::string(s_.substr(start, i_ - start));
        out.number = atof(out.text.c_str());
        return true;
    }

    std::string_view s_;
    size_t i_ = 0;
};

// ---------------------------------------------------------------- 记录
struct Evt {
    std::string src, kind, exe, imagePath, hwnd, titleMasked, cls, via, handleProbe, packageFullName, ts;
    int64_t qpc = 0;
    int pid = 0, ppid = 0;
    int64_t psn = 0;
    int eventId = 0;
    std::vector<std::string> payloadNames;
};

std::vector<Evt> Load(const std::wstring& path, bool& ok) {
    std::vector<Evt> list;
    ok = false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || f == nullptr) return list;
    ok = true;

    std::string buf;
    char chunk[64 * 1024];
    size_t got = 0;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        buf.append(chunk, got);
        size_t pos = 0;
        while (true) {
            const size_t nl = buf.find('\n', pos);
            if (nl == std::string::npos) break;
            std::string line = buf.substr(pos, nl - pos);
            pos = nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;

            JValue v;
            JsonParser p(line);
            if (!p.parse(v) || !v.isObj()) continue;
            Evt e;
            e.src = MemberStr(v, "src");
            e.kind = MemberStr(v, "kind");
            e.qpc = MemberInt(v, "qpc");
            e.pid = static_cast<int>(MemberInt(v, "pid"));
            e.ppid = static_cast<int>(MemberInt(v, "ppid"));
            e.psn = MemberInt(v, "psn");
            e.exe = MemberStr(v, "exe");
            e.imagePath = MemberStr(v, "imagePath");
            e.hwnd = MemberStr(v, "hwnd");
            e.titleMasked = MemberStr(v, "titleMasked");
            e.cls = MemberStr(v, "class");
            e.via = MemberStr(v, "via");
            e.handleProbe = MemberStr(v, "handleProbe");
            e.packageFullName = MemberStr(v, "packageFullName");
            e.ts = MemberStr(v, "ts");
            e.eventId = static_cast<int>(MemberInt(v, "eventId"));
            if (const JValue* pn = Member(v, "payloadNames"); pn != nullptr && pn->isArr()) {
                for (const auto& x : pn->arr) e.payloadNames.push_back(x.text);
            }
            list.push_back(std::move(e));
        }
        buf.erase(0, pos);
    }
    // 尾行没有换行
    if (!buf.empty()) {
        JValue v;
        JsonParser p(buf);
        if (p.parse(v) && v.isObj()) {
            Evt e;
            e.src = MemberStr(v, "src");
            e.kind = MemberStr(v, "kind");
            e.qpc = MemberInt(v, "qpc");
            e.pid = static_cast<int>(MemberInt(v, "pid"));
            e.exe = MemberStr(v, "exe");
            e.imagePath = MemberStr(v, "imagePath");
            e.ts = MemberStr(v, "ts");
            list.push_back(std::move(e));
        }
    }
    fclose(f);
    return list;
}

// ---------------------------------------------------------------- 计数器摊平
void Flatten(const JValue& v, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& into) {
    switch (v.type) {
        case JValue::Type::Obj:
            for (const auto& kv : v.obj)
                Flatten(kv.second, prefix.empty() ? kv.first : prefix + "." + kv.first, into);
            break;
        case JValue::Type::Arr: {
            char b[48]{};
            _snprintf_s(b, sizeof(b), _TRUNCATE, "[%zu 项]", v.arr.size());
            into.emplace_back(prefix, b);
            break;
        }
        case JValue::Type::Bool:
            into.emplace_back(prefix, v.boolean ? "True" : "False");
            break;
        case JValue::Type::Num:
        case JValue::Type::Str:
            into.emplace_back(prefix, v.text);
            break;
        default:
            into.emplace_back(prefix, "");
            break;
    }
}

std::vector<std::pair<std::string, std::string>> ReadCounters(const std::wstring& path) {
    std::vector<std::pair<std::string, std::string>> out;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || f == nullptr) return out;
    std::string text;
    char chunk[32 * 1024];
    size_t got = 0;
    while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, got);
    fclose(f);
    JValue v;
    JsonParser p(text);
    if (p.parse(v) && v.isObj()) Flatten(v, "", out);
    return out;
}

// ---------------------------------------------------------------- 应用名
std::wstring FileDisplayName(const std::wstring& path) {
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (size == 0) return {};
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return {};

    struct LangCp {
        WORD lang;
        WORD cp;
    };
    LangCp* trans = nullptr;
    UINT transLen = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                        reinterpret_cast<LPVOID*>(&trans), &transLen) ||
        transLen < sizeof(LangCp) || trans == nullptr) {
        return {};
    }

    for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
        wchar_t sub[128]{};
        _snwprintf_s(sub, sizeof(sub) / sizeof(sub[0]), _TRUNCATE,
                     L"\\StringFileInfo\\%04x%04x\\%s", trans[0].lang, trans[0].cp, field);
        wchar_t* value = nullptr;
        UINT valueLen = 0;
        if (VerQueryValueW(buf.data(), sub, reinterpret_cast<LPVOID*>(&value), &valueLen) &&
            value != nullptr && valueLen > 0) {
            std::wstring s(value, valueLen);
            while (!s.empty() && (s.back() == L'\0' || iswspace(s.back()))) s.pop_back();
            if (!s.empty()) return s;
        }
    }
    return {};
}

std::wstring FileNameOfW(const std::wstring& p) {
    const size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? p : p.substr(i + 1);
}

std::string DisplayName(const std::string& imagePath, const std::string& exe) {
    static std::map<std::string, std::string> cache;
    if (!imagePath.empty()) {
        auto it = cache.find(imagePath);
        if (it != cache.end()) return it->second;
    }
    const std::wstring exeW = ToWide(exe);
    std::wstring name = FileNameOfW(exeW);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name = name.substr(0, dot);

    if (!imagePath.empty()) {
        const std::wstring pathW = ToWide(imagePath);
        if (GetFileAttributesW(pathW.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const std::wstring display = FileDisplayName(pathW);
            if (!display.empty()) name = display;
        }
    }
    const std::string result = ToUtf8(name);
    if (!imagePath.empty()) cache[imagePath] = result;
    return result;
}

// ---------------------------------------------------------------- 其它小工具
const std::set<std::string>& InfraExes() {
    static const std::set<std::string> s = {
        "svchost.exe", "conhost.exe", "csrss.exe", "wininit.exe", "winlogon.exe", "smss.exe",
        "services.exe", "lsass.exe", "dwm.exe", "fontdrvhost.exe", "RuntimeBroker.exe", "SearchProtocolHost.exe",
        "SearchFilterHost.exe", "sihost.exe", "taskhostw.exe", "ctfmon.exe", "SecurityHealthSystray.exe",
        "WmiPrvSE.exe", "dllhost.exe", "audiodg.exe", "spoolsv.exe", "SearchIndexer.exe",
        "backgroundTaskHost.exe", "ShellExperienceHost.exe", "StartMenuExperienceHost.exe", "TextInputHost.exe",
        "ApplicationFrameHost.exe", "MoUsoCoreWorker.exe", "SystemSettings.exe", "LockApp.exe",
        // 探针自身，避免把观察者算成被观察对象
        "etw-proc.exe", "win-evt.exe", "probe-report.exe", "ident.exe",
        "etwproc.exe", "winevt.exe", "probreport.exe", "agent.exe", "collector.exe", "fusion.exe",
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
    for (const auto& e : InfraExes()) {
        if (Lower(e) == lower) return true;
    }
    return false;
}

// ISO(UTC) -> 本地 HH:mm:ss.fff
std::string LocalHms(const std::string& iso) {
    if (iso.size() < 19) return "-";
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (sscanf_s(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return "-";
    int ms = 0;
    const size_t dot = iso.find('.');
    if (dot != std::string::npos && dot + 1 < iso.size()) {
        // C# 的 "O" 格式有 7 位小数，取前三位即毫秒
        for (size_t k = dot + 1; k < iso.size() && k < dot + 4; ++k) {
            if (iso[k] < '0' || iso[k] > '9') break;
            ms = ms * 10 + (iso[k] - '0');
        }
        while (ms >= 1000) ms /= 10;
    }
    SYSTEMTIME utc{};
    utc.wYear = static_cast<WORD>(y);
    utc.wMonth = static_cast<WORD>(mo);
    utc.wDay = static_cast<WORD>(d);
    utc.wHour = static_cast<WORD>(h);
    utc.wMinute = static_cast<WORD>(mi);
    utc.wSecond = static_cast<WORD>(se);
    utc.wMilliseconds = static_cast<WORD>(ms);
    SYSTEMTIME local{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return "-";
    char b[24]{};
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%02u:%02u:%02u.%03u",
                local.wHour, local.wMinute, local.wSecond, local.wMilliseconds);
    return b;
}

std::string NowLocalIso() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char b[40]{};
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%03u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return b;
}

// ---------------------------------------------------------------- 行
struct ActionPoint {
    int64_t qpc = 0;
    std::string ts, hwnd, titleMasked, cls, kind;
    int pid = 0;
};

struct Row {
    int64_t qpc = 0;
    std::string ts, hwnd, titleMasked, cls, verdict, appName, detail;
    int pid = 0;
    bool hasT1a = false;
    int t1aMs = 0;
};

constexpr int kT0WindowMs = 1500;
constexpr int kLaunchWindowMs = 5000;

void PrintUsage() {
    printf("probreport (C++ 版) —— 把 etwproc / winevt 的 JSONL 合成「信号覆盖率表」\n\n");
    printf("用法: probreport.exe [选项]\n\n");
    printf("      --etw <路径>        etwproc 的 JSONL（默认 out\\etw-proc.jsonl）\n");
    printf("      --win <路径>        winevt 的 JSONL（默认 out\\win-evt.jsonl）\n");
    printf("      --etw-counters <路径>  ETW 计数器（默认同名 .counters.json）\n");
    printf("      --win-counters <路径>  窗口侧计数器（默认同名 .counters.json）\n");
    printf("  -o, --out <路径>        报告输出（默认 out\\coverage.md）\n");
    printf("      --t0-window <ms>    T0 向前回看窗口（默认 1500ms）\n");
    printf("      --launch-window <ms> T0 向后启动窗口（默认 5000ms）\n");
    printf("      --freq <值>         QPC 频率（默认取本机 QueryPerformanceFrequency）\n");
    printf("  -h, --help              显示本帮助\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    std::wstring etwPath = L"out\\etw-proc.jsonl";
    std::wstring winPath = L"out\\win-evt.jsonl";
    std::wstring etwCountersPath;
    std::wstring winCountersPath;
    std::wstring outPath = L"out\\coverage.md";
    int t0WindowMs = kT0WindowMs;
    int launchWindowMs = kLaunchWindowMs;
    int64_t freq = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--etw") { if (++i < argc) etwPath = argv[i]; }
        else if (a == L"--win") { if (++i < argc) winPath = argv[i]; }
        else if (a == L"--etw-counters") { if (++i < argc) etwCountersPath = argv[i]; }
        else if (a == L"--win-counters") { if (++i < argc) winCountersPath = argv[i]; }
        else if (a == L"-o" || a == L"--out") { if (++i < argc) outPath = argv[i]; }
        else if (a == L"--t0-window") { if (++i < argc) t0WindowMs = _wtoi(argv[i]); }
        else if (a == L"--launch-window") { if (++i < argc) launchWindowMs = _wtoi(argv[i]); }
        else if (a == L"--freq") { if (++i < argc) freq = _wtoi64(argv[i]); }
        else if (a == L"-h" || a == L"--help" || a == L"/?") { PrintUsage(); return 0; }
        else { ErrLine(std::wstring(L"[probreport] 未知参数: ") + a); PrintUsage(); return 0; }
    }

    if (freq <= 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }

    bool etwOk = false, winOk = false;
    const std::vector<Evt> etwAll = Load(etwPath, etwOk);
    if (!etwOk) { ErrLine(L"[probreport] 找不到 " + etwPath); return 1; }
    const std::vector<Evt> winAll = Load(winPath, winOk);
    if (!winOk) { ErrLine(L"[probreport] 找不到 " + winPath); return 1; }

    std::vector<Evt> etw;
    for (const auto& r : etwAll) if (r.kind == "ProcessStart") etw.push_back(r);
    std::vector<Evt> win;
    for (const auto& r : winAll) if (r.kind != "RawEvent") win.push_back(r);

    const int64_t t0WindowTicks = static_cast<int64_t>(t0WindowMs / 1000.0 * static_cast<double>(freq));
    const int64_t launchWindowTicks = static_cast<int64_t>(launchWindowMs / 1000.0 * static_cast<double>(freq));
    const int64_t dedupeTicks = static_cast<int64_t>(0.3 * static_cast<double>(freq));

    auto ms = [&](int64_t ticks) {
        return static_cast<int>(std::llround(static_cast<double>(ticks) * 1000.0 / static_cast<double>(freq)));
    };

    // ---- 用户动作（T0 候选）：前台切换 + Shell 激活，同 hwnd 300ms 内去重 ----
    std::vector<ActionPoint> actions;
    for (const auto& r : win) {
        if (r.kind != "Foreground" && r.kind != "ShellWindowActivated" && r.kind != "ShellRudeAppActivated") continue;
        if (!actions.empty()) {
            const ActionPoint& last = actions.back();
            if (last.hwnd == r.hwnd && (r.qpc - last.qpc) < dedupeTicks) continue;
        }
        ActionPoint a;
        a.qpc = r.qpc;
        a.ts = r.ts;
        a.hwnd = r.hwnd;
        a.pid = r.pid;
        a.titleMasked = r.titleMasked;
        a.cls = r.cls;
        a.kind = r.kind;
        actions.push_back(std::move(a));
    }

    std::vector<Evt> starts = etw;
    std::sort(starts.begin(), starts.end(), [](const Evt& a, const Evt& b) { return a.qpc < b.qpc; });

    std::vector<size_t> appStarts;
    for (size_t i = 0; i < starts.size(); ++i) {
        if (!IsInfra(starts[i].exe)) appStarts.push_back(i);
    }

    // ---- 配对 ----
    std::vector<Row> rows;
    std::vector<bool> used(starts.size(), false);
    std::vector<int> fanOut;

    for (const auto& a : actions) {
        std::vector<size_t> window;
        int appInWindow = 0;
        for (size_t i = 0; i < starts.size(); ++i) {
            const int64_t q = starts[i].qpc;
            if (q < a.qpc - t0WindowTicks || q > a.qpc + launchWindowTicks) continue;
            window.push_back(i);
            if (!IsInfra(starts[i].exe)) ++appInWindow;
        }
        fanOut.push_back(appInWindow);

        size_t samePid = SIZE_MAX;
        size_t anyApp = SIZE_MAX;
        for (const size_t i : window) {
            if (samePid == SIZE_MAX && starts[i].pid == a.pid) samePid = i;
            if (anyApp == SIZE_MAX && !IsInfra(starts[i].exe)) anyApp = i;
        }

        Row row;
        row.qpc = a.qpc;
        row.ts = a.ts;
        row.hwnd = a.hwnd;
        row.pid = a.pid;
        row.titleMasked = a.titleMasked;
        row.cls = a.cls;

        if (samePid != SIZE_MAX) {
            const Evt& s = starts[samePid];
            row.verdict = "A：ETW+WinEvent 同 PID";
            row.hasT1a = true;
            row.t1aMs = ms(s.qpc - a.qpc);
            row.appName = DisplayName(s.imagePath, s.exe);
            used[samePid] = true;
            char b[256]{};
            _snprintf_s(b, sizeof(b), _TRUNCATE, "pid=%d psn=%lld ppid=%d via=%s",
                        s.pid, static_cast<long long>(s.psn), s.ppid, s.via.c_str());
            row.detail = b;
        } else if (anyApp != SIZE_MAX) {
            const Evt& s = starts[anyApp];
            row.verdict = "B：窗口命中/进程 PID 不同";
            // PID 不同说明中间隔了宿主/中转，强行相减会得到伪耗时，这里不报 T1a
            row.appName = DisplayName(s.imagePath, s.exe);
            used[anyApp] = true;
            char b[256]{};
            _snprintf_s(b, sizeof(b), _TRUNCATE, "窗口 pid=%d，进程 pid=%d（宿主/归并待定）", a.pid, s.pid);
            row.detail = b;
        } else {
            row.verdict = "C：仅 WinEvent，无进程事件";
            row.detail = "复用/热启动，或 ETW 漏报";
            for (size_t i = starts.size(); i-- > 0;) {
                if (starts[i].pid == a.pid) {
                    row.appName = DisplayName(starts[i].imagePath, starts[i].exe);
                    break;
                }
            }
        }
        rows.push_back(std::move(row));
    }

    std::vector<size_t> unmatchedStarts;
    for (const size_t i : appStarts) {
        if (!used[i]) unmatchedStarts.push_back(i);
    }

    // ---- 统计 ----
    std::map<std::string, int> byVerdict;
    for (const auto& r : rows) ++byVerdict[r.verdict];

    // 计数器文件默认跟随输入文件命名，避免读到上一轮的旧计数
    auto changeExt = [](const std::wstring& p) {
        const size_t dot = p.find_last_of(L'.');
        const size_t sep = p.find_last_of(L"\\/");
        if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) return p + L".counters.json";
        return p.substr(0, dot) + L".counters.json";
    };
    if (etwCountersPath.empty()) etwCountersPath = changeExt(etwPath);
    if (winCountersPath.empty()) winCountersPath = changeExt(winPath);

    const auto etwCounters = ReadCounters(etwCountersPath);
    const auto winCounters = ReadCounters(winCountersPath);

    std::string md;
    auto line = [&](const std::string& s) { md += s; md += "\n"; };

    line("# 阶段 0 · 信号覆盖率实测");
    line("");
    line("> 生成时间：" + NowLocalIso() + "　|　ETW 记录：`" + ToUtf8(etwPath) + "`　|　WinEvent 记录：`" +
         ToUtf8(winPath) + "`");
    line(">");
    line("> 生成工具：`probreport.exe`（纯 C++ 版，与 C# 版 `probe-report` 输出结构一致）");
    line("");
    line("## 1. 覆盖结论");
    line("");
    line("| 指标 | 值 | 说明 |");
    line("|---|---|---|");
    line("| 用户动作（T0 去重后） | " + std::to_string(actions.size()) + " | Foreground + Shell 激活，同 hwnd 300ms 去重 |");
    line("| A 级命中（ETW+WinEvent 同 PID） | " +
         std::to_string(byVerdict["A：ETW+WinEvent 同 PID"]) + " | 强证据，可直接判「用户发起」 |");
    line("| B 级命中（窗口有、PID 不同） | " +
         std::to_string(byVerdict["B：窗口命中/进程 PID 不同"]) + " | 宿主归并 / 子进程归因 |");
    line("| C 级（仅窗口，无进程事件） | " +
         std::to_string(byVerdict["C：仅 WinEvent，无进程事件"]) + " | 复用/热启动，或 ETW 漏报 |");
    line("| 进程创建总数 | " + std::to_string(starts.size()) + " | 含系统进程 |");
    line("| 应用级进程创建 | " + std::to_string(appStarts.size()) + " | 已剔除基础设施进程 |");
    line("| 未见窗口的进程创建 | " + std::to_string(unmatchedStarts.size()) + " | 系统拉起 / 后台任务 / 窗口事件未捕获 |");

    const int aCount = byVerdict["A：ETW+WinEvent 同 PID"];
    const double hitRate = actions.empty() ? 0.0 : std::round(1000.0 * aCount / static_cast<double>(actions.size())) / 10.0;
    char hb[32]{};
    _snprintf_s(hb, sizeof(hb), _TRUNCATE, "%.1f", hitRate);
    std::string hitText = hb;
    if (hitText.size() > 2 && hitText.compare(hitText.size() - 2, 2, ".0") == 0)
        hitText.erase(hitText.size() - 2);  // 与 C# 版 Math.Round(...).ToString() 的写法一致
    hitText += "%";
    line(std::string("| **A 级覆盖率** | **") + hitText + "** | A / 用户动作 |");

    int multi = 0, maxFan = 0;
    for (const int f : fanOut) {
        if (f > 1) ++multi;
        if (f > maxFan) maxFan = f;
    }
    line("| **多报动作数（时间窗内 >1 个应用进程）** | **" + std::to_string(multi) + " / " +
         std::to_string(actions.size()) + "** | 一次动作被记成多次打开的规模 |");
    line("| 单次动作最大进程扇出 | " + std::to_string(maxFan) + " | 多进程归并要处理的量级 |");
    line("");

    const Evt* rawStart = nullptr;
    for (const auto& r : etwAll) {
        if (r.kind == "RawEvent" && r.eventId == 1 && !r.payloadNames.empty()) {
            rawStart = &r;
            break;
        }
    }
    if (rawStart != nullptr) {
        line("## 1.5 ProcessStart 实际字段（本机实测）");
        line("");
        line("| 序 | 字段名 |");
        line("|---|---|");
        for (size_t i = 0; i < rawStart->payloadNames.size(); ++i) {
            line("| " + std::to_string(i) + " | `" + rawStart->payloadNames[i] + "` |");
        }
        line("");
        line("> 实测：本机 v4 的 ProcessStart **不含** `ImageFileName` / `PackageFullName` / `MandatoryLabel`。");
        line("> 镜像路径与包身份只能靠 `OpenProcess` + `QueryFullProcessImageNameW` + `GetPackageFullName` 补齐。");
        line("");
    }

    line("## 2. ETW 侧计数器");
    line("| 计数器 | 值 |");
    line("|---|---|");
    for (const auto& kv : etwCounters) line("| `" + kv.first + "` | " + kv.second + " |");

    if (!winCounters.empty()) {
        line("");
        line("## 3. 窗口侧计数器");
        line("");
        line("| 计数器 | 值 |");
        line("|---|---|");
        for (const auto& kv : winCounters) {
            if (kv.first.rfind("counts.", 0) == 0) continue;
            if (kv.first == "tool") continue;
            line("| `" + kv.first + "` | " + kv.second + " |");
        }
        for (const auto& kv : winCounters) {
            if (kv.first.rfind("counts.", 0) != 0) continue;
            line("| " + kv.first.substr(7) + " | " + kv.second + " |");
        }
    }

    line("");
    line("## 4. 时间线（前 60 个动作）");
    line("");
    line("| # | T0 (本地) | 窗口类 | 窗口 pid | 应用 | 结论 | T1a−T0 (ms) |");
    line("|---|---|---|---|---|---|---|");
    {
        std::vector<const Row*> sorted;
        for (const auto& r : rows) sorted.push_back(&r);
        std::sort(sorted.begin(), sorted.end(), [](const Row* a, const Row* b) { return a->qpc < b->qpc; });
        int n = 0;
        for (const Row* r : sorted) {
            if (n >= 60) break;
            ++n;
            line("| " + std::to_string(n) + " | " + LocalHms(r->ts) + " | " + r->cls + " | " + std::to_string(r->pid) +
                 " | " + (r->appName.empty() ? "-" : r->appName) + " | " + r->verdict + " | " +
                 (r->hasT1a ? std::to_string(r->t1aMs) : "-") + " |");
        }
    }

    line("");
    line("## 5. 未见窗口的进程创建（前 40，按时间）");
    line("");
    line("| 时间 | pid | ppid | 应用 |");
    line("|---|---|---|---|");
    {
        std::vector<const Evt*> sorted;
        for (const size_t i : unmatchedStarts) sorted.push_back(&starts[i]);
        std::sort(sorted.begin(), sorted.end(), [](const Evt* a, const Evt* b) { return a->qpc < b->qpc; });
        int n = 0;
        for (const Evt* s : sorted) {
            if (n >= 40) break;
            ++n;
            line("| " + LocalHms(s->ts) + " | " + std::to_string(s->pid) + " | " + std::to_string(s->ppid) + " | " +
                 s->exe + " |");
        }
    }

    line("");
    line("## 6. 进程创建的按应用分布（多进程归并的输入）");
    line("");
    line("| 应用 | 进程数 | exe |");
    line("|---|---|---|");
    {
        std::map<std::string, std::vector<size_t>> groups;  // key = 小写 exe
        std::vector<std::string> order;                     // 首次出现顺序，便于稳定输出
        for (const size_t i : appStarts) {
            const std::string key = Lower(starts[i].exe);
            if (groups.find(key) == groups.end()) order.push_back(key);
            groups[key].push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [&](const std::string& a, const std::string& b) {
            return groups[a].size() > groups[b].size();
        });
        int n = 0;
        for (const auto& key : order) {
            if (n >= 12) break;
            ++n;
            const auto& g = groups[key];
            line("| " + DisplayName(starts[g.front()].imagePath, starts[g.front()].exe) + " | " +
                 std::to_string(g.size()) + " | " + starts[g.front()].exe + " |");
        }
    }

    line("");
    line("## 7. 父进程归并（同一 ppid 的进程组 = 一次动作）");
    line("");
    line("| ppid | 子进程数 | 子进程 exe |");
    line("|---|---|---|");
    {
        std::map<int, std::vector<size_t>> groups;
        std::vector<int> order;
        for (const size_t i : appStarts) {
            const int key = starts[i].ppid;
            if (groups.find(key) == groups.end()) order.push_back(key);
            groups[key].push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return groups[a].size() > groups[b].size(); });
        int n = 0;
        for (const int key : order) {
            if (n >= 8) break;
            ++n;
            const auto& g = groups[key];
            std::vector<std::string> exes;
            for (const size_t i : g) {
                bool dup = false;
                for (const auto& e : exes) {
                    if (Lower(e) == Lower(starts[i].exe)) { dup = true; break; }
                }
                if (!dup) exes.push_back(starts[i].exe);
            }
            std::string joined;
            for (size_t k = 0; k < exes.size(); ++k) {
                if (k) joined += ", ";
                joined += exes[k];
            }
            line("| " + std::to_string(key) + " | " + std::to_string(g.size()) + " | " + joined + " |");
        }
    }

    WriteTextUtf8(outPath, md);
    fwrite(md.data(), 1, md.size(), stdout);
    printf("\n已写入: %s\n", ToUtf8(outPath).c_str());
    return 0;
}
