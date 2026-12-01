#pragma once

#include <cstdint>
#include <optional>
#include <string>

// one open tab as it is saved between launches (utils/session_store.hpp): what it
// shows, never a live object
struct SavedTab {
    std::int64_t key = 0; // stable across launches (Tab::sessionKey)
    int kind = 0;         // TabType
    std::string name;
    int connectionId = 0;
    std::string database;
    std::string schema;
    std::string state;                // kind-specific json (script file, table, filter, ...)
    std::optional<std::string> draft; // sql not saved to its script; filled by load only
};
