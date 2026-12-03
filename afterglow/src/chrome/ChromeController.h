// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QColor>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QSize>
#include <QStringList>
#include <QVariantList>

namespace Afterglow {

/// The state and requests the window chrome (tab bar, command palette,
/// search bar) binds to. Owned by a TerminalWindow, read by QML.
class ChromeController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantMap scriptDialog READ scriptDialog NOTIFY scriptDialogChanged)
    Q_PROPERTY(QString scriptStatus READ scriptStatus NOTIFY scriptStatusChanged)
    Q_PROPERTY(QVariantMap history READ history NOTIFY historyChanged)
    Q_PROPERTY(bool searchRegex READ searchRegex WRITE setSearchRegex NOTIFY searchRegexChanged)
    Q_PROPERTY(QString keyMode READ keyMode NOTIFY keyModeChanged)
    /// The tab on screen sends what the user types to all of its panes.
    Q_PROPERTY(bool syncInput READ syncInput NOTIFY syncInputChanged)
    /// The focused pane is read-only (Pane::readOnly).
    Q_PROPERTY(bool readOnly READ readOnly NOTIFY readOnlyChanged)
    /// The pane overview covers the panes: open, or still easing open or
    /// shut (TerminalWindow::overviewShowing()).
    Q_PROPERTY(bool overviewShowing READ overviewShowing NOTIFY overviewShowingChanged)
    /// Where the overview's cards show, in logical pixels: the window less
    /// the tab bar and the window docks that stay over the overview.
    Q_PROPERTY(QRectF overviewArea READ overviewArea NOTIFY overviewAreaChanged)
    /// The height of the strip that the bottom badges take at the foot of
    /// overviewArea, in logical pixels. Chrome.qml sets it from the key-mode
    /// badge, and the overview keeps its cards above it.
    Q_PROPERTY(qreal badgeStrip READ badgeStrip WRITE setBadgeStrip NOTIFY badgeStripChanged)
    Q_PROPERTY(QStringList tabTitles READ tabTitles NOTIFY tabsChanged)
    Q_PROPERTY(QVariantList tabStatus READ tabStatus NOTIFY tabStatusChanged)
    Q_PROPERTY(QVariantList tabContexts READ tabContexts NOTIFY tabContextsChanged)
    /// Per tab: the color of its Tab Color as #rrggbb, empty for none.
    Q_PROPERTY(QStringList tabColors READ tabColors NOTIFY tabColorsChanged)
    Q_PROPERTY(QVariantMap agentMarker READ agentMarker NOTIFY agentMarkerChanged)
    Q_PROPERTY(QVariantList urlHints READ urlHints NOTIFY urlHintsChanged)
    Q_PROPERTY(QVariantMap unicodeInput READ unicodeInput NOTIFY unicodeInputChanged)
    Q_PROPERTY(QColor goodColor READ goodColor NOTIFY themeChanged)
    Q_PROPERTY(QColor warnColor READ warnColor NOTIFY themeChanged)
    Q_PROPERTY(QColor badColor READ badColor NOTIFY themeChanged)
    Q_PROPERTY(int currentTab READ currentTab NOTIFY tabsChanged)
    Q_PROPERTY(int tabBarHeight READ tabBarHeight NOTIFY tabsChanged)
    Q_PROPERTY(bool tabDropActive READ tabDropActive NOTIFY tabDropActiveChanged)
    Q_PROPERTY(QRectF paneArea READ paneArea NOTIFY paneAreaChanged)
    Q_PROPERTY(QVariantList actions READ actions NOTIFY actionsChanged)
    Q_PROPERTY(bool paletteOpen READ paletteOpen WRITE setPaletteOpen NOTIFY paletteOpenChanged)
    Q_PROPERTY(bool searchOpen READ searchOpen WRITE setSearchOpen NOTIFY searchOpenChanged)
    Q_PROPERTY(QString searchStatus READ searchStatus NOTIFY searchStatusChanged)
    Q_PROPERTY(QVariantList paneTitles READ paneTitles NOTIFY paneTitlesChanged)
    Q_PROPERTY(bool pasteConfirmOpen READ pasteConfirmOpen NOTIFY pasteConfirmChanged)
    Q_PROPERTY(QString pastePreview READ pastePreview NOTIFY pasteConfirmChanged)
    Q_PROPERTY(int pasteLines READ pasteLines NOTIFY pasteConfirmChanged)
    Q_PROPERTY(int pasteHiddenBytes READ pasteHiddenBytes NOTIFY pasteConfirmChanged)
    Q_PROPERTY(QColor scrimColor READ scrimColor CONSTANT)
    Q_PROPERTY(bool clipboardPromptOpen READ clipboardPromptOpen NOTIFY clipboardPromptChanged)
    Q_PROPERTY(QString clipboardPromptText READ clipboardPromptText NOTIFY clipboardPromptChanged)
    Q_PROPERTY(QString clipboardPromptName READ clipboardPromptName NOTIFY clipboardPromptChanged)
    Q_PROPERTY(QVariantMap contextMenu READ contextMenu NOTIFY contextMenuChanged)
    Q_PROPERTY(QVariantMap titlePrompt READ titlePrompt NOTIFY titlePromptChanged)
    Q_PROPERTY(QVariantMap confirmPrompt READ confirmPrompt NOTIFY confirmPromptChanged)

