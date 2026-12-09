#include "utils/sentry_init.hpp"
#include "config.hpp"
#include <cstdlib>
#ifndef __FreeBSD__ // sentry-native has no freebsd support: initialize and close do nothing
#include <sentry.h>
#endif
#include <string>

namespace {
    [[maybe_unused]] std::string getSentryDbPath() { // unused on freebsd
#ifdef __APPLE__
        const char* home = std::getenv("HOME");
        if (home) {
            return std::string(home) + "/Library/Application Support/DearSQL/.sentry-native";
        }
#elif defined(__linux__)
        const char* xdg = std::getenv("XDG_DATA_HOME");
        if (xdg) {
            return std::string(xdg) + "/DearSQL/.sentry-native";
        }
        const char* home = std::getenv("HOME");
        if (home) {
            return std::string(home) + "/.local/share/DearSQL/.sentry-native";
        }
#endif
        return ".sentry-native";
    }
} // namespace

void SentryInit::initialize() {
#ifndef __FreeBSD__
    sentry_options_t* options = sentry_options_new();
    sentry_options_set_dsn(options, SENTRY_DSN);
    sentry_options_set_release(options, APP_NAME "@" APP_VERSION);
    sentry_options_set_environment(options, SENTRY_ENVIRONMENT);
    sentry_options_set_database_path(options, getSentryDbPath().c_str());
    sentry_init(options);
#endif
}

void SentryInit::close() {
#ifndef __FreeBSD__
    sentry_close();
#endif
}
