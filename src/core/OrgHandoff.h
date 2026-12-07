#pragma once
// Organisation handoff record, format 1: the contract between the earlier per-organisation build
// that wrote it and the app that reads it (Organisation::adoptFromHandoff, core/Takeover.cpp).
// This header holds the format only; no build writes the record any more.
//
// The last per-organisation build wrote this small JSON file a few seconds after every start.
// The one TalQ app (one installer for everyone; the organisation is applied from its code, as
// the Android app does it) reads it on its first start to take an existing install over: the
// organisation code, where the old app keeps its settings, sign-in and data, and how to remove
// it. Nobody types a code and nobody signs in again.
//
// Treat the format as a contract: raw facts only, new fields may be added, an existing field
// never changes its meaning.
//
// Where:   <LocalAppData>/TalQ/org-handoff.json  (QStandardPaths::
//          GenericDataLocation + "/TalQ"). Brand-neutral on purpose, and
//          outside both the old app's and this app's own settings and
//          data folders.
//
// Fields (strings unless noted; a fact that could not be found is "" or absent):
//   format            int, 1
//   kind              "talq-org-handoff"
//   writtenAt         ISO-8601 UTC
//   writer            { app, organization, version, codename, exe, dir }
//                       app/organization are QCoreApplication's names, i.e.
//                       where Qt kept the writing build's settings
//   channel           the writing build's update channel id
//   server            the writing build's default server URL
//   orgCode           the organisation (invite) code, as typed (trimmed)
//   settings          { format: "native", path }  path = QSettings().fileName(),
//                       the registry key holding server, user and every setting
//   dataDir           QStandardPaths::AppDataLocation   (message cache, folders)
//   cacheDir          QStandardPaths::CacheLocation
//   install           { uninstaller }  plus, when Windows lists the install
//                       under HKCU\...\Uninstall (matched by InstallLocation):
//                       { uninstallKey, displayName, displayVersion,
//                         uninstallString, quietUninstallString }
//   autostart         [ { runKey, valueName, command } ]  HKCU Run values that
//                       start the old exe (empty array when none)
//   The app password is NOT here: it sits in Windows Credential Manager under
//   the same target in every build (AuthManager.cpp), so it carries over as is.
//
// Taking over: the reader writes "consumedAt" (ISO-8601 UTC) and "consumedBy"
// (its exe path) into the file. A writer that finds "consumedAt" set leaves the
// file alone, so an old app started after the takeover (an old shortcut or a
// leftover autostart entry) cannot undo it.