public:
    using QObject::QObject;
    QVariantMap scriptDialog() const
    {
        return m_scriptDialog;
    }
    void setScriptDialog(const QVariantMap& value)
    {
        if (m_scriptDialog != value) {
            m_scriptDialog = value;
            Q_EMIT scriptDialogChanged();
        }
    }
    Q_INVOKABLE void answerScriptDialog(bool accepted, const QString& value)
    {
        Q_EMIT scriptDialogAnswered(accepted, value);
    }
    QString scriptStatus() const
    {
        return m_scriptStatus;
    }
    void setScriptStatus(const QString& value)
    {
        if (m_scriptStatus != value) {
            m_scriptStatus = value;
            Q_EMIT scriptStatusChanged();
        }
    }
    QVariantMap history() const
    {
        return m_history;
    }
    void setHistory(const QVariantMap& value)
    {
        if (m_history != value) {
            m_history = value;
            Q_EMIT historyChanged();
        }
    }
    Q_INVOKABLE void scrollHistory(double value)
    {
        Q_EMIT historyRequested(value);
    }
    bool searchRegex() const
    {
        return m_searchRegex;
    }
    void setSearchRegex(bool value)
    {
        if (m_searchRegex != value) {
            m_searchRegex = value;
            Q_EMIT searchRegexChanged();
        }
    }
    bool syncInput() const
    {
        return m_syncInput;
    }
    void setSyncInput(bool value)
    {
        if (m_syncInput != value) {
            m_syncInput = value;
            Q_EMIT syncInputChanged();
        }
    }
    bool readOnly() const
    {
        return m_readOnly;
    }
    void setReadOnly(bool value)
    {
        if (m_readOnly != value) {
            m_readOnly = value;
            Q_EMIT readOnlyChanged();
        }
    }
    QString keyMode() const
    {
        return m_keyMode;
    }
    void setKeyMode(const QString& value)
    {
        if (m_keyMode != value) {
            m_keyMode = value;
            Q_EMIT keyModeChanged();
        }
    }
    bool overviewShowing() const
    {
        return m_overviewShowing;
    }
    void setOverviewShowing(bool showing)
    {
        if (m_overviewShowing != showing) {
            m_overviewShowing = showing;
            Q_EMIT overviewShowingChanged();
        }
    }
    QRectF overviewArea() const
    {
        return m_overviewArea;
    }
    void setOverviewArea(const QRectF& area)
    {
        if (m_overviewArea != area) {
            m_overviewArea = area;
            Q_EMIT overviewAreaChanged();
        }
    }
    qreal badgeStrip() const
    {
        return m_badgeStrip;
    }
    void setBadgeStrip(qreal height)
    {
        if (m_badgeStrip != height) {
            m_badgeStrip = height;
            Q_EMIT badgeStripChanged();
        }
    }

    QStringList tabTitles() const
    {
        return m_tabTitles;
    }
    int currentTab() const
    {
        return m_currentTab;
    }
    int tabBarHeight() const
    {
        return m_tabBarHeight;
    }
    bool tabDropActive() const
    {
        return m_tabDropActive;
    }
    void setTabDropActive(bool value)
    {
        if (m_tabDropActive != value) {
            m_tabDropActive = value;
            Q_EMIT tabDropActiveChanged();
        }
    }
    /// Starts a system drag of tab @p index, as the tab follows the pointer
    /// outside the window.
    Q_INVOKABLE void startTabDrag(int index, qreal grabX, qreal grabY, qreal width, qreal height)
    {
        Q_EMIT tabDragRequested(index, QPointF(grabX, grabY), QSize(qRound(width), qRound(height)));
    }
    void setTabs(const QStringList& titles, int current, int barHeight);
    /// The tabs changed order. A drag in the tab bar, which counts tabs by
    /// place, stops.
    void notifyTabsMoved()
    {
        Q_EMIT tabsMoved();
    }
    /// Where the panes are, in logical pixels: the window less the tab bar
    /// and the scripts' docks.
    QRectF paneArea() const
    {
        return m_paneArea;
    }
    void setPaneArea(const QRectF& area)
    {
        if (m_paneArea != area) {
            m_paneArea = area;
            Q_EMIT paneAreaChanged();
        }
    }
    /// Per tab: { state, progress, text, priority } of its most pressing
    /// program status, or an empty map.
    QVariantList tabStatus() const
    {
        return m_tabStatus;
    }
    /// URL mode: [{ x, y (logical pixels), label, typed (characters matched) }].
    QVariantList urlHints() const
    {
        return m_urlHints;
    }
    void setUrlHints(const QVariantList& hints);
    /// Unicode input: { active, text (hex typed), preview, x, y (below the
    /// cursor), top (the cursor's top) }.
    QVariantMap unicodeInput() const
    {
        return m_unicodeInput;
    }
    void setUnicodeInput(const QVariantMap& state);
    void setTabStatus(const QVariantList& status);
    /// Per tab: { label, kind } of where its shell runs (see Pane::contextLabel).
    QVariantList tabContexts() const
    {
        return m_tabContexts;
    }
    void setTabContexts(const QVariantList& contexts)
    {
        if (contexts != m_tabContexts) {
            m_tabContexts = contexts;
            Q_EMIT tabContextsChanged();
        }
    }
    QStringList tabColors() const
    {
        return m_tabColors;
    }
    void setTabColors(const QStringList& colors)
    {
        if (colors != m_tabColors) {
            m_tabColors = colors;
            Q_EMIT tabColorsChanged();
        }
    }
    /// The badge of a window that shows an agent session: { label, color },
    /// empty for any other window.
    QVariantMap agentMarker() const
    {
        return m_agentMarker;
    }
    void setAgentMarker(const QVariantMap& marker)
    {
        if (marker != m_agentMarker) {
            m_agentMarker = marker;
            Q_EMIT agentMarkerChanged();
        }
    }

    QColor goodColor() const
    {
        return m_goodColor;
    }
    QColor warnColor() const
    {
        return m_warnColor;
    }
    QColor badColor() const
    {
        return m_badColor;
    }
    void setStatusColors(const QColor& good, const QColor& warn, const QColor& bad);

    /// [{ id: int, title: string, shortcut: string }]
    QVariantList actions() const
    {
        return m_actions;
    }
    void setActions(const QVariantList& actions);

    bool paletteOpen() const
    {
        return m_paletteOpen;
    }
    void setPaletteOpen(bool open);
    bool searchOpen() const
    {
        return m_searchOpen;
    }
    void setSearchOpen(bool open);
    QString searchStatus() const
    {
        return m_searchStatus;
    }
    void setSearchStatus(const QString& status);

    /// [{ x, y, width, height (logical pixels), title, focused, status,
    /// context, contextKind }] per split.
    QVariantList paneTitles() const
    {
        return m_paneTitles;
    }
    void setPaneTitles(const QVariantList& titles);

    bool pasteConfirmOpen() const
    {
        return m_pasteConfirmOpen;
    }
    QString pastePreview() const
    {
        return m_pastePreview;
    }
    int pasteLines() const
    {
        return m_pasteLines;
    }
    /// The bytes of the paste that the preview leaves out.
    int pasteHiddenBytes() const
    {
        return m_pasteHiddenBytes;
    }
    /// Asks whether to paste text a shell would run line by line.
    void askPaste(const QString& preview, int lines, int hiddenBytes = 0);

    /// The colour that dims the window behind a prompt.
    QColor scrimColor() const
    {
        return QColor(0, 0, 0, 0x59);
    }

    bool clipboardPromptOpen() const
    {
        return m_clipboardPromptOpen;
    }
    QString clipboardPromptText() const
    {
        return m_clipboardPromptText;
    }
    /// The program's name when it can be remembered, else empty.
    QString clipboardPromptName() const
    {
        return m_clipboardPromptName;
    }
    /// Asks whether a program may read the clipboard.
    void askClipboard(const QString& text, const QString& name);
    /// The context menu: { open, x, y (logical pixels, where it was asked
    /// for), items: [{ id, title, shortcut, enabled } or { separator: true }] }.
    QVariantMap contextMenu() const
    {
        return m_contextMenu;
    }
    bool contextMenuOpen() const
    {
        return m_contextMenu.value(QStringLiteral("open")).toBool();
    }
    void openContextMenu(const QPointF& at, const QVariantList& items);
    /// Closes the menu with nothing chosen: contextMenuDismissed.
    Q_INVOKABLE void closeContextMenu();
    /// Runs a menu item and closes the menu: menuItemActivated.
    Q_INVOKABLE void activateMenuItem(int id);

    /// Asks for a title: { open, heading, text (the current one) }.
    QVariantMap titlePrompt() const
    {
        return m_titlePrompt;
    }
    bool titlePromptOpen() const
    {
        return m_titlePrompt.value(QStringLiteral("open")).toBool();
    }
    void askTitle(const QString& heading, const QString& current);
    /// Empty returns to the program's title.
    Q_INVOKABLE void answerTitle(const QString& title);
    Q_INVOKABLE void cancelTitle();

    /// Asks to go ahead with something: { open, heading, body, accept (the button's words) }.
    QVariantMap confirmPrompt() const
    {
        return m_confirmPrompt;
    }
    bool confirmPromptOpen() const
    {
        return m_confirmPrompt.value(QStringLiteral("open")).toBool();
    }
    void askConfirm(const QString& heading, const QString& body, const QString& accept);
    Q_INVOKABLE void answerConfirm(bool accepted);

    /// True while the chrome takes keyboard input instead of the terminal.
    bool wantsKeyboard() const
    {
        return m_paletteOpen || m_searchOpen || m_pasteConfirmOpen || m_clipboardPromptOpen || contextMenuOpen()
            || titlePromptOpen() || confirmPromptOpen() || m_scriptDialog.value(QStringLiteral("open")).toBool();
    }

    Q_INVOKABLE void activateTab(int index)
    {
        Q_EMIT activateTabRequested(index);
    }
    Q_INVOKABLE void closeTab(int index)
    {
        Q_EMIT closeTabRequested(index);
    }
    Q_INVOKABLE void newTab()
    {
        Q_EMIT newTabRequested();
    }
    Q_INVOKABLE void detachTab(int index)
    {
        Q_EMIT detachTabRequested(index);
    }
    /// Moves the tab at @p from to @p to (the indexes as shown).
    Q_INVOKABLE void moveTab(int from, int to)
    {
        Q_EMIT moveTabRequested(from, to);
    }
    Q_INVOKABLE void renameTab(int index)
    {
        Q_EMIT renameTabRequested(index);
    }
    /// The tab's menu, at @p x, @p y (logical pixels).
    /// Asks the tab bar to open the menu of tab @p index below its tab: only
    /// the tab bar knows where the tab is. It answers with tabMenu().
    void requestTabMenu(int index)
    {
        Q_EMIT tabMenuKeyRequested(index);
    }
    Q_INVOKABLE void tabMenu(int index, qreal x, qreal y)
    {
        Q_EMIT tabMenuRequested(index, QPointF(x, y));
    }
    Q_INVOKABLE void runAction(int id);
    /// @p direction: 1 next, -1 previous, 0 search. A new query selects the last
    /// match in the buffer; direction 0 with the same query stays on the current match.
    Q_INVOKABLE void search(const QString& query, int direction)
    {
        Q_EMIT searchRequested(query, direction);
    }
    Q_INVOKABLE void answerPaste(bool paste);
    /// 0 deny, 1 allow once, 2 always allow this program.
    Q_INVOKABLE void answerClipboard(int answer);

