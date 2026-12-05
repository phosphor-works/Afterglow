// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ScriptPermissions.h"
#include "ScriptPackage.h"

#include <QHash>
#include <QSet>

namespace Afterglow {

PermissionGrant fullTrust()
{
    return {true, packagePermissionNames()};
}

PermissionGrant packageGrant(const ScriptPackage& package, bool library)
{
    if (!library && !package.declaresPermissions)
        return fullTrust();
    PermissionGrant grant{false, {}};
    for (const QString& permission : packagePermissionNames())
        if (package.permissions.contains(permission))
            grant.permissions << permission;
    return grant;
}

QStringList unapprovedPermissions(const ScriptPackage& package, const QStringList& approved)
{
    QStringList missing;
    for (const QString& permission : packagePermissionNames())
        if (package.permissions.contains(permission) && !approved.contains(permission))
            missing << permission;
    return missing;
}

namespace {

const QString TerminalRead = QStringLiteral("terminal.read");
const QString TerminalInput = QStringLiteral("terminal.input");
const QString Process = QStringLiteral("process");
const QString FilesRead = QStringLiteral("files.read");
const QString OpenUrl = QStringLiteral("open_url");
const QString Mux = QStringLiteral("mux");
const QString MuxAgent = QStringLiteral("mux.agent");

/// The permission of each kind of effect, empty for none. ofEffect() adds
/// what some fields need.
const QHash<QString, QString>& effectTable()
{
    static const QHash<QString, QString> Table{
        // The script's own state, tasks, commands, runs and log.
        {QStringLiteral("state_read"), {}},
        {QStringLiteral("state_write"), {}},
        {QStringLiteral("timer"), {}},
        {QStringLiteral("sleep"), {}},
        {QStringLiteral("cancel"), {}},
        {QStringLiteral("set_commands"), {}},
        {QStringLiteral("output"), {}},
        {QStringLiteral("output_error"), {}},
        {QStringLiteral("exit"), {}},
        {QStringLiteral("log"), {}},
        // Afterglow's own windows, panes, dialogs, docks, shaders and
        // projects, which the user sees. A launch with a command or an
        // environment needs process (ofEffect).
        {QStringLiteral("open_directory"), {}},
        {QStringLiteral("save_project"), {}},
        {QStringLiteral("open_project"), {}},
        {QStringLiteral("list_projects"), {}},
        {QStringLiteral("move_pane"), {}},
        {QStringLiteral("detach_tab"), {}},
        {QStringLiteral("select"), {}},
        {QStringLiteral("prompt"), {}},
        {QStringLiteral("menu"), {}},
        {QStringLiteral("status"), {}},
        {QStringLiteral("dock"), {}},
        {QStringLiteral("undock"), {}},
        {QStringLiteral("override"), {}},
        {QStringLiteral("notify"), {}},
        {QStringLiteral("split"), {}},
        {QStringLiteral("new_tab"), {}},
        {QStringLiteral("new_window"), {}},
        {QStringLiteral("focus"), {}},
        {QStringLiteral("close"), {}},
        {QStringLiteral("set_title"), {}},
        {QStringLiteral("set_window_title"), {}},
        {QStringLiteral("action"), {}}, // ofAction
        {QStringLiteral("signal"), {}},
        {QStringLiteral("signals"), {}},
        {QStringLiteral("key_mode"), {}},
        {QStringLiteral("end_key_mode"), {}},
        {QStringLiteral("overview"), {}},
        {QStringLiteral("tab_menu"), {}},
        {QStringLiteral("move_tab"), {}},
        {QStringLiteral("overview_move"), {}},
        {QStringLiteral("pulse"), {}},
        {QStringLiteral("shaders"), {}},
        {QStringLiteral("shader_presets"), {}},
        {QStringLiteral("shader_preset"), {}},
        {QStringLiteral("save_shader_preset"), {}},
        {QStringLiteral("scene_state"), {}},
        {QStringLiteral("shader_parameters"), {}},
        {QStringLiteral("push_shader"), {}},
        {QStringLiteral("release_shader"), {}},
        // A graph reads its own pane, as a pushed pack does.
        {QStringLiteral("graph"), {}},
        {QStringLiteral("graph_release"), {}},
        {QStringLiteral("graph_update"), {}},
        {QStringLiteral("graph_frame"), {}},
        {QStringLiteral("graph_caps"), {}},
        {QStringLiteral("read_text"), TerminalRead},
        {QStringLiteral("read_region"), TerminalRead},
        {QStringLiteral("semantic_regions"), TerminalRead},
        {QStringLiteral("send_text"), TerminalInput},
        {QStringLiteral("exec"), Process},
        // A program in a popup, whose standard input the script gives: with
        // no command it is the shell, which runs that input.
        {QStringLiteral("overlay"), Process},
        {QStringLiteral("read_file"), FilesRead},
        {QStringLiteral("read_bytes"), FilesRead},
        {QStringLiteral("watch_file"), FilesRead},
        {QStringLiteral("copy"), OpenUrl},
        {QStringLiteral("open_url"), OpenUrl},
        // mux_new with a command needs process, and with agent mux.agent (ofEffect).
        {QStringLiteral("mux_sessions"), Mux},
        {QStringLiteral("mux_new"), Mux},
        {QStringLiteral("mux_attach"), Mux},
        {QStringLiteral("mux_detach"), Mux},
        {QStringLiteral("mux_rename"), Mux},
        {QStringLiteral("mux_kill"), Mux},
    };
    return Table;
}

/// The generic actions that need a permission. The others do what a key of
/// the user does in Afterglow's own windows, or open a list in which the
/// user chooses: freeActions().
const QHash<QString, QStringList>& actionTable()
{
    // Those that read pane text (Keybinds::readsPaneText) move it to the
    // clipboard, into a pane or into a pager: terminal.read, as read_text.
    static const QHash<QString, QStringList> Table{
        {QStringLiteral("copy"), {TerminalRead, OpenUrl}},
        {QStringLiteral("copy_html"), {TerminalRead, OpenUrl}},
        {QStringLiteral("paste"), {TerminalRead, TerminalInput}},
        {QStringLiteral("select_all"), {TerminalRead}},
        {QStringLiteral("show_last_output"), {TerminalRead}},
        {QStringLiteral("show_first_output_on_screen"), {TerminalRead}},
        {QStringLiteral("show_last_visited_output"), {TerminalRead}},
        {QStringLiteral("rename_session"), {Mux}},
        {QStringLiteral("detach_session"), {Mux}},
        {QStringLiteral("switch_session"), {Mux}},
    };
    return Table;
}

const QSet<QString>& freeActions()
{
    static const QSet<QString> Free{
        QStringLiteral("swap_left"),
        QStringLiteral("swap_right"),
        QStringLiteral("swap_up"),
        QStringLiteral("swap_down"),
        QStringLiteral("rotate_panes_clockwise"),
        QStringLiteral("rotate_panes_counterclockwise"),
        QStringLiteral("pane_overview"),
        QStringLiteral("use_package_shaders"),
        QStringLiteral("move_pane_to_tab"),
        QStringLiteral("move_pane_to_window"),
        QStringLiteral("detach_tab"),
        QStringLiteral("save_project"),
        QStringLiteral("switch_project"),
        // Control refuses these two for a script: they are the user's ways out.
        QStringLiteral("end_script_key_mode"),
        QStringLiteral("cancel_overlay"),
        QStringLiteral("split_right"),
        QStringLiteral("split_down"),
        QStringLiteral("split_left"),
        QStringLiteral("split_up"),
        QStringLiteral("rename_pane"),
        QStringLiteral("close_pane"),
        QStringLiteral("close_other_panes"),
        QStringLiteral("new_window"),
        QStringLiteral("new_tab"),
        QStringLiteral("close_tab"),
        QStringLiteral("close_other_tabs"),
        QStringLiteral("rename_tab"),
        QStringLiteral("choose_tab_color"),
        QStringLiteral("rename_window"),
        QStringLiteral("move_tab_left"),
        QStringLiteral("move_tab_right"),
        QStringLiteral("goto_tab_1"),
        QStringLiteral("goto_tab_2"),
        QStringLiteral("goto_tab_3"),
        QStringLiteral("goto_tab_4"),
        QStringLiteral("goto_tab_5"),
        QStringLiteral("goto_tab_6"),
        QStringLiteral("goto_tab_7"),
        QStringLiteral("goto_tab_8"),
        QStringLiteral("goto_tab_9"),
        QStringLiteral("close_window"),
        QStringLiteral("toggle_fullscreen"),
        QStringLiteral("next_tab"),
        QStringLiteral("previous_tab"),
        QStringLiteral("last_tab"),
        QStringLiteral("show_hints"),
        QStringLiteral("copy_mode"),
        QStringLiteral("clear_screen"),
        QStringLiteral("clear_scrollback"),
        QStringLiteral("save_scrollback"),
        QStringLiteral("reset"),
        QStringLiteral("notify_on_finish"),
        QStringLiteral("monitor_activity"),
        QStringLiteral("monitor_silence"),
        QStringLiteral("toggle_read_only"),
        QStringLiteral("focus_left"),
        QStringLiteral("focus_right"),
        QStringLiteral("focus_up"),
        QStringLiteral("focus_down"),
        QStringLiteral("equalize_splits"),
        QStringLiteral("toggle_pane_zoom"),
        QStringLiteral("toggle_sync_input"),
        QStringLiteral("resize_left"),
        QStringLiteral("resize_right"),
        QStringLiteral("resize_up"),
        QStringLiteral("resize_down"),
        QStringLiteral("font_bigger"),
        QStringLiteral("font_smaller"),
        QStringLiteral("font_reset"),
        QStringLiteral("font_bigger_all"),
        QStringLiteral("font_smaller_all"),
        QStringLiteral("font_reset_all"),
        QStringLiteral("scroll_page_up"),
        QStringLiteral("scroll_page_down"),
        QStringLiteral("scroll_top"),
        QStringLiteral("scroll_bottom"),
        QStringLiteral("jump_prompt_up"),
        QStringLiteral("jump_prompt_down"),
        QStringLiteral("search"),
        QStringLiteral("command_palette"),
        QStringLiteral("show_menu"),
        QStringLiteral("show_tab_menu"),
        QStringLiteral("reload_config"),
        QStringLiteral("open_config"),
        QStringLiteral("choose_theme"),
        QStringLiteral("manage_packages"),
        QStringLiteral("show_urls_open"),
        QStringLiteral("show_urls_copy"),
        QStringLiteral("unicode_input"),
    };
    return Free;
}

/// The handlers that need a permission. Every other handler of the API is
/// in freeHandlers().
const QHash<QString, QString>& handlerTable()
{
    static const QHash<QString, QString> Table{
        {QStringLiteral("on_mux_changed"), Mux},
        // Only a watch_file task calls it, which needs files.read.
        {QStringLiteral("on_file_changed"), FilesRead},
    };
    return Table;
}

const QSet<QString>& freeHandlers()
{
    // on_command_started and on_command_finished come without their command
    // lines to a script without terminal.read (withoutCommandLines).
    static const QSet<QString> Free{
        QStringLiteral("on_load"),
        QStringLiteral("on_unload"),
        QStringLiteral("migrate"),
        QStringLiteral("run_command"),
        QStringLiteral("on_result"),
        QStringLiteral("on_config_changed"),
        QStringLiteral("on_overview_changed"),
        QStringLiteral("on_key_mode_ended"),
        // Only the script's own graphs, which needed no permission, call it.
        QStringLiteral("on_graph_state"),
        QStringLiteral("on_graph_frame"),
        QStringLiteral("on_timer"),
        QStringLiteral("on_pane_created"),
        QStringLiteral("on_pane_closed"),
        QStringLiteral("on_pane_moved"),
        QStringLiteral("on_focus"),
        QStringLiteral("on_bell"),
        QStringLiteral("on_title"),
        QStringLiteral("on_status"),
        QStringLiteral("on_command_started"),
        QStringLiteral("on_command_finished"),
        QStringLiteral("on_user_var"),
        QStringLiteral("on_context"),
        QStringLiteral("on_tab_switch"),
        QStringLiteral("on_key"),
        QStringLiteral("on_dock_click"),
        QStringLiteral("on_dock_hover"),
        QStringLiteral("on_dock_wheel"),
        QStringLiteral("on_dock_drag"),
        QStringLiteral("on_dock_layout"),
        // The await runtime's own entry points.
        QStringLiteral("__resume"),
        QStringLiteral("__command"),
        QStringLiteral("__cancel_run"),
        QStringLiteral("__abandon"),
    };
    return Free;
}

/// Blanks the command of each pane record (a map with a tab_id) in @p value.
void blankPaneCommands(QVariant& value)
{
    if (value.typeId() == QMetaType::QVariantMap) {
        QVariantMap map = value.toMap();
        if (map.contains(QStringLiteral("tab_id")) && map.contains(QStringLiteral("command")))
            map.insert(QStringLiteral("command"), QString());
        for (auto it = map.begin(); it != map.end(); ++it)
            blankPaneCommands(it.value());
        value = map;
    } else if (value.typeId() == QMetaType::QVariantList) {
        QVariantList list = value.toList();
        for (QVariant& item : list)
            blankPaneCommands(item);
        value = list;
    }
}

} // namespace

namespace ScriptPermissions {

QStringList ofEffect(const QVariantMap& effect)
{
    const QString kind = effect.value(QStringLiteral("kind")).toString();
    const auto it = effectTable().constFind(kind);
    if (it == effectTable().cend())
        return packagePermissionNames();
    if (kind == QLatin1String("action"))
        return ofAction(effect.value(QStringLiteral("name")).toString());
    QStringList needed;
    if (!it->isEmpty())
        needed << *it;
    const bool launch =
        kind == QLatin1String("split") || kind == QLatin1String("new_tab") || kind == QLatin1String("new_window");
    // A program of the script's choice runs, or the shell starts with an
    // environment of its choice (LD_PRELOAD, BASH_ENV, PROMPT_COMMAND).
    if ((launch || kind == QLatin1String("mux_new"))
        && !effect.value(QStringLiteral("command")).toStringList().isEmpty())
        needed << Process;
    if (launch && !effect.value(QStringLiteral("options")).toMap().value(QStringLiteral("env")).toMap().isEmpty())
        needed << Process;
    if (kind == QLatin1String("mux_new") && effect.value(QStringLiteral("agent")).toBool())
        needed << MuxAgent;
    needed.removeDuplicates();
    return needed;
}

QStringList effects()
{
    return effectTable().keys();
}

QStringList ofAction(const QString& token)
{
    if (const auto it = actionTable().constFind(token); it != actionTable().cend())
        return *it;
    if (freeActions().contains(token))
        return {};
    return packagePermissionNames();
}

QStringList actions()
{
    QStringList all = actionTable().keys();
    for (const QString& token : freeActions())
        all << token;
    return all;
}

QString ofHandler(const QString& handler)
{
    return handlerTable().value(handler);
}

bool hasHandler(const QString& handler)
{
    return handlerTable().contains(handler) || freeHandlers().contains(handler);
}

QVariantList withoutCommandLines(const QString& function, QVariantList args)
{
    const bool commandEvent =
        function == QLatin1String("on_command_started") || function == QLatin1String("on_command_finished");
    // A program sets a user variable as Control.allowReadText hides it from
    // a client: its value can carry what the pane shows.
    const bool userVar = function == QLatin1String("on_user_var");
    for (QVariant& arg : args) {
        if ((commandEvent || userVar) && arg.typeId() == QMetaType::QVariantMap) {
            QVariantMap event = arg.toMap();
            event.insert(commandEvent ? QStringLiteral("command") : QStringLiteral("value"), QString());
            arg = event;
        }
        blankPaneCommands(arg);
    }
    return args;
}

} // namespace ScriptPermissions

} // namespace Afterglow
