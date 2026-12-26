// Bounded, deadlock-safe enrichment of UiWindow snapshots from in-process Haiku client objects.
#ifndef AURORA_A11Y_CLIENT_STATE_H
#define AURORA_A11Y_CLIENT_STATE_H

#include "appserver/server.h"
#include <BusJson.h>
#include <vector>

namespace aurora {

// Queries live BWindow/BView/BControl state in-process with a per-window 50 ms lock timeout.
// On timeout, leaves enabled/focused as std::nullopt (JSON null) rather than blocking the caller.
void EnrichUiSnapshotFromClient(std::vector<UiWindow>& windows);

// Serializes one UiNode into the aurora.ui.tree/1 JSON shape (defined in a11y_bus.cpp).
Json A11yNodeJson(const UiNode& n, bool withText = true);

}	// namespace aurora

#endif
