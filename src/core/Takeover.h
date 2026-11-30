#pragma once
// Takes over a branded install from its handoff record (OrgHandoff.h): copies its settings and data;
// a normal build then moves its autostart and pins here, marks the record and uninstalls it.

class Organisation;

namespace talq::takeover {

// Call once, after the organisation is loaded and before any service reads its settings.
void runAtStart(Organisation &organisation);

} // namespace talq::takeover
