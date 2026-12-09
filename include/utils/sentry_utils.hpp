#pragma once

#if !defined(DEARSQL_MOBILE) && !defined(__FreeBSD__) // no sentry on freebsd
#include <sentry.h>
#endif
#include <spdlog/spdlog.h>
#include <string>

namespace SentryUtils {

    inline void addBreadcrumb(const char* category, const char* message,
                              const char* level = "info") {
        spdlog::debug("[{}] {} ({})", category, message, level);
#if !defined(DEARSQL_MOBILE) && !defined(__FreeBSD__) // no crash reports on ipad or freebsd
        sentry_value_t crumb = sentry_value_new_breadcrumb("default", message);
        sentry_value_set_by_key(crumb, "category", sentry_value_new_string(category));
        sentry_value_set_by_key(crumb, "level", sentry_value_new_string(level));
        sentry_add_breadcrumb(crumb);
#endif
    }

    inline void addBreadcrumb(const char* category, const char* message, const char* key,
                              const std::string& value, const char* level = "info") {
        spdlog::debug("[{}] {} ({}) {}={}", category, message, level, key, value);
#if !defined(DEARSQL_MOBILE) && !defined(__FreeBSD__) // no sentry on freebsd
        sentry_value_t crumb = sentry_value_new_breadcrumb("default", message);
        sentry_value_set_by_key(crumb, "category", sentry_value_new_string(category));
        sentry_value_set_by_key(crumb, "level", sentry_value_new_string(level));
        sentry_value_t data = sentry_value_new_object();
        sentry_value_set_by_key(data, key, sentry_value_new_string(value.c_str()));
        sentry_value_set_by_key(crumb, "data", data);
        sentry_add_breadcrumb(crumb);
#endif
    }

} // namespace SentryUtils
