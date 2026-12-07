// AppObs 简化实现 —— 服务侧消费端（纯 C++ / TDH）
//
// 作用：证明「agent → ETW 自报 → 服务消费」这条闭环真的能跑，不依赖命名管道。
// 需要管理员权限（启动实时 ETW 会话）。
#include "common.h"

#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>

#include <string>
#include <vector>
#include <memory>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "tdh.lib")

using namespace appobs;

namespace {

// 与 agent 保持一致的 provider GUID
constexpr GUID kAgentProvider = {0x7f3a2b1c, 0x8d4e, 0x4c9a, {0x9b, 0x21, 0x5e, 0x7a, 0x11, 0x2f, 0x33, 0x44}};

Clock g_clock;
JsonlWriter* g_sink = nullptr;
uint64_t g_received = 0;
uint64_t g_decoded = 0;
uint64_t g_decodeFailed = 0;
std::wstring g_sessionName = L"AppObsCollector";

std::wstring PropNameOf(PTRACE_EVENT_INFO info, ULONG offset) {
    if (offset == 0) return {};
    return reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(info) + offset);
}

bool AppendProperty(PEVENT_RECORD ev, PTRACE_EVENT_INFO info, ULONG index, std::string& json) {
    const EVENT_PROPERTY_INFO& pi = info->EventPropertyInfoArray[index];
    const std::wstring name = PropNameOf(info, pi.NameOffset);
    if (name.empty()) return false;

    PROPERTY_DATA_DESCRIPTOR desc{};
    desc.PropertyName = reinterpret_cast<ULONGLONG>(name.c_str());
    desc.ArrayIndex = ULONG_MAX;

    ULONG size = 0;
    if (TdhGetPropertySize(ev, 0, nullptr, 1, &desc, &size) != ERROR_SUCCESS || size == 0) return false;

    std::vector<BYTE> buf(size + 8, 0);
    if (TdhGetProperty(ev, 0, nullptr, 1, &desc, size, buf.data()) != ERROR_SUCCESS) return false;

    const std::string key = ToUtf8(name);
    const USHORT type = pi.nonStructType.InType;

    auto addRaw = [&](const std::string& v) {
        json += ",\"" + JsonEscape(key) + "\":\"" + JsonEscape(v) + "\"";
    };
    auto addNum = [&](long long v) { json += ",\"" + JsonEscape(key) + "\":" + std::to_string(v); };

    switch (type) {
        case TDH_INTYPE_UNICODESTRING:
            addRaw(ToUtf8(reinterpret_cast<const wchar_t*>(buf.data())));
            return true;
        case TDH_INTYPE_ANSISTRING:
#if defined(TDH_INTYPE_UTF8STRING)
        case TDH_INTYPE_UTF8STRING:
#endif
            addRaw(reinterpret_cast<const char*>(buf.data()));
            return true;
        case TDH_INTYPE_UINT8: addNum(*reinterpret_cast<const uint8_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT16: addNum(*reinterpret_cast<const uint16_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT32: addNum(*reinterpret_cast<const uint32_t*>(buf.data())); return true;
        case TDH_INTYPE_UINT64: addNum(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        case TDH_INTYPE_INT8: addNum(*reinterpret_cast<const int8_t*>(buf.data())); return true;
        case TDH_INTYPE_INT16: addNum(*reinterpret_cast<const int16_t*>(buf.data())); return true;
        case TDH_INTYPE_INT32: addNum(*reinterpret_cast<const int32_t*>(buf.data())); return true;
        case TDH_INTYPE_INT64: addNum(*reinterpret_cast<const int64_t*>(buf.data())); return true;
        case TDH_INTYPE_BOOLEAN: addNum(*reinterpret_cast<const int32_t*>(buf.data()) != 0 ? 1 : 0); return true;
        case TDH_INTYPE_POINTER: addNum(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        case TDH_INTYPE_HEXINT32: addNum(*reinterpret_cast<const uint32_t*>(buf.data())); return true;
        case TDH_INTYPE_HEXINT64: addNum(static_cast<long long>(*reinterpret_cast<const uint64_t*>(buf.data()))); return true;
        default: {
            std::string hex;
            for (ULONG i = 0; i < size && i < 64; ++i) {
                char b[4];
                _snprintf_s(b, sizeof(b), _TRUNCATE, "%02X", buf[i]);
                hex += b;
            }
            addRaw(hex);
            return true;
        }
    }
}

void WINAPI OnEvent(PEVENT_RECORD ev) {
    if (!ev) return;
    ++g_received;

    ULONG size = 0;
    TdhGetEventInformation(ev, 0, nullptr, nullptr, &size);
    if (size == 0) { ++g_decodeFailed; return; }

    auto buffer = std::make_unique<BYTE[]>(size);
    auto info = reinterpret_cast<PTRACE_EVENT_INFO>(buffer.get());
    if (TdhGetEventInformation(ev, 0, nullptr, info, &size) != ERROR_SUCCESS) {
        ++g_decodeFailed;
        return;
    }

    // 事件自带 FILETIME(1601 起 100ns) → QPC，避免把投递延迟算进耗时
    const int64_t qpc = g_clock.fromFileTime(static_cast<uint64_t>(ev->EventHeader.TimeStamp.QuadPart));

    std::string json = "{\"src\":\"collector\"";
    json += ",\"recvQpc\":" + std::to_string(qpc);
    json += ",\"ts\":\"" + g_clock.toIso(qpc) + "\"";
    json += ",\"task\":\"" + JsonEscape(ToUtf8(PropNameOf(info, info->TaskNameOffset))) + "\"";

    for (ULONG i = 0; i < info->TopLevelPropertyCount; ++i) AppendProperty(ev, info, i, json);

    json += "}";
    g_sink->write(json);
    ++g_decoded;
}

TRACEHANDLE StartSession(uint32_t* outError) {
    const ULONG size = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES)) + 1024;
    std::vector<BYTE> buf(size, 0);
    auto props = reinterpret_cast<PEVENT_TRACE_PROPERTIES>(buf.data());
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 1;  // QPC 时间戳
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->FlushTimer = 1;      // 关键：不设它，实时会话只在缓冲区填满时才投递事件
    props->BufferSize = 16;     // 每缓冲 16KB，让 flush 更及时
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    wcscpy_s(reinterpret_cast<wchar_t*>(buf.data() + props->LoggerNameOffset), 256, g_sessionName.c_str());

    ControlTraceW(0, g_sessionName.c_str(), props, EVENT_TRACE_CONTROL_STOP);  // 清掉同名残留
    ZeroMemory(buf.data(), size);
    props->Wnode.BufferSize = size;
    props->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    props->Wnode.ClientContext = 1;
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->FlushTimer = 1;      // 关键：不设它，实时会话只在缓冲区填满时才投递事件
    props->BufferSize = 16;     // 每缓冲 16KB，让 flush 更及时
    props->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
    wcscpy_s(reinterpret_cast<wchar_t*>(buf.data() + props->LoggerNameOffset), 256, g_sessionName.c_str());

    TRACEHANDLE session = 0;
    const ULONG rc = StartTraceW(&session, g_sessionName.c_str(), props);
    if (rc != ERROR_SUCCESS) { *outError = rc; return 0; }
    *outError = 0;
    return session;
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

struct StopArgs {
    int seconds;
};

DWORD WINAPI StopThread(LPVOID param) {
    auto* args = reinterpret_cast<StopArgs*>(param);
    Sleep(static_cast<DWORD>(args->seconds) * 1000);
    StopSession();
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring outPath = L"out\\collector.jsonl";
    std::wstring etlPath;
    int duration = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"-o" || a == L"--out") { if (++i < argc) outPath = argv[i]; }
        else if (a == L"--session") { if (++i < argc) g_sessionName = argv[i]; }
        else if (a == L"-d" || a == L"--duration") { if (++i < argc) duration = _wtoi(argv[i]); }
        else if (a == L"--etl") { if (++i < argc) etlPath = argv[i]; }
        else if (a == L"-h" || a == L"--help") {
            printf("collector —— 订阅 agent 的 TraceLogging provider（需管理员）\n\n");
            printf("  -o, --out <路径>     JSONL 输出（默认 out\\collector.jsonl）\n");
            printf("  -d, --duration <秒>  采集时长；0 = 直到 Ctrl+C\n");
            return 0;
        }
    }

    JsonlWriter sink(outPath);
    if (!sink.ok()) { printf("无法写 %s\n", ToUtf8(outPath).c_str()); return 3; }
    g_sink = &sink;

    // ---- 离线模式：直接消费 ETL（不需要提权，用来验证 TDH 解码与自报字段）----
    if (!etlPath.empty()) {
        EVENT_TRACE_LOGFILEW lfFile{};
        lfFile.LogFileName = etlPath.data();
        lfFile.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD;
        lfFile.EventRecordCallback = OnEvent;
        TRACEHANDLE fileTrace = OpenTraceW(&lfFile);
        if (fileTrace == INVALID_PROCESSTRACE_HANDLE) {
            printf("[collector] OpenTrace(ETL) 失败 rc=%lu\n", GetLastError());
            return 3;
        }
        ProcessTrace(&fileTrace, 1, nullptr, nullptr);
        CloseTrace(fileTrace);
        sink.close();
        printf("[collector] ETL 回放：收到 %llu 条，解码成功 %llu 条，失败 %llu 条\n",
               static_cast<unsigned long long>(g_received),
               static_cast<unsigned long long>(g_decoded),
               static_cast<unsigned long long>(g_decodeFailed));
        return 0;
    }

    uint32_t err = 0;
    const TRACEHANDLE session = StartSession(&err);
    if (session == 0) {
        printf("[collector] StartTrace 失败 rc=%u（需要管理员权限）\n", err);
        return 2;
    }

    const ULONG rcEnable = EnableTraceEx2(session, &kAgentProvider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                          TRACE_LEVEL_VERBOSE, 0, 0, 0, nullptr);
    printf("[collector] 会话 %ls 已建立，EnableTraceEx2 rc=%u\n", g_sessionName.c_str(), rcEnable);

    EVENT_TRACE_LOGFILEW lf{};
    lf.LoggerName = g_sessionName.data();
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    lf.EventRecordCallback = OnEvent;

    TRACEHANDLE trace = OpenTraceW(&lf);
    if (trace == INVALID_PROCESSTRACE_HANDLE) {
        printf("[collector] OpenTrace 失败 rc=%lu\n", GetLastError());
        StopSession();
        return 3;
    }
    // 注意：不要在这里 CloseTrace(session) —— 关闭会话句柄会停止会话，实时消费者随即收不到事件。
    // 句柄保留到收尾阶段，先 StopSession 再 CloseTrace。

    StopArgs stopArgs{duration};
    HANDLE stopper = nullptr;
    if (duration > 0) stopper = CreateThread(nullptr, 0, StopThread, &stopArgs, 0, nullptr);

    printf("[collector] 实时收取中……\n");
    ProcessTrace(&trace, 1, nullptr, nullptr);
    CloseTrace(trace);
    if (stopper) { WaitForSingleObject(stopper, 3000); CloseHandle(stopper); }
    StopSession();
    CloseTrace(session);

    sink.close();
    printf("[collector] 收到 %llu 条，解码成功 %llu 条，失败 %llu 条\n",
           static_cast<unsigned long long>(g_received),
           static_cast<unsigned long long>(g_decoded),
           static_cast<unsigned long long>(g_decodeFailed));
    return 0;
}
