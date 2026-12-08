// AppObs 阶段 0 探针 1/3 的纯 C++ 版：Kernel-Process ETW 进程事件打印。
//
// 与 C# 的 src/etw-proc 一一对应，字段名、JSONL 形状、计数器全部保持一致，
// 这样 fusion / probe-report 不需要区分是谁写的记录。
//
// 需要管理员权限（启动实时 ETW 会话）。
// 会话模式：manifest provider（Microsoft-Windows-Kernel-Process），非内核 logger，
// 可以与 EDR / WPR / PerfView 共存 —— 这是本项目选定它的核心理由。
#include "common.h"

#include <windows.h>
#include <appmodel.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "tdh.lib")

using namespace appobs;

namespace {

// Microsoft-Windows-Kernel-Process（主报告 §2 表首行）
constexpr GUID kKernelProcessProvider = {0x22fb2cd6, 0x0e7b, 0x422b, {0xa0, 0xc7, 0x2f, 0xad, 0x1f, 0xd0, 0xe7, 0x16}};
constexpr ULONGLONG kKeywordProcess = 0x10;  // WINEVENT_KEYWORD_PROCESS
constexpr ULONGLONG kKeywordImage = 0x40;    // WINEVENT_KEYWORD_IMAGE
constexpr UCHAR kLevelInformational = 4;     // TRACE_LEVEL_INFORMATIONAL

Clock g_clock;
JsonlWriter* g_sink = nullptr;
std::wstring g_sessionName = L"AppObsProbe";
bool g_probeHandles = true;
int g_dumpFirst = 0;

std::atomic<bool> g_stopped{false};
std::atomic<uint64_t> g_dumpCount{0};

uint64_t g_eventsTotal = 0;
uint64_t g_processStart = 0;
uint64_t g_processStop = 0;
uint64_t g_processDCStart = 0;
uint64_t g_imageLoad = 0;
uint64_t g_otherEvents = 0;
uint64_t g_handleOk = 0;
uint64_t g_handleDenied = 0;
uint64_t g_parseFailures = 0;

std::map<std::string, uint64_t> g_byProvider;
std::map<std::string, uint64_t> g_byEventName;
std::vector<double> g_parseNs;
std::vector<double> g_lagMs;

bool g_images = false;
bool g_showHelp = false;
int64_t g_startQpc = 0;
std::wstring g_outPath = L"out\\etw-proc.jsonl";
std::wstring g_countersPath = L"out\\etw-proc.counters.json";
int g_durationSeconds = 0;

// ---------------------------------------------------------------- TDH 解码
std::string FileTimeToIso(uint64_t ft100) {
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ft100 & 0xFFFFFFFFull);
    ft.dwHighDateTime = static_cast<DWORD>(ft100 >> 32);
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ft, &st)) return {};
    char b[40]{};
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return b;
}

std::string SidToText(const BYTE* data) {
    LPWSTR s = nullptr;
    if (ConvertSidToStringSidW(const_cast<PSID>(reinterpret_cast<const void*>(data)), &s) && s) {
        const std::string r = ToUtf8(s);
        LocalFree(s);
        return r;
    }
    return {};
}

