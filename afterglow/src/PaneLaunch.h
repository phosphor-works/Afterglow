// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "shell/ShellIntegration.h"

#include <AfterglowPty/Pty.h>

#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <string>
#include <utility>
#include <vector>

namespace Afterglow {

struct Settings;

/// The program of a new pane and its environment, before the variables of the
/// pane itself: @p workingDirectory, or the home directory when it is not a
/// directory (the HOME that the configuration or the launch gives, else the
/// inherited one, when that is a directory); the configured environment,
/// then the launch's; @p command, else Terminal.shell, else the user's
/// shell; shell integration; and AFTERGLOW_SSH_HELPER and
/// AFTERGLOW_SSH_TERMINFO unless the launch names them. With
/// Terminal.sshIntegration off, it removes an inherited AFTERGLOW_SSH_HELPER
/// unless the launch names it. A window's panes and a mux session's both
/// start from it. A window adds its own fallback when the program fails to
/// start. Shell integration reads the variables that the program would
/// inherit in @p inherited.
AfterglowPty::SpawnOptions prepareLaunch(const Settings& settings, const QString& workingDirectory,
                                         const QStringList& command, const QVariantMap& environment,
                                         const InheritedEnvironment* inherited = nullptr);

/// A systemd scope of its own for the program of a window's pane, with the
/// MemoryMax of Terminal.paneMemoryMax, while Terminal.paneScopes is on. A
/// session's daemon gives its panes theirs (Session.cpp).
void preparePaneScope(const Settings& settings, AfterglowPty::SpawnOptions& options);

/// TERM, and what goes with it: TERMINFO_DIRS for afterglow's own entry,
/// COLORTERM, TERM_PROGRAM and TERM_PROGRAM_VERSION. Removes the variables
/// that name another terminal or the shell that started this one (TMUX,
/// WINDOWID, KITTY_WINDOW_ID, SHLVL and others). A name that the
/// configuration or the launch sets or unsets keeps its value. The
/// inherited TERMINFO_DIRS comes from @p inherited.
void offerTerminalEnvironment(AfterglowPty::SpawnOptions& options, const QString& term,
                              const InheritedEnvironment* inherited = nullptr);

/// Applies a launch's own variables to @p options (`env` of a script or a
/// control call): a string sets the name, false unsets it. The launch wins
/// over what @p options had, and each name is set or unset once.
void applyLaunchEnvironment(AfterglowPty::SpawnOptions& options, const QVariantMap& environment);

/// The name that a pane opened for @p command shows as its job while no
/// other job runs (Pane::foregroundJob): the program's file name. Empty for
/// the shell.
QString launchedProgramName(const QStringList& command);

/// @p command as a session pane's launch keeps it for a project
/// (AfterglowMux::Launch::command): empty when a project would not keep it
/// (ProjectStore::keepsCommand), which is when it does not fit a layout.
/// The launch warns of that once (localLaunch, sessionValues).
std::vector<std::string> sessionCommand(const QStringList& command);

/// The directories of the PATH in which the program of a pane that
/// prepareLaunch starts from @p settings is looked for: those of the
/// configured PATH, an empty entry as ".", or none for the PATH of this
/// process. For ProjectStore::launchOf.
QStringList launchSearchPath(const Settings& settings);

} // namespace Afterglow
