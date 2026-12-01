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
// the connection id, database and schema of `node` into `out`
void describeSessionNode(const IDatabaseNode* node, SavedTab& out);
