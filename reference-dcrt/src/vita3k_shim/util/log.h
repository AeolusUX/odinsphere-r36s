// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for Vita3K's util/log.h: the same LOG_* macros on top of fmt,
// without spdlog or boost. Messages go to stderr with a [vita3k] tag.
// LOG_DEBUG and LOG_TRACE print only when DCRT_SHADER_DEBUG is set.
#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>

#include <fmt/format.h>

namespace dcrt_log {
inline bool verbose()
{
    static const bool v = std::getenv("DCRT_SHADER_DEBUG") != nullptr;
    return v;
}
// Vita3K sometimes passes format strings built at run time, so these are
// not checked at compile time.
template <typename S, typename... Args>
void write(const char *level, const S &f, Args &&...args)
{
    std::string s = fmt::vformat(fmt::string_view(f), fmt::make_format_args(args...));
    std::fprintf(stderr, "[vita3k] %s: %s\n", level, s.c_str());
}
} // namespace dcrt_log

#define LOG_TRACE(...) (dcrt_log::verbose() ? dcrt_log::write("trace", __VA_ARGS__) : (void)0)
#define LOG_DEBUG(...) (dcrt_log::verbose() ? dcrt_log::write("debug", __VA_ARGS__) : (void)0)
#define LOG_INFO(...) (dcrt_log::verbose() ? dcrt_log::write("info", __VA_ARGS__) : (void)0)
#define LOG_WARN(...) dcrt_log::write("warning", __VA_ARGS__)
#define LOG_ERROR(...) dcrt_log::write("error", __VA_ARGS__)
#define LOG_CRITICAL(...) dcrt_log::write("critical", __VA_ARGS__)
#define LOG_RAW(...) (dcrt_log::verbose() ? dcrt_log::write("raw", __VA_ARGS__) : (void)0)

#define LOG_IF(log_function, flag, ...) ((flag) ? log_function(__VA_ARGS__) : static_cast<void>(0))
#define LOG_TRACE_IF(flag, ...) LOG_IF(LOG_TRACE, flag, __VA_ARGS__)
#define LOG_DEBUG_IF(flag, ...) LOG_IF(LOG_DEBUG, flag, __VA_ARGS__)
#define LOG_INFO_IF(flag, ...) LOG_IF(LOG_INFO, flag, __VA_ARGS__)
#define LOG_WARN_IF(flag, ...) LOG_IF(LOG_WARN, flag, __VA_ARGS__)
#define LOG_ERROR_IF(flag, ...) LOG_IF(LOG_ERROR, flag, __VA_ARGS__)
#define LOG_CRITICAL_IF(flag, ...) LOG_IF(LOG_CRITICAL, flag, __VA_ARGS__)

#define LOG_ONCE(log_function, ...)         \
    do {                                    \
        static std::atomic_flag has_logged; \
        if (!has_logged.test_and_set())     \
            log_function(__VA_ARGS__);      \
    } while (0)
#define LOG_TRACE_ONCE(...) LOG_ONCE(LOG_TRACE, __VA_ARGS__)
#define LOG_DEBUG_ONCE(...) LOG_ONCE(LOG_DEBUG, __VA_ARGS__)
#define LOG_INFO_ONCE(...) LOG_ONCE(LOG_INFO, __VA_ARGS__)
#define LOG_WARN_ONCE(...) LOG_ONCE(LOG_WARN, __VA_ARGS__)
#define LOG_ERROR_ONCE(...) LOG_ONCE(LOG_ERROR, __VA_ARGS__)
#define LOG_CRITICAL_ONCE(...) LOG_ONCE(LOG_CRITICAL, __VA_ARGS__)

template <typename T>
std::string log_hex(T val)
{
    return fmt::format("0x{:X}", static_cast<std::make_unsigned_t<T>>(val));
}

template <typename T>
std::string log_hex_full(T val)
{
    return fmt::format("0x{:0{}X}", static_cast<std::make_unsigned_t<T>>(val), sizeof(T) * 2);
}

// Vita3K formats its enums by name through boost::describe; here they print
// as numbers.
FMT_BEGIN_NAMESPACE
template <typename T, typename Char>
    requires std::is_enum_v<T>
struct formatter<T, Char> : formatter<std::underlying_type_t<T>, Char> {
    template <typename FormatContext>
    auto format(const T e, FormatContext &ctx) const
    {
        return formatter<std::underlying_type_t<T>, Char>::format(
            static_cast<std::underlying_type_t<T>>(e), ctx);
    }
};
FMT_END_NAMESPACE