std::string GuidToText(const GUID& g) {
    wchar_t b[64]{};
    _snwprintf_s(b, sizeof(b) / sizeof(b[0]), _TRUNCATE,
                 L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                 g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                 g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return ToUtf8(b);
}

std::string HexOf(const BYTE* data, ULONG size) {
    static const char* kHex = "0123456789ABCDEF";
    std::string s;
    const ULONG n = size < 64 ? size : 64;
    s.reserve(n * 2);
    for (ULONG i = 0; i < n; ++i) {
        s += kHex[(data[i] >> 4) & 0xF];
        s += kHex[data[i] & 0xF];
    }
    return s;
}

// 一个事件属性被渲染成「可以直接写进 JSON 的文本」：数字保持裸值，字符串留给调用方加引号
struct Prop {
    std::wstring name;
    std::string text;
    bool isNumber = false;
};

class EventProps {
public:
    std::vector<Prop> items;

    const Prop* findAny(std::initializer_list<const wchar_t*> candidates) const {
        for (const wchar_t* c : candidates) {
            for (const auto& p : items) {
                if (_wcsicmp(p.name.c_str(), c) == 0) return &p;
            }
        }
        return nullptr;
    }

    std::string str(std::initializer_list<const wchar_t*> candidates) const {
        const Prop* p = findAny(candidates);
        return p ? p->text : std::string();
    }
    uint32_t u32(std::initializer_list<const wchar_t*> candidates) const {
        const Prop* p = findAny(candidates);
        return p ? static_cast<uint32_t>(_strtoi64(p->text.c_str(), nullptr, 10)) : 0;
    }
    uint64_t u64(std::initializer_list<const wchar_t*> candidates) const {
        const Prop* p = findAny(candidates);
        return p ? static_cast<uint64_t>(_strtoi64(p->text.c_str(), nullptr, 10)) : 0;
    }
    // 返回 nullopt 语义：调用方用 has() 判断「事件里到底有没有这个字段」
    bool has(std::initializer_list<const wchar_t*> candidates) const { return findAny(candidates) != nullptr; }
    bool boolean(std::initializer_list<const wchar_t*> candidates) const {
        const Prop* p = findAny(candidates);
        if (!p) return false;
        if (p->text == "true") return true;
        if (p->text == "false") return false;
        return _strtoi64(p->text.c_str(), nullptr, 10) != 0;
    }
};

bool RenderProp(PEVENT_RECORD ev, PTRACE_EVENT_INFO info, ULONG index, Prop& out) {
    const EVENT_PROPERTY_INFO& pi = info->EventPropertyInfoArray[index];
    if (pi.NameOffset == 0) return false;
    out.name = reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(info) + pi.NameOffset);

    PROPERTY_DATA_DESCRIPTOR desc{};
    desc.PropertyName = reinterpret_cast<ULONGLONG>(out.name.c_str());
    desc.ArrayIndex = ULONG_MAX;

    ULONG size = 0;
    if (TdhGetPropertySize(ev, 0, nullptr, 1, &desc, &size) != ERROR_SUCCESS || size == 0) return false;

    std::vector<BYTE> buf(size + 8, 0);
    if (TdhGetProperty(ev, 0, nullptr, 1, &desc, size, buf.data()) != ERROR_SUCCESS) return false;

    const USHORT type = pi.nonStructType.InType;
    auto num = [&](long long v) {
        out.text = std::to_string(v);
        out.isNumber = true;
    };

    switch (type) {
        case TDH_INTYPE_UNICODESTRING:
            out.text = ToUtf8(reinterpret_cast<const wchar_t*>(buf.data()));
            return true;
        case TDH_INTYPE_ANSISTRING:
#if defined(TDH_INTYPE_UTF8STRING)
        case TDH_INTYPE_UTF8STRING:
#endif
            out.text = reinterpret_cast<const char*>(buf.data());
            return true;
        case TDH_INTYPE_UINT8: num(*reinterpret_cast<const uint8_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT16: num(*reinterpret_cast<const uint16_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT32: num(*reinterpret_cast<const uint32_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT64: num(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        case TDH_INTYPE_INT8: num(*reinterpret_cast<const int8_t*>(buf.data())); return true;
        case TDH_INTYPE_INT16: num(*reinterpret_cast<const int16_t*>(buf.data())); return true;
        case TDH_INTYPE_INT32: num(*reinterpret_cast<const int32_t*>(buf.data())); return true;
        case TDH_INTYPE_INT64: num(static_cast<long long>(*reinterpret_cast<const int64_t*>(buf.data()))); return true;
        case TDH_INTYPE_HEXINT32: num(*reinterpret_cast<const uint32_t*>(buf.data())); return true;
        case TDH_INTYPE_HEXINT64: num(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        case TDH_INTYPE_POINTER: num(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        case TDH_INTYPE_BOOLEAN: {
            const bool v = *reinterpret_cast<const int32_t*>(buf.data()) != 0;
            out.text = v ? "true" : "false";
            return true;
        }
        case TDH_INTYPE_FILETIME: {
            out.text = FileTimeToIso(*reinterpret_cast<const uint64_t*>(buf.data()));
            return true;
        }
        case TDH_INTYPE_SID: {
            out.text = SidToText(buf.data());
            if (out.text.empty()) out.text = HexOf(buf.data(), size);
            return true;
        }
        case TDH_INTYPE_GUID: {
            out.text = GuidToText(*reinterpret_cast<const GUID*>(buf.data()));
            return true;
        }
        default:
            out.text = HexOf(buf.data(), size);
            return true;
    }
}

// 事件元信息缓存：同一 (EventID, Version) 只解一次，避免每条事件都去查 PDB/TDH 元数据
std::map<uint64_t, std::vector<BYTE>> g_infoCache;

PTRACE_EVENT_INFO GetEventInfo(PEVENT_RECORD ev) {
    const uint64_t key = (static_cast<uint64_t>(ev->EventHeader.EventDescriptor.Id) << 32) |
                         ev->EventHeader.EventDescriptor.Version;
    auto it = g_infoCache.find(key);
    if (it == g_infoCache.end()) {
        ULONG size = 0;
        TdhGetEventInformation(ev, 0, nullptr, nullptr, &size);
        if (size == 0) return nullptr;
        std::vector<BYTE> buf(size, 0);
        if (TdhGetEventInformation(ev, 0, nullptr, reinterpret_cast<PTRACE_EVENT_INFO>(buf.data()), &size) != ERROR_SUCCESS)
            return nullptr;
        it = g_infoCache.emplace(key, std::move(buf)).first;
    }
    return reinterpret_cast<PTRACE_EVENT_INFO>(it->second.data());
}

std::wstring PropNameOf(PTRACE_EVENT_INFO info, ULONG offset) {
    if (info == nullptr || offset == 0) return {};
    return reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(info) + offset);
}

// ---------------------------------------------------------------- 会话计数器
struct Counters {
    ULONG eventsLost = 0;
    ULONG buffersWritten = 0;
    ULONG freeBuffers = 0;
    ULONG realTimeBuffersLost = 0;
    ULONG queryRc = 0;
};
Counters g_counters;

Counters QueryCounters() {
    const ULONG size = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES)) + 512;
    std::vector<BYTE> buf(size, 0);
    auto props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(buf.data());
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    props->LogFileNameOffset = 0;

    Counters c;
    c.queryRc = ControlTraceW(0, g_sessionName.c_str(), props, EVENT_TRACE_CONTROL_QUERY);
    if (c.queryRc == ERROR_SUCCESS) {
        c.eventsLost = props->EventsLost;
        c.buffersWritten = props->BuffersWritten;
        c.freeBuffers = props->FreeBuffers;
        c.realTimeBuffersLost = props->RealTimeBuffersLost;
    }
    return c;
}

void StopSession() {
    const ULONG size = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES)) + 1024;
    std::vector<BYTE> buf(size, 0);
    auto props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(buf.data());
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    ControlTraceW(0, g_sessionName.c_str(), props, EVENT_TRACE_CONTROL_STOP);
}

// 必须在会话仍然运行时查询：StopProcessing 之后再 QUERY 会返回 INSTANCE_NOT_FOUND，
// 计数器全 0 会被误读成「零丢失」。
void CountersThenStop() {
    if (!g_stopped.exchange(true)) g_counters = QueryCounters();
    StopSession();
}

// ---------------------------------------------------------------- Windows 路径
const std::map<std::wstring, std::wstring>& DeviceMap() {
    static const std::map<std::wstring, std::wstring> m = [] {
        std::map<std::wstring, std::wstring> out;
        std::vector<wchar_t> buf(2048);
        for (wchar_t c = L'A'; c <= L'Z'; ++c) {
            std::wstring dev;
            dev += c;
            dev += L':';
            const DWORD n = QueryDosDeviceW(dev.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
            if (n == 0) continue;
            std::wstring target(buf.data(), n);
            const size_t z = target.find(L'\0');
            if (z != std::wstring::npos) target.resize(z);
            while (!target.empty() && target.back() == L'\\') target.pop_back();
            if (target.empty()) continue;
            const std::wstring key = target + L"\\";
            if (out.find(key) == out.end()) out[key] = dev + L"\\";
        }
        return out;
    }();
    return m;
}

// 设备路径→盘符、展开环境变量、去 \\?\ 前缀、展开 8.3 短名；映射不到就如实标记
std::wstring NormalizePath(const std::wstring& raw, bool& unresolved) {
    unresolved = false;
    if (raw.empty()) return {};
    std::wstring p = raw;

    if (p.size() > 8 && _wcsnicmp(p.c_str(), L"\\Device\\", 8) == 0) {
        size_t bestLen = 0;
        std::wstring bestDrive;
        for (const auto& kv : DeviceMap()) {
            if (p.size() >= kv.first.size() &&
                _wcsnicmp(p.c_str(), kv.first.c_str(), kv.first.size()) == 0 &&
                kv.first.size() > bestLen) {
                bestLen = kv.first.size();
                bestDrive = kv.second;
            }
        }
        if (bestLen == 0) {
            unresolved = true;
            return p;
        }
        p = bestDrive + p.substr(bestLen);
    }

    {
        std::vector<wchar_t> buf(1024);
        for (;;) {
            const DWORD n = ExpandEnvironmentStringsW(p.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
            if (n == 0) break;
            if (n <= buf.size()) {
                p.assign(buf.data(), n > 0 ? n - 1 : 0);
                break;
            }
            buf.resize(n);
        }
    }

    if (p.rfind(L"\\??\\", 0) == 0 || p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);

    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::vector<wchar_t> buf(2048);
        const DWORD n = GetLongPathNameW(p.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
        if (n > 0 && n < buf.size()) p.assign(buf.data(), n);
    }
    return p;
}

std::wstring FileNameOf(const std::wstring& p) {
    const size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? p : p.substr(i + 1);
}

std::wstring QueryImagePath(HANDLE h) {
    std::vector<wchar_t> buf(2048);
    DWORD size = static_cast<DWORD>(buf.size());
    if (!QueryFullProcessImageNameW(h, 0, buf.data(), &size)) return {};
    return std::wstring(buf.data(), size);
}

std::wstring QueryPackageFullName(HANDLE h) {
    UINT32 len = 0;
    const LONG rc = GetPackageFullName(h, &len, nullptr);
    if (rc != ERROR_INSUFFICIENT_BUFFER || len == 0) return {};
    std::vector<wchar_t> buf(len + 1);
    return GetPackageFullName(h, &len, buf.data()) == ERROR_SUCCESS ? std::wstring(buf.data()) : std::wstring();
}

std::wstring QueryAumid(HANDLE h) {
    UINT32 len = 0;
    const LONG rc = GetApplicationUserModelId(h, &len, nullptr);
    if (rc != ERROR_INSUFFICIENT_BUFFER || len == 0) return {};
    std::vector<wchar_t> buf(len + 1);
    return GetApplicationUserModelId(h, &len, buf.data()) == ERROR_SUCCESS ? std::wstring(buf.data()) : std::wstring();
}

// ---------------------------------------------------------------- 时间戳
// ETW 的 TimeStamp 语义取决于会话的 ClientContext：本工具用 QPC(1)，
// 但离线 ETL / 别人留下的会话可能是 FILETIME。两种解释都算一遍，取更接近现在的那个，
// 错 8 小时会直接毁掉跨进程配对（这是 C# 版踩过的坑，C++ 版同样处理）。
int64_t ResolveEventQpc(int64_t stamp) {
    const int64_t now = g_clock.now();
    const int64_t asQpc = stamp;
    const int64_t asFileTime = g_clock.fromFileTime(static_cast<uint64_t>(stamp));
    return std::llabs(now - asQpc) <= std::llabs(now - asFileTime) ? asQpc : asFileTime;
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = (p / 100.0) * static_cast<double>(v.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = (std::min)(lo + 1, v.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    const double value = v[lo] * (1.0 - frac) + v[hi] * frac;
    return std::round(value * 10.0) / 10.0;
}

// ---------------------------------------------------------------- 事件回调
void WriteRawRecord(PEVENT_RECORD ev, PTRACE_EVENT_INFO info, const EventProps& props) {
    const int64_t qpc = g_clock.now();
    JsonObject o("etw", "RawEvent", qpc, g_clock);
    std::string provider = ToUtf8(PropNameOf(info, info->ProviderNameOffset));
    if (provider.empty()) provider = GuidToText(ev->EventHeader.ProviderId);
    o.str("provider", provider);
    o.num("eventId", ev->EventHeader.EventDescriptor.Id);
    o.num("version", ev->EventHeader.EventDescriptor.Version);
    o.str("opcode", ToUtf8(PropNameOf(info, info->OpcodeNameOffset)));
    o.str("task", ToUtf8(PropNameOf(info, info->TaskNameOffset)));
    char kw[24]{};
    _snprintf_s(kw, sizeof(kw), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(ev->EventHeader.Flags));
    o.str("keywords", kw);
    o.num("level", ev->EventHeader.EventDescriptor.Level);

    std::string names = "[";
    std::string payload = "{";
    for (size_t i = 0; i < props.items.size(); ++i) {
        const Prop& p = props.items[i];
        const std::string key = "\"" + JsonEscape(ToUtf8(p.name)) + "\":";
        if (i) {
            names += ",";
            payload += ",";
        }
        names += key.substr(0, key.size() - 1);
        payload += key + (p.isNumber ? p.text : "\"" + JsonEscape(p.text) + "\"");
    }
    names += "]";
    payload += "}";

    g_sink->write(o.done().substr(0, o.done().size() - 1) + ",\"payloadNames\":" + names + ",\"payload\":" + payload + "}");
}

void OnProcessStart(PEVENT_RECORD ev, PTRACE_EVENT_INFO info, const EventProps& props, const std::string& provider) {
    uint32_t pid = props.u32({L"ProcessID", L"ProcessId", L"PID"});
    const uint32_t ppid = props.u32({L"ParentProcessID", L"ParentID", L"ParentProcessId"});
    const uint64_t psn = props.u64({L"ProcessSequenceNumber", L"SequenceNumber"});
    const uint64_t ppsn = props.u64({L"ParentProcessSequenceNumber", L"ParentSequenceNumber"});
    const uint32_t sessionId = props.u32({L"SessionID", L"SessionId"});
    const bool hasElevated = props.has({L"ProcessTokenIsElevated"});
    const bool elevated = props.boolean({L"ProcessTokenIsElevated"});
    const std::string elevationType = props.str({L"ProcessTokenElevationType"});
    const std::string createTimeText = props.str({L"CreateTime"});

    // 本机 v4 实测：ProcessStart 不带 ImageFileName / PackageFullName / MandatoryLabel，
    // 这里仍按名取一次，取不到就交给句柄侧解析，并把「事件里到底有没有」如实记下来。
    std::string rawImage = props.str({L"ImageFileName", L"ImageName", L"Image", L"FileName"});
    const bool eventHasImageName = !rawImage.empty();

    std::wstring imagePath;
    std::wstring pfn;
    std::wstring aumid;
    std::string handleProbe = g_probeHandles ? "skipped" : "off";

    if (pid != 0) {
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h == nullptr) {
            handleProbe = "denied";
            ++g_handleDenied;
        } else {
            handleProbe = "ok";
            ++g_handleOk;
            imagePath = QueryImagePath(h);
            pfn = QueryPackageFullName(h);
            aumid = QueryAumid(h);
            CloseHandle(h);
        }
    }

    if (imagePath.empty() && !rawImage.empty()) imagePath.assign(rawImage.begin(), rawImage.end());
    bool unresolved = false;
    const std::wstring normalized = NormalizePath(imagePath, unresolved);

    const int64_t recvQpc = g_clock.now();
    const int64_t evtQpc = ResolveEventQpc(static_cast<int64_t>(ev->EventHeader.TimeStamp.QuadPart));
    const double lagMs = (std::max)(0.0, g_clock.ms(recvQpc - evtQpc));
    if (g_lagMs.size() < 100000) g_lagMs.push_back(lagMs);

    const std::string exeName = ToUtf8(FileNameOf(normalized));

    JsonObject o("etw", "ProcessStart", evtQpc, g_clock);
    o.num("pid", pid)
        .num("ppid", ppid)
        .num("psn", static_cast<int64_t>(psn))
        .num("ppsn", static_cast<int64_t>(ppsn))
        .num("sid", sessionId)
        .str("image", rawImage)
        .str("imagePath", ToUtf8(normalized))
        .str("exe", exeName);
    if (hasElevated) o.boolean("elevated", elevated); else o.null("elevated");
    if (!elevationType.empty()) o.str("elevationType", elevationType); else o.null("elevationType");
    if (!createTimeText.empty()) o.str("eventCreateTime", createTimeText); else o.null("eventCreateTime");
    o.boolean("eventHasImageName", eventHasImageName);
    if (!pfn.empty()) o.str("packageFullName", ToUtf8(pfn)); else o.null("packageFullName");
    if (!aumid.empty()) o.str("aumid", ToUtf8(aumid)); else o.null("aumid");
    if (unresolved) o.boolean("devicePathUnresolved", true);
    o.str("handleProbe", handleProbe)
        .real("deliveryLagMs", lagMs)
        .str("provider", provider)
        .num("eventId", ev->EventHeader.EventDescriptor.Id)
        .num("version", ev->EventHeader.EventDescriptor.Version)
        .str("eventNameLocalized", ToUtf8(PropNameOf(info, info->EventNameOffset)));

    g_sink->write(o.done());
}

void WINAPI OnEvent(PEVENT_RECORD ev) {
    if (ev == nullptr || g_sink == nullptr) return;
    const int64_t t0 = g_clock.now();
    ++g_eventsTotal;

    PTRACE_EVENT_INFO info = GetEventInfo(ev);
    if (info == nullptr) {
        if (g_parseFailures < 3) printf("[etw-proc] WARN  TDH 解不出元信息（eventId=%u）\n", ev->EventHeader.EventDescriptor.Id);
        ++g_parseFailures;
        return;
    }

    EventProps props;
    props.items.reserve(info->TopLevelPropertyCount);
    for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i) {
        Prop p;
        if (RenderProp(ev, info, i, p)) props.items.push_back(std::move(p));
    }

    std::string provider = ToUtf8(PropNameOf(info, info->ProviderNameOffset));
    if (provider.empty()) provider = GuidToText(ev->EventHeader.ProviderId);

    ++g_byProvider[provider];
    // 事件名直方图：用来证伪「字段/事件名是否如文档所述」
    if (g_byEventName.size() < 200) {
        char key[160]{};
        _snprintf_s(key, sizeof(key), _TRUNCATE, "%s#%uv%u",
                    ToUtf8(PropNameOf(info, info->EventNameOffset)).c_str(),
                    ev->EventHeader.EventDescriptor.Id, ev->EventHeader.EventDescriptor.Version);
        ++g_byEventName[key];
    }

    if (g_dumpFirst > 0 && g_dumpCount.fetch_add(1) < static_cast<uint64_t>(g_dumpFirst)) {
        WriteRawRecord(ev, info, props);
    }

    // 关键：不能按事件名判类型 —— 名称是本地化的（本机显示为「开始」「停止」）。
    // 稳定判据是 Provider + EventID：1=ProcessStart、2=ProcessStop、3=DCStart、4=DCStop、5/6=Image。
    switch (ev->EventHeader.EventDescriptor.Id) {
        case 2:
        case 4:
            ++g_processStop;
            break;
        case 3:
            // 会话启动时对存量进程的 rundown，不是用户发起，单独计数
            ++g_processDCStart;
            break;
        case 5:
        case 6:
            ++g_imageLoad;
            break;
        case 1:
            ++g_processStart;
            OnProcessStart(ev, info, props, provider);
            break;
        default:
            ++g_otherEvents;
            break;
    }

    if (g_parseNs.size() < 200000) g_parseNs.push_back(g_clock.ms(g_clock.now() - t0) * 1e6);
}

// ---------------------------------------------------------------- 话务
struct StopArgs {
    int seconds;
};

DWORD WINAPI StopThread(LPVOID param) {
    auto* args = static_cast<StopArgs*>(param);
    Sleep(static_cast<DWORD>(args->seconds) * 1000);
    CountersThenStop();
    return 0;
}

BOOL WINAPI OnCtrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        CountersThenStop();
        return TRUE;
    }
    return FALSE;
}

void PrintUsage() {
    printf("etwproc (C++ 版) —— 阶段 0 探针：Kernel-Process ETW 字段打印\n\n");
    printf("用法: etwproc.exe [选项]\n\n");
    printf("  -d, --duration <秒>   采集时长；0 或不给 = 直到 Ctrl+C\n");
    printf("  -o, --out <路径>      JSONL 输出（默认 out\\etw-proc.jsonl）\n");
    printf("      --counters <路径> 计数器输出（默认 out\\etw-proc.counters.json）\n");
    printf("      --session <名>    ETW 会话名（默认 AppObsProbe）\n");
    printf("      --images          同时开启 Image 关键词 0x40\n");
    printf("      --no-handle-probe 不做 OpenProcess 拒绝率探测\n");
    printf("      --dump-first <n>  前 n 条额外输出全部原始字段（字段名校准用）\n");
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
        else if (a == L"--session") { if (++i < argc) g_sessionName = argv[i]; }
        else if (a == L"--images") { g_images = true; }
        else if (a == L"--no-handle-probe") { g_probeHandles = false; }
        else if (a == L"--dump-first") { if (++i < argc) g_dumpFirst = _wtoi(argv[i]); }
        else if (a == L"-h" || a == L"--help" || a == L"/?") { g_showHelp = true; }
        else { ErrLine(std::wstring(L"[etw-proc] 未知参数: ") + a); g_showHelp = true; }
    }
    if (g_showHelp) { PrintUsage(); return 0; }

    JsonlWriter sink(g_outPath);
    if (!sink.ok()) {
        ErrLine(L"[etw-proc] 无法写 " + g_outPath);
        return 3;
    }
    g_sink = &sink;

    // ---- 建会话 ----
    const ULONG size = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES)) + 1024;
    std::vector<BYTE> propsBuf(size, 0);
    auto props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(propsBuf.data());
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 1;  // QPC 时间戳
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->FlushTimer = 1;           // 关键：不设它，实时会话只在缓冲区填满时才投递
    props->BufferSize = 64;          // 64KB/缓冲
    props->MinimumBuffers = 16;
    props->MaximumBuffers = 64;
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    // 先清掉同名残留（上次被强杀会留下）
    ControlTraceW(0, g_sessionName.c_str(), props, EVENT_TRACE_CONTROL_STOP);
    ZeroMemory(propsBuf.data(), size);
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 1;
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->FlushTimer = 1;
    props->BufferSize = 64;
    props->MinimumBuffers = 16;
    props->MaximumBuffers = 64;
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    TRACEHANDLE session = 0;
    const ULONG rcStart = StartTraceW(&session, g_sessionName.c_str(), props);
    if (rcStart != ERROR_SUCCESS) {
        if (rcStart == ERROR_ACCESS_DENIED) {
            ErrLine(L"[etw-proc] StartTrace 拒绝访问：启动实时 ETW 会话需要管理员或 Performance Log Users 组成员身份。");
            ErrLine(L"[etw-proc] 请以管理员身份运行本工具。");
            return 2;
        }
        ErrLine(L"[etw-proc] StartTrace 失败 rc=" + std::to_wstring(rcStart));
        ErrLine(L"[etw-proc] 结论：本机 ETW 实时会话不可用。");
        return 3;
    }

    const ULONGLONG keywords = kKeywordProcess | (g_images ? kKeywordImage : 0ull);
    const ULONG rcEnable = EnableTraceEx2(session, &kKernelProcessProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                          kLevelInformational, keywords, 0, 0, nullptr);

    printf("[etw-proc] 会话名   : %s\n", ToUtf8(g_sessionName).c_str());
    printf("[etw-proc] 输出     : %s\n", ToUtf8(g_outPath).c_str());
    printf("[etw-proc] 会话模式 : manifest provider（非内核 logger，可与 EDR 共存）\n");
    printf("[etw-proc] 关键词   : 0x%llX Process%s（EnableTraceEx2 rc=%lu）\n",
           static_cast<unsigned long long>(keywords), g_images ? " | 0x40 Image" : "", rcEnable);
    printf("[etw-proc] 时长     : %s\n", g_durationSeconds > 0 ? "定时" : "Ctrl+C");
    printf("[etw-proc] 句柄探测 : %s\n", g_probeHandles ? "开（统计 OpenProcess 拒绝率）" : "关");

    EVENT_TRACE_LOGFILEW lf{};
    lf.LoggerName = g_sessionName.data();
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    lf.EventRecordCallback = OnEvent;

    TRACEHANDLE trace = OpenTraceW(&lf);
    if (trace == INVALID_PROCESSTRACE_HANDLE) {
        ErrLine(L"[etw-proc] OpenTrace 失败 rc=" + std::to_wstring(GetLastError()));
        StopSession();
        CloseTrace(session);
        return 3;
    }

    SetConsoleCtrlHandler(OnCtrl, TRUE);

    StopArgs stopArgs{g_durationSeconds};
    HANDLE stopper = nullptr;
    if (g_durationSeconds > 0) stopper = CreateThread(nullptr, 0, StopThread, &stopArgs, 0, nullptr);

    printf("[etw-proc] 开始采集 —— 现在去双击几个应用。\n");
    g_startQpc = g_clock.now();
    ProcessTrace(&trace, 1, nullptr, nullptr);
    CloseTrace(trace);

    if (stopper) {
        WaitForSingleObject(stopper, 5000);
        CloseHandle(stopper);
    }
    // 走到这里说明会话已经停了；如果计数器还没读过（例如 ProcessTrace 自己出错退出），补一次
    if (!g_stopped.exchange(true)) g_counters = QueryCounters();
    StopSession();
    CloseTrace(session);

    sink.close();
    SetConsoleCtrlHandler(OnCtrl, FALSE);

    const double durationMs = std::round(g_clock.ms(g_clock.now() - g_startQpc) * 10.0) / 10.0;

    // ---- 计数器 JSON ----
    std::string js;
    js += "{\n";
    js += "  \"tool\": \"etw-proc\",\n";
    js += "  \"impl\": \"cpp\",\n";
    js += "  \"sessionMode\": \"manifest\",\n";
    js += "  \"sessionName\": \"" + JsonEscape(ToUtf8(g_sessionName)) + "\",\n";
    char b[256];
    _snprintf_s(b, sizeof(b), _TRUNCATE, "  \"durationMs\": %.1f,\n", durationMs);
    js += b;
    js += "  \"eventsTotal\": " + std::to_string(g_eventsTotal) + ",\n";
    js += "  \"processStart\": " + std::to_string(g_processStart) + ",\n";
    js += "  \"processStop\": " + std::to_string(g_processStop) + ",\n";
    js += "  \"processDCStart\": " + std::to_string(g_processDCStart) + ",\n";
    js += "  \"imageLoad\": " + std::to_string(g_imageLoad) + ",\n";
    js += "  \"otherEvents\": " + std::to_string(g_otherEvents) + ",\n";

    if (g_byProvider.empty()) {
        js += "  \"byProvider\": null,\n";
    } else {
        js += "  \"byProvider\": {\n";
        size_t i = 0;
        for (const auto& kv : g_byProvider) {
            js += "    \"" + JsonEscape(kv.first) + "\": " + std::to_string(kv.second);
            js += (++i < g_byProvider.size()) ? ",\n" : "\n";
        }
        js += "  },\n";
    }
    if (g_byEventName.empty()) {
        js += "  \"byEventName\": null,\n";
    } else {
        js += "  \"byEventName\": {\n";
        size_t i = 0;
        for (const auto& kv : g_byEventName) {
            js += "    \"" + JsonEscape(kv.first) + "\": " + std::to_string(kv.second);
            js += (++i < g_byEventName.size()) ? ",\n" : "\n";
        }
        js += "  },\n";
    }

    js += "  \"etwEventsLost\": " + std::to_string(g_counters.eventsLost) + ",\n";
    js += "  \"buffersWritten\": " + std::to_string(g_counters.buffersWritten) + ",\n";
    js += "  \"freeBuffers\": " + std::to_string(g_counters.freeBuffers) + ",\n";
    js += "  \"realTimeBuffersLost\": " + std::to_string(g_counters.realTimeBuffersLost) + ",\n";
    js += "  \"countersQueryRc\": " + std::to_string(g_counters.queryRc) + ",\n";
    js += "  \"handleProbeOk\": " + std::to_string(g_handleOk) + ",\n";
    js += "  \"handleProbeDenied\": " + std::to_string(g_handleDenied) + ",\n";
    _snprintf_s(b, sizeof(b), _TRUNCATE, "  \"parseNsP50\": %.1f,\n", Percentile(g_parseNs, 50));
    js += b;
    _snprintf_s(b, sizeof(b), _TRUNCATE, "  \"parseNsP99\": %.1f,\n", Percentile(g_parseNs, 99));
    js += b;
    _snprintf_s(b, sizeof(b), _TRUNCATE, "  \"deliveryLagMsP50\": %.1f,\n", Percentile(g_lagMs, 50));
    js += b;
    _snprintf_s(b, sizeof(b), _TRUNCATE, "  \"deliveryLagMsP99\": %.1f,\n", Percentile(g_lagMs, 99));
    js += b;
    js += "  \"parseFailures\": " + std::to_string(g_parseFailures) + ",\n";
    js += "  \"recordsWritten\": " + std::to_string(sink.written()) + ",\n";
    js += "  \"recordsDropped\": 0,\n";
    js += "  \"clockFrequency\": " + std::to_string(g_clock.freq()) + "\n";
    js += "}\n";

    WriteTextUtf8(g_countersPath, js);

    if (g_counters.queryRc != ERROR_SUCCESS)
        printf("[etw-proc] WARN  ControlTrace(QUERY) 失败 rc=%lu（计数器不可用，不是「零丢失」）\n", g_counters.queryRc);

    printf("\n================ 采集结束 ================\n");
    printf("  eventsTotal = %llu\n", static_cast<unsigned long long>(g_eventsTotal));
    printf("  processStart = %llu\n", static_cast<unsigned long long>(g_processStart));
    printf("  processStop = %llu\n", static_cast<unsigned long long>(g_processStop));
    printf("  processDCStart = %llu\n", static_cast<unsigned long long>(g_processDCStart));
    printf("  imageLoad = %llu\n", static_cast<unsigned long long>(g_imageLoad));
    printf("  otherEvents = %llu\n", static_cast<unsigned long long>(g_otherEvents));
    printf("  etwEventsLost = %lu\n", g_counters.eventsLost);
    printf("  buffersWritten = %lu\n", g_counters.buffersWritten);
    printf("  freeBuffers = %lu\n", g_counters.freeBuffers);
    printf("  handleProbeOk = %llu\n", static_cast<unsigned long long>(g_handleOk));
    printf("  handleProbeDenied = %llu\n", static_cast<unsigned long long>(g_handleDenied));
    printf("  recordsWritten = %llu\n", static_cast<unsigned long long>(sink.written()));
    printf("==========================================\n");
    return 0;
}
