// AppObs 简化实现（无 UIA）—— 公共小工具
// 只做四件事：QPC 时钟、UTF-8 转换、扁平 JSON 写出、窗口标题脱敏。
// 刻意不引第三方 JSON 库：两边都只需要「写一行 / 读扁平行」。
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdio>
#include <cstdint>

namespace appobs {

// ---------------------------------------------------------------- QPC 时钟
// 状态机排序一律用 QPC；墙上时间只用于人读和跨进程粗对齐。
class Clock {
public:
    Clock() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq_ = f.QuadPart;
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        anchorUtc100ns_ = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        LARGE_INTEGER q{};
        QueryPerformanceCounter(&q);
        anchorQpc_ = q.QuadPart;
    }

    int64_t now() const { LARGE_INTEGER c{}; QueryPerformanceCounter(&c); return c.QuadPart; }
    int64_t freq() const { return freq_; }

    double ms(int64_t deltaTicks) const { return static_cast<double>(deltaTicks) * 1000.0 / static_cast<double>(freq_); }

    // 事件自带的 FILETIME(1601 起 100ns) -> QPC，用于跨进程对齐
    int64_t fromFileTime(uint64_t ft100ns) const {
        const int64_t delta100 = static_cast<int64_t>(ft100ns) - static_cast<int64_t>(anchorUtc100ns_);
        return anchorQpc_ + static_cast<int64_t>(static_cast<double>(delta100) / 1e7 * static_cast<double>(freq_));
    }

    // QPC -> ISO8601 UTC（毫秒精度足够，时间值本身用 QPC 比较）
    std::string toIso(int64_t qpc) const {
        const double deltaSec = static_cast<double>(qpc - anchorQpc_) / static_cast<double>(freq_);
        const uint64_t fileTime = anchorUtc100ns_ + static_cast<uint64_t>(deltaSec * 1e7);
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(fileTime & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(fileTime >> 32);
        SYSTEMTIME st{};
        FileTimeToSystemTime(&ft, &st);
        char buf[40]{};
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        return buf;
    }

private:
    int64_t freq_ = 0;
    int64_t anchorQpc_ = 0;
    uint64_t anchorUtc100ns_ = 0;
};

// ---------------------------------------------------------------- 字符串
inline std::string ToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::string JsonEscape(std::string_view s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    _snprintf_s(b, sizeof(b), _TRUNCATE, "\\u%04x", c);
                    o += b;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    return o;
}

// ---------------------------------------------------------------- JSONL 写出
class JsonlWriter {
public:
    explicit JsonlWriter(const std::wstring& path) {
        _wfopen_s(&f_, path.c_str(), L"wb");
    }
    ~JsonlWriter() { close(); }

    bool ok() const { return f_ != nullptr; }

    void write(const std::string& line) {
        if (!f_) return;
        fwrite(line.data(), 1, line.size(), f_);
        fputc('\n', f_);
        ++written_;
        if ((written_ & 0x3FF) == 0) fflush(f_);
    }

    void close() {
        if (f_) { fflush(f_); fclose(f_); f_ = nullptr; }
    }

    uint64_t written() const { return written_; }

private:
    FILE* f_ = nullptr;
    uint64_t written_ = 0;
};

// 逐字段拼 JSON 的小助手，保证逗号正确
class JsonObject {
public:
    JsonObject(std::string_view src, std::string_view kind, int64_t qpc, const Clock& clock) {
        body_ = "{\"src\":\"" + JsonEscape(src) + "\",\"kind\":\"" + JsonEscape(kind) + "\",\"qpc\":" + std::to_string(qpc) +
                ",\"ts\":\"" + clock.toIso(qpc) + "\"";
    }
    JsonObject& str(std::string_view k, std::string_view v) {
        body_ += ",\"" + JsonEscape(k) + "\":\"" + JsonEscape(v) + "\"";
        return *this;
    }
    JsonObject& num(std::string_view k, int64_t v) {
        body_ += ",\"" + JsonEscape(k) + "\":" + std::to_string(v);
        return *this;
    }
    JsonObject& real(std::string_view k, double v) {
        char b[32];
        _snprintf_s(b, sizeof(b), _TRUNCATE, "%.1f", v);
        body_ += ",\"" + JsonEscape(k) + "\":" + b;
        return *this;
    }
    JsonObject& boolean(std::string_view k, bool v) {
        body_ += ",\"" + JsonEscape(k) + "\":";
        body_ += v ? "true" : "false";
        return *this;
    }
    JsonObject& null(std::string_view k) {
        body_ += ",\"" + JsonEscape(k) + "\":null";
        return *this;
    }
    std::string done() const { return body_ + "}"; }

private:
    std::string body_;
};

// ---------------------------------------------------------------- 标题脱敏
// 与主报告 §13 一致：默认不落原文，只留模板形状。
inline std::wstring MaskTitle(std::wstring_view in, size_t maxLen = 80) {
    std::wstring out;
    out.reserve(in.size());
    bool inQuote = false;
    for (size_t i = 0; i < in.size(); ++i) {
        const wchar_t c = in[i];

        // URL / 路径粗筛：遇到 http(s):// 或 X:\ 就吞到空白
        if (!inQuote && (c == L'h' || c == L'H')) {
            if (in.substr(i, 8) == L"https://" || in.substr(i, 7) == L"http://") {
                out += L"<url>";
                while (i < in.size() && in[i] != L' ' && in[i] != L'\t') ++i;
                continue;
            }
        }
        if (!inQuote && i + 2 < in.size() && iswalpha(c) && in[i + 1] == L':' && in[i + 2] == L'\\') {
            out += L"<path>";
            while (i < in.size() && in[i] != L' ' && in[i] != L'\t') ++i;
            continue;
        }

        if (c == L'"' || c == L'\u300c' || c == L'\u300e' || c == L'\'') {
            inQuote = !inQuote;
            out += L'<';
            out += L'q';
            out += L'>';
            if (out.size() > maxLen) break;
            continue;
        }
        if (inQuote) { if (out.size() > maxLen) break; continue; }

        if (iswdigit(c)) {
            out += L'#';
            while (i + 1 < in.size() && iswdigit(in[i + 1])) ++i;
            continue;
        }

        out += c;
        if (out.size() > maxLen) { out += L"\u2026"; break; }
    }
    return out;
}

// ---------------------------------------------------------------- 小工具
inline std::wstring ClassNameOf(HWND hwnd) {
    wchar_t buf[256]{};
    GetClassNameW(hwnd, buf, 256);
    return buf;
}

inline std::wstring TitleOf(HWND hwnd) {
    wchar_t buf[512]{};
    GetWindowTextW(hwnd, buf, 512);
    return buf;
}

}  // namespace appobs
