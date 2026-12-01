#pragma once

#include "utils/saved_tab.hpp"
#include <string>

class IDatabaseNode;
class DatabaseInterface;

// where a restored tab's node is, by saved connection id and names
struct SessionNode {
    IDatabaseNode* node = nullptr;            // set once connected and listed
    DatabaseInterface* connection = nullptr; // set once connected
    std::string status;            // what to show meanwhile
    bool waiting = false;          // still connecting or listing: keep drawing
    bool gone = false;             // the connection was deleted
};

// ui thread, while the tab shows: connects the saved connection on first call (never
// at launch) and finds the node once it is listed; `wantNode` false stops at the connection
// (redis: no nodes)
SessionNode resolveSessionNode(const SavedTab& saved, bool wantNode = true);
// after a launch that died restoring: tabs never open a connection themselves, the
// user does it from the sidebar (and the tab binds then)
void holdSessionConnects(bool hold);
// the connection id, database and schema of `node` into `out`
void describeSessionNode(const IDatabaseNode* node, SavedTab& out);
