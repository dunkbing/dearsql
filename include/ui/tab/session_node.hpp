#pragma once

#include "utils/saved_tab.hpp"
#include <string>

class IDatabaseNode;

// where a restored tab's node is, by saved connection id and names
struct SessionNode {
    IDatabaseNode* node = nullptr; // set once connected and listed
    std::string status;            // what to show meanwhile
    bool waiting = false;          // still connecting or listing: keep drawing
    bool gone = false;             // the connection was deleted
};

// ui thread, while the tab shows: connects the saved connection on first call (never
// at launch) and finds the node once it is listed
SessionNode resolveSessionNode(const SavedTab& saved);
// after a launch that died restoring: tabs never open a connection themselves, the
// user does it from the sidebar (and the tab binds then)
void holdSessionConnects(bool hold);
// the connection id, database and schema of `node` into `out`
void describeSessionNode(const IDatabaseNode* node, SavedTab& out);
