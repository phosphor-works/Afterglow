// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QHash>
#include <QLatin1StringView>
#include <QStringList>
#include <QVariantMap>

#include <optional>

class QKeyEvent;

namespace Afterglow {

enum class Action {
    None,
    SplitRight,
    SplitDown,
    ClosePane,
    CloseOtherPanes,
    NewWindow,
    NewTab,
    CloseTab,
    CloseOtherTabs,
    NextTab,
    PreviousTab,
    LastTab,
    Copy,
    Paste,
    FocusLeft,
    FocusRight,
    FocusUp,
    FocusDown,
    EqualizeSplits,
    FontBigger,
    FontSmaller,
    FontReset,
    FontBiggerAll,
    FontSmallerAll,
    FontResetAll,
    ScrollPageUp,
    ScrollPageDown,
    ScrollTop,
    ScrollBottom,
    JumpPromptUp,
    JumpPromptDown,
    Search,
    CommandPalette,
    ReloadConfig,
    OpenConfig,
    ChooseTheme,
    ManagePackages,
    UrlsOpen,
    UrlsCopy,
    UnicodeInput,
    SelectAll,
    SplitLeft,
    SplitUp,
    ClearScreen,
    ClearScrollback,
    SaveScrollback,
    ResetTerminal,
    RenamePane,
    RenameTab,
    RenameWindow,
    CloseWindow,
    NotifyOnFinish,
    MonitorActivity,
    MonitorSilence,
    MoveTabLeft,
    MoveTabRight,
    GotoTab1,
    GotoTab2,
    GotoTab3,
    GotoTab4,
    GotoTab5,
    GotoTab6,
    GotoTab7,
    GotoTab8,
    GotoTab9,
    ToggleFullscreen,
    TogglePaneZoom,
    ToggleSyncInput,
    ResizeLeft,
    ResizeRight,
    ResizeUp,
    ResizeDown,
    CopyMode,
    ShowLastOutput,
    ShowFirstOutputOnScreen,
    ShowLastVisitedOutput,
    ShowHints,
    SwapLeft,
    SwapRight,
    SwapUp,
    SwapDown,
    RotatePanesClockwise,
    RotatePanesCounterclockwise,
    PaneOverview,
    UsePackageShaders,
    MovePaneToTab,
    MovePaneToWindow,
    DetachTab,
    SaveProject,
    SwitchProject,
    RenameSession,
    DetachSession,
    SwitchSession,
    EndScriptKeyMode, ///< always ends a script's key mode, so a script cannot keep the keyboard
    CancelOverlay, ///< ends the focused pane's overlay, whose result is cancelled
    ShowMenu, ///< opens the context menu of the focused pane at its cursor
    ShowTabMenu, ///< opens the menu of the current tab, below its tab
    ToggleReadOnly,
    CopyHtml,
    ChooseTabColor,
    Count, ///< not an action: the number of the values before it, for a test that goes through them
};

/// Key combinations bound to actions. Config form: { "split_right": "Ctrl+Shift+E",
/// "font_bigger": ["Ctrl+=", "Ctrl++"], "copy": "" } where an empty string
/// unbinds the action. Script commands bind as "script:<script id>.<command>".
class Keybinds
{
public:
    static constexpr QLatin1StringView ScriptPrefix{"script:"};
    /// "text:<bytes>" sends the bytes to the terminal, with C escapes:
    /// \e \r \n \t \\ \xHH \uHHHH. { "text:\\x1b\\r": "Shift+Return" }
    static constexpr QLatin1StringView TextPrefix{"text:"};
    /// "table:<name>" activates a key table (KeyModes).
    static constexpr QLatin1StringView TablePrefix{"table:"};
    /// Leaves every key table; bound only inside one (KeyModes).
    static constexpr QLatin1StringView PopKeyTable{"pop_key_table"};
    /// The modifiers that take part in matching; others (keypad, group switch) are ignored.
    static constexpr Qt::KeyboardModifiers RelevantMods =
        Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier;