Q_SIGNALS:
    void tabsChanged();
    void tabsMoved();
    void paneAreaChanged();
    void tabStatusChanged();
    void tabContextsChanged();
    void tabColorsChanged();
    void agentMarkerChanged();
    void urlHintsChanged();
    void scriptDialogChanged();
    void scriptDialogAnswered(bool accepted, const QString& value);
    void scriptStatusChanged();
    void historyChanged();
    void historyRequested(double position);
    void searchRegexChanged();
    void keyModeChanged();
    void syncInputChanged();
    void readOnlyChanged();
    void overviewShowingChanged();
    void overviewAreaChanged();
    void badgeStripChanged();
    void unicodeInputChanged();
    void clipboardPromptChanged();
    void clipboardAnswered(int answer);
    void themeChanged();
    void actionsChanged();
    void paletteOpenChanged();
    void searchOpenChanged();
    void searchStatusChanged();
    void pasteConfirmChanged();
    void paneTitlesChanged();
    void pasteAnswered(bool paste);
    void contextMenuChanged();
    void titlePromptChanged();
    void titleAnswered(const QString& title);
    void confirmPromptChanged();
    void confirmAnswered(bool accepted);
    void menuItemActivated(int id);
    /// The open menu closed, or another replaced it, with no item chosen.
    void contextMenuDismissed();

    void activateTabRequested(int index);
    void closeTabRequested(int index);
    void newTabRequested();
    void detachTabRequested(int index);
    void tabDragRequested(int index, const QPointF& grab, const QSize& size);
    void tabDropActiveChanged();
    void moveTabRequested(int from, int to);
    void renameTabRequested(int index);
    void tabMenuRequested(int index, const QPointF& at);
    void tabMenuKeyRequested(int index);
    void actionRequested(int id);
    void searchRequested(const QString& query, int direction);

