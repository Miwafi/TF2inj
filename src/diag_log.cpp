#include "diag_log.h"

#include <windows.h>
#include <shlobj_core.h>
#include <cstdio>
#include <cstdarg>

namespace diaglog
{
namespace
{
    HANDLE           g_file   = nullptr;
    CRITICAL_SECTION g_cs;
    bool             g_csInit = false;

    void EnsureCriticalSection()
    {
        if (!g_csInit)
        {
            InitializeCriticalSection(&g_cs);
            g_csInit = true;
        }
    }
} // namespace

void Init()
{
    EnsureCriticalSection();
    EnterCriticalSection(&g_cs);

    if (g_file == nullptr)
    {
        char base[MAX_PATH] = {};
        char logPath[MAX_PATH] = {};
        // Desktop first (user-facing), %TEMP% as fallback if it fails.
        if (FAILED(SHGetFolderPathA(nullptr, CSIDL_DESKTOPDIRECTORY,
                                     nullptr, 0, base)))
        {
            GetTempPathA(MAX_PATH, base);
        }
        std::snprintf(logPath, sizeof(logPath), "%s\\TF2Inj.log", base);

        g_file = CreateFileA(logPath, FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_file == INVALID_HANDLE_VALUE)
        {
            g_file = nullptr;
        }
        else
        {
            SetFilePointer(g_file, 0, nullptr, FILE_END);

            SYSTEMTIME st;
            GetLocalTime(&st);
            char banner[160];
            int len = std::snprintf(
                banner, sizeof(banner),
                "\r\n===== TF2Inj session %04u-%02u-%02u %02u:%02u:%02u  pid %lu =====\r\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                GetCurrentProcessId());
            if (len < 0)
                len = 0;
            if (len > static_cast<int>(sizeof(banner)))
                len = static_cast<int>(sizeof(banner));
            DWORD written = 0;
            WriteFile(g_file, banner, static_cast<DWORD>(len), &written, nullptr);
        }
    }

    LeaveCriticalSection(&g_cs);
}

void Line(const char* fmt, ...)
{
    if (g_file == nullptr)
        return;

    char body[512];
    va_list args;
    va_start(args, fmt);
    const int bodyLen = std::vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);
    if (bodyLen <= 0)
        return;

    SYSTEMTIME st;
    GetLocalTime(&st);

    char buffer[640];
    int len = std::snprintf(buffer, sizeof(buffer),
                            "[%02u:%02u:%02u.%03u] %s\r\n",
                            st.wHour, st.wMinute, st.wSecond,
                            st.wMilliseconds, body);
    if (len <= 0)
        return;
    // snprintf returns the *untruncated* length; never let WriteFile read
    // past the buffer when the formatted line did not fit.
    if (len > static_cast<int>(sizeof(buffer)))
        len = static_cast<int>(sizeof(buffer));

    EnterCriticalSection(&g_cs);
    DWORD written = 0;
    WriteFile(g_file, buffer, static_cast<DWORD>(len), &written, nullptr);
    LeaveCriticalSection(&g_cs);
}

} // namespace diaglog
