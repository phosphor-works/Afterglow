// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "../config/Settings.h"
#include "../scripting/ScriptHost.h"

#include <QObject>

namespace Afterglow {

/// The Scripts.command* limits and Control.allowRemoteReadText as the script host takes them.
inline ScriptHost::CommandLimits commandLimits(const Settings& settings)
{
    return {settings.scriptCommandTimeout, settings.scriptCommandStdinLimit, settings.scriptCommandRunLimit,
            settings.scriptCommandOutputLimit, settings.control.allowRemoteReadText};
}

/// Resolved script keybindings and leader key, as the script host exposes them in ev.keybinds.
inline ScriptHost::KeybindSnapshot scriptKeybinds(const Settings& settings)
{
    ScriptHost::KeybindSnapshot snapshot;
    snapshot.leader = settings.keyModes.leader();
    snapshot.scripts = settings.keybinds.scriptBindings();
    const auto modes = settings.keyModes.scriptBindings();
    for (auto it = modes.cbegin(); it != modes.cend(); ++it) {
        auto& list = snapshot.scripts[it.key()];
        for (const QString& binding : it.value()) {
            if (!list.contains(binding))
                list.append(binding);
        }
    }
    return snapshot;
}

/// Applies Scripts.enabled, Scripts.config, keybinds and the command limits to @p scripts now, and on
/// each change of @p settings. Call it once the CommandSocket exists, which
/// follows the same settings: its slot then runs first. So when
/// Scripts.enabled goes off, the runs of `aglow run` fail with that
/// reason before the scripts stop, which would end them as "the script
/// stopped".
inline void followScriptSettings(ScriptHost& scripts, SettingsStore& settings)
{
    const auto apply = [&scripts, &settings] {
        const Settings& s = settings.settings();
        scripts.setCommandLimits(commandLimits(s));
        scripts.setCpuBudget(s.scriptCpuBudget);
        scripts.setScriptConfigs(s.scriptConfigs);
        scripts.setKeybinds(scriptKeybinds(s));
        scripts.setEnabled(s.scripts);
    };
    apply();
    QObject::connect(&settings, &SettingsStore::changed, &scripts, apply);
}

} // namespace Afterglow
