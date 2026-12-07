// -*- coding: utf-8 -*-
#pragma once
//
// The one place that decides WHERE the application's settings store is.
//
// Rule: if the environment variable PDFE_SETTINGS_PATH is set and not empty,
// the store is that file, in INI format. Otherwise it is the default
// QSettings() of the process, i.e. the location Qt derives from
// QCoreApplication's organisation and application name: exactly the store
// every caller used before this helper existed, so an installed user's
// settings are where they always were.
//
// WHY ONE HELPER (DCA 0136). PDFE_SETTINGS_PATH is the seam that keeps a test
// run, or a second instance started by an automation harness, off the real
// settings of the account. The rule above used to be written out in
// AppSettings only, and reached by ThemeManager and ToolbarLayoutManager
// through AppSettings. ImageStampLibrary and SignatureImageLibrary each
// constructed a `QSettings` of their own and ignored the variable, so a
// process that had been told to keep its settings in a private file still
// wrote image stamps and signature images into the account's store. A
// MainWindow saves its (empty) image-stamp list when it is destroyed, which
// was enough to create the account's settings file from a test.
//
// AppSettings, ThemeManager, ToolbarLayoutManager, ImageStampLibrary and
// SignatureImageLibrary open the store through openSettingsStore().
//
// NOT TrustAnchorManager, deliberately. The trust-anchor store (the
// certificates the application trusts when it verifies a signature) stays on
// the default QSettings whatever the variable says. Moving it would let an
// environment variable decide where trust comes from; that is a decision
// about the signing trust model and it has not been made. Do not route it
// through here without that decision.
//
// tests/test_form_signature_placement_exits.cpp (SettingsStoreSource) fails if
// a default-located QSettings is constructed anywhere else under src/, with
// TrustAnchorManager.cpp as its one named, counted exception.
//
// Header-only on purpose: the libraries that need it (annotations,
// signatures, theme, ui) do not all link pdfe_app.

#include <QByteArray>
#include <QSettings>
#include <QString>

#include <memory>

namespace pdfe::app {

inline constexpr const char* kSettingsPathEnvVar = "PDFE_SETTINGS_PATH";

/// A QSettings on the application's settings store (see the rule above). A new
/// object per call, like a default-constructed QSettings: cheap, and it picks
/// up a change of the variable between calls, which the tests rely on.
inline std::unique_ptr<QSettings> openSettingsStore()
{
    const QByteArray envPath = qgetenv(kSettingsPathEnvVar);
    if (!envPath.isEmpty()) {
        return std::make_unique<QSettings>(QString::fromLocal8Bit(envPath), QSettings::IniFormat);
    }
    return std::make_unique<QSettings>();
}

} // namespace pdfe::app
