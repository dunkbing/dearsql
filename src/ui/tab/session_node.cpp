#include "ui/tab/session_node.hpp"
#include "application.hpp"
#include "database/database_node.hpp"
#include "database/db_interface.hpp"
#include "imshell/frames.hpp"

SessionNode resolveSessionNode(const SavedTab& saved) {
    SessionNode out;
    DatabaseInterface* db = nullptr;
    for (const auto& d : Application::getInstance().getDatabases()) {
        if (d && d->getConnectionId() == saved.connectionId) {
            db = d.get();
            break;
        }
    }
    if (!db) {
        out.gone = true;
        out.status = "The connection for this tab was deleted.";
        return out;
    }
    const std::string& label = db->getConnectionInfo().name;
    if (!db->isConnected()) {
        db->checkConnectionStatusAsync(); // also when the sidebar is hidden
        if (!db->isConnected()) {
            if (!db->isConnecting() && !db->hasAttemptedConnection())
                db->startConnectionAsync();
            if (db->isConnecting()) {
                out.waiting = true;
                out.status = "Connecting to " + label + "...";
            } else {
                // the sidebar's reconnect picks the tab up again
                out.status = "Could not connect to " + label + ".";
            }
            if (out.waiting)
                imshell::requestFrames();
            return out;
        }
    }
    out.node = db->nodeFor(saved.database, saved.schema);
    if (!out.node) {
        out.waiting = true;
        out.status = "Opening " + (saved.database.empty() ? label : saved.database) + "...";
        imshell::requestFrames(); // the listing lands without input
    }
    return out;
}

void describeSessionNode(const IDatabaseNode* node, SavedTab& out) {
    if (!node)
        return;
    if (auto* owner = node->ownerDatabase())
        out.connectionId = owner->getConnectionId();
    if (auto* parent = node->parentNode()) {
        out.database = parent->getName();
        out.schema = node->getName();
    } else {
        out.database = node->getName();
    }
}
