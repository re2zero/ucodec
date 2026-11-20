// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
#include "uc_log.h"

#include <cstdlib>
#include <cstdio>
#include <cstdarg>

namespace ucodec {

LogLevel log_level() {
    static LogLevel level = [] {
        const char* env = ::getenv("UCODEC_LOG");
        if (!env || !*env) return LogLevel::Info;
        // Spec: unknown value => be liberal, show more.
        if (__builtin_strcasecmp(env, "debug") == 0) return LogLevel::Debug;
        if (__builtin_strcasecmp(env, "info") == 0) return LogLevel::Info;
        if (__builtin_strcasecmp(env, "warn") == 0) return LogLevel::Warn;
        if (__builtin_strcasecmp(env, "error") == 0) return LogLevel::Error;
        return LogLevel::Debug;
    }();
    return level;
}

static const char* level_tag(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "debug";
        case LogLevel::Info: return "info";
        case LogLevel::Warn: return "warn";
        case LogLevel::Error: return "error";
    }
    return "?";
}

void log_write(LogLevel level, const char* file, int line, const char* fmt, ...) {
    if (static_cast<int>(level) < static_cast<int>(log_level())) return;
    const char* base = file;
    for (const char* p = file; *p; ++p)
        if (*p == '/') base = p + 1;
    std::fprintf(stderr, "[ucodec][%s] %s:%d: ", level_tag(level), base, line);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

} // namespace ucodec
