#pragma once

// Tiny append-only diagnostic log, written to Desktop\TF2Inj.log.
// Exists because a silent overlay gives no information - every install,
// hook hit, init step and SEH fault lands here so a single test run
// pinpoints the failing stage.
namespace diaglog
{
    // Opens (or reuses) the log file and writes a session banner.
    // Call from the worker thread, never from DllMain (loader lock).
    void Init();

    // printf-style line with a timestamp prefix. No-op until Init succeeds.
    void Line(const char* fmt, ...);
}
