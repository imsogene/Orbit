#pragma once
// Undoing a history entry (pdu_core.undo_history_worker and UNDO_LABELS). The C++ app can undo the
// Recycle Bin kinds ("recycle", "recycle_many"), registry backups ("reg"), startup switches and
// delays ("startup", "delay"), removed scheduled tasks ("task", new), drivers rolled back ("driver") and
// updates hidden in Windows Update ("wu_hide", new); the rest come with their pages.
#include <string>
#include <utility>

#include "orbit/json.h"

namespace orbit {

// UNDO_LABELS: what undoing a kind does ("Restore from Recycle Bin"); "Undo" when unknown.
std::string undo_label(const std::string& kind);
// Whether this version can undo that kind yet.
bool undo_supported(const std::string& kind);
// Undo entry h (off the UI thread). Returns (ok, message).
std::pair<bool, std::string> undo_history_worker(const Json& h);
// The newest entry Ctrl+Z would undo (has undo, not undone, not "restore" or "power"), or null.
Json last_undoable(const Json& history);

}  // namespace orbit
