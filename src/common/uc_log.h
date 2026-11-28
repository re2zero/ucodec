// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Internal logging: unified macros, level controlled by UCODEC_LOG env
 * (debug|info|warn|error; default info; unknown values => debug). */
#ifndef UCODEC_SRC_COMMON_LOG_H
#define UCODEC_SRC_COMMON_LOG_H

namespace ucodec {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

/* Reads UCODEC_LOG once per process (thread-safe, static init). */
LogLevel log_level();

void log_write(LogLevel level, const char* file, int line, const char* fmt, ...)
    __attribute__((format(printf, 4, 5)));

} // namespace ucodec

#define ULOG_DEBUG(...) ::ucodec::log_write(::ucodec::LogLevel::Debug, __FILE__, __LINE__, __VA_ARGS__)
#define ULOG_INFO(...)  ::ucodec::log_write(::ucodec::LogLevel::Info,  __FILE__, __LINE__, __VA_ARGS__)
#define ULOG_WARN(...)  ::ucodec::log_write(::ucodec::LogLevel::Warn,  __FILE__, __LINE__, __VA_ARGS__)
#define ULOG_ERROR(...) ::ucodec::log_write(::ucodec::LogLevel::Error, __FILE__, __LINE__, __VA_ARGS__)

#endif
