#pragma once

// SettingsSyncNative -- where desktop keeps the eight synced settings, read as wire values (spec
// "The keys"). Qt Core only. The caller hands in its OWN QSettings("TalQ", "TalQ") with no group
// open (never MainWindow's m_settings, which is used with beginGroup).
//
// "Unset" (S8) is a key the store does not hold: that setting was never picked on this PC and makes
// no claim. The message sound is the one exception: NotificationManager stores chime at its first
// start, so a stored chime counts only with the Notifications/soundPicked marker. A stored value desktop does not recognise reads as what desktop actually uses (theme ->
// vivid, sort -> recent, filter -> all, chat background -> festive, message sound -> chime, ringtone
// -> classic), never as "unset". The call background reads as what CallManager uses (an unknown type
// -> blur; an image that is not one of the eight bundled pictures -> custom).
//
// Writing goes through MainWindow's own setters (so everything that follows a pick follows a synced
// value too). The one exception is the call background, whose stored form is three values that
// SettingsDialog and CallStage each write in place: storeCallBackground below is the ONE writer of a
// synced call background, and MainWindow then has CallManager apply it live.

#include "core/SettingsSyncLogic.h"

#include <QString>

#include <optional>

class QSettings;

namespace talq::settingssync {

// Every key that is set, as its wire value. A key that is unset is absent.
LocalMap readNative(QSettings &s);

// One key; nullopt when unset (or not a known key).
std::optional<SettingValue> readNativeKey(QSettings &s, const QString &key);

// Stores a synced call background (MainWindow::applySyncedSettings; a person's own pick is stored by
// SettingsDialog or CallStage, which nudge). "off" writes virtualBackgroundEnabled = false and keeps
// the stored type and picture; "blur" and a bundled picture turn it on. Always STORES, even when the
// value is already in effect (M5b). Returns false, storing nothing, for "custom" and any token
// desktop does not have: such a value never reaches native storage (M6).
bool storeCallBackground(QSettings &s, const QString &token);

// The sidebar's stored numbers (SidebarPainter::SortMode / FilterMode) for a wire token; -1 for a
// token desktop does not have.
int sortModeFromWire(const QString &token);
int filterModeFromWire(const QString &token);

} // namespace talq::settingssync