    static Keybinds defaults();
    /// Default bindings in config form, for the schema default.
    static QVariantMap defaultMap();
    /// Builds bindings from config, falling back to the defaults for actions
    /// not mentioned. The targets are actions, "script:" commands and "text:"
    /// bytes; "table:" targets and pop_key_table are KeyModes', and skipped.
    /// A key that the config binds explicitly leaves every default that used
    /// it; two explicit bindings of one key are an error, and the first (in
    /// key order) keeps it. Unknown actions, script targets without a script
    /// and a command, text that sends nothing and unparsable keys are
    /// reported in @p errors.
    static Keybinds fromMap(const QVariantMap& map, QStringList* errors = nullptr);
    /// Whether @p target is "script:<script id>.<command>" with both parts.
    static bool isScriptTarget(const QString& target);
    /// Whether @p sequence starts with the Leader token ("Leader" or "Leader, X"),
    /// in any case. KeyModes replaces it with Keybinds.leader.
    static bool usesLeader(const QString& sequence);

    static QString token(Action action);
    /// The action that the config names @p token, or Action::None.
    static Action fromToken(const QString& token);
    /// Display name of an action, for the command palette.
    static QString title(Action action);
    static QList<Action> allActions();
    /// Whether @p action reads or changes one pane, or starts from it (a
    /// split, tab or window opens in its directory): the actions that a pane
    /// offers to a screen reader. The others act the same from every pane
    /// (switching, moving, detaching and closing tabs, closing the window,
    /// fonts, fullscreen, equalize and rotate, the overview, shaders,
    /// projects, the configuration and the palette), and End Script Key
    /// Mode and Cancel Overlay take the keys back from a script or an
    /// overlay.
    static bool isPaneAction(Action action);
    /// Whether @p action moves text with no user step between: pane text to
    /// the clipboard, the primary selection or a pager file (Copy, Select
    /// All, the pager actions), or the clipboard, which can hold another
    /// pane's text, into the pane (Paste). afterglow ctl needs
    /// Control.allowReadText for it, and scripts Scripts.allowReadText.
    static bool readsPaneText(Action action);
    /// Whether @p action reaches past the window of a session and its panes:
    /// it opens a window of this computer, reads or writes its clipboard,
    /// puts pane text in a pager, opens, reads or writes its config or
    /// projects, or ends the key mode or the overlay that the user holds.
    /// The prompts and the palette in the session's window stay in it. A
    /// session of another host may not run these here.
    static bool reachesThisComputer(Action action);
    /// Actions that create or destroy panes, tabs or windows.
    static bool isStructural(Action action);

    /// The action bound to a key press, or Action::None. @p base is the
    /// key's character on the active layout, as for combinations().
    Action match(const QKeyEvent* event, char32_t base = 0) const;
    /// The combinations a key press can match, most specific first: the event
    /// itself, Tab for Backtab, the layout's unshifted key, and a shifted
    /// symbol without its Shift ("%" for Shift+5 on a US layout).
    /// @p base is the character the key types without modifiers on the
    /// active layout, or on the first Latin layout when that one is not
    /// ASCII; 0 when unknown. The caller reads it from the keymap
    /// (bindingBaseKey in KeyMapping.h): the config layer follows no
    /// keyboard state of its own.
    static QList<int> combinations(const QKeyEvent* event, char32_t base = 0);
    bool isBound(int key) const
    {
        return m_byKey.contains(key) || m_scriptByKey.contains(key) || m_textByKey.contains(key);
    }
    /// The script command ("<script id>.<command>") bound to a key press, or empty.
    QString matchScript(const QKeyEvent* event, char32_t base = 0) const;
    /// The bytes a "text:" binding sends for a key press, or empty.
    QByteArray matchText(const QKeyEvent* event, char32_t base = 0) const;
    /// A "text:" binding's escapes turned into bytes; empty if malformed.
    static QByteArray unescape(const QString& text);
    /// Human-readable bindings of @p action, for menus and the command palette,
    /// in the order the config lists them.
    QStringList bindingsOf(Action action) const;
    /// The same for a script command ("<script id>.<command>", as matchScript returns it).
    QStringList bindingsOfScript(const QString& command) const;
    /// Every bound script command ("<script id>.<command>") to its single
    /// keys (QKeyCombination::toCombined()), in binding order.
    QHash<QString, QList<int>> scriptKeys() const;

    bool operator==(const Keybinds&) const = default;

private:
    static std::optional<int> parse(const QString& sequence, const QString& target, QStringList* errors);
    /// Takes @p combo away from whatever holds it.
    void unbind(int combo);

    QHash<int, Action> m_byKey; // QKeyCombination::toCombined()
    QHash<int, QString> m_scriptByKey;
    QHash<int, QByteArray> m_textByKey;
    QList<int> m_order; ///< every bound combination, in binding order
};

} // namespace Afterglow