private:
    /// Closes the menu with no signal of its own. False when none was open.
    bool hideContextMenu();
    QVariantMap m_scriptDialog;
    QString m_scriptStatus;
    QVariantMap m_history;
    bool m_searchRegex = false;
    QString m_keyMode;
    bool m_syncInput = false;
    bool m_readOnly = false;
    bool m_overviewShowing = false;
    QRectF m_overviewArea;
    qreal m_badgeStrip = 0;
    QStringList m_tabTitles;
    QVariantList m_tabStatus;
    QVariantList m_tabContexts;
    QStringList m_tabColors;
    QVariantMap m_agentMarker;
    QVariantList m_urlHints;
    QVariantMap m_unicodeInput;
    bool m_clipboardPromptOpen = false;
    QString m_clipboardPromptText;
    QString m_clipboardPromptName;
    QColor m_goodColor{Qt::green};
    QColor m_warnColor{Qt::yellow};
    QColor m_badColor{Qt::red};
    int m_currentTab = 0;
    int m_tabBarHeight = 0;
    bool m_tabDropActive = false;
    QRectF m_paneArea;
    QVariantList m_actions;
    bool m_paletteOpen = false;
    bool m_searchOpen = false;
    QString m_searchStatus;
    QVariantList m_paneTitles;
    bool m_pasteConfirmOpen = false;
    QString m_pastePreview;
    int m_pasteLines = 0;
    int m_pasteHiddenBytes = 0;
    QVariantMap m_contextMenu;
    QVariantMap m_titlePrompt;
    QVariantMap m_confirmPrompt;
};

} // namespace Afterglow
