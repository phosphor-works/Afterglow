// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ChromeController.h"

namespace Afterglow {

void ChromeController::setTabs(const QStringList& titles, int current, int barHeight)
{
    if (titles == m_tabTitles && current == m_currentTab && barHeight == m_tabBarHeight) {
        return;
    }
    m_tabTitles = titles;
    m_currentTab = current;
    m_tabBarHeight = barHeight;
    Q_EMIT tabsChanged();
}

void ChromeController::setUrlHints(const QVariantList& hints)
{
    if (hints == m_urlHints) {
        return;
    }
    m_urlHints = hints;
    Q_EMIT urlHintsChanged();
}

void ChromeController::setUnicodeInput(const QVariantMap& state)
{
    if (state == m_unicodeInput) {
        return;
    }
    m_unicodeInput = state;
    Q_EMIT unicodeInputChanged();
}

void ChromeController::setTabStatus(const QVariantList& status)
{
    if (status == m_tabStatus) {
        return;
    }
    m_tabStatus = status;
    Q_EMIT tabStatusChanged();
}

void ChromeController::setStatusColors(const QColor& good, const QColor& warn, const QColor& bad)
{
    if (good == m_goodColor && warn == m_warnColor && bad == m_badColor) {
        return;
    }
    m_goodColor = good;
    m_warnColor = warn;
    m_badColor = bad;
    Q_EMIT themeChanged();
}

void ChromeController::setActions(const QVariantList& actions)
{
    if (actions == m_actions) {
        return;
    }
    m_actions = actions;
    Q_EMIT actionsChanged();
}

void ChromeController::setPaletteOpen(bool open)
{
    if (open == m_paletteOpen) {
        return;
    }
    m_paletteOpen = open;
    if (open && m_searchOpen) {
        m_searchOpen = false;
        Q_EMIT searchOpenChanged();
    }
    Q_EMIT paletteOpenChanged();
}

void ChromeController::setSearchOpen(bool open)
{
    if (open == m_searchOpen) {
        return;
    }
    m_searchOpen = open;
    if (open && m_paletteOpen) {
        m_paletteOpen = false;
        Q_EMIT paletteOpenChanged();
    }
    Q_EMIT searchOpenChanged();
}

void ChromeController::setSearchStatus(const QString& status)
{
    if (status == m_searchStatus) {
        return;
    }
    m_searchStatus = status;
    Q_EMIT searchStatusChanged();
}

void ChromeController::setPaneTitles(const QVariantList& titles)
{
    if (titles == m_paneTitles) {
        return;
    }
    m_paneTitles = titles;
    Q_EMIT paneTitlesChanged();
}

void ChromeController::askPaste(const QString& preview, int lines, int hiddenBytes)
{
    m_pasteConfirmOpen = true;
    m_pastePreview = preview;
    m_pasteLines = lines;
    m_pasteHiddenBytes = hiddenBytes;
    Q_EMIT pasteConfirmChanged();
}

void ChromeController::askClipboard(const QString& text, const QString& name)
{
    m_clipboardPromptOpen = true;
    m_clipboardPromptText = text;
    m_clipboardPromptName = name;
    Q_EMIT clipboardPromptChanged();
}

void ChromeController::answerClipboard(int answer)
{
    if (!m_clipboardPromptOpen) {
        return;
    }
    m_clipboardPromptOpen = false;
    Q_EMIT clipboardPromptChanged();
    Q_EMIT clipboardAnswered(answer);
}

void ChromeController::answerPaste(bool paste)
{
    if (!m_pasteConfirmOpen) {
        return;
    }
    m_pasteConfirmOpen = false;
    Q_EMIT pasteConfirmChanged();
    Q_EMIT pasteAnswered(paste);
}

void ChromeController::runAction(int id)
{
    setPaletteOpen(false);
    Q_EMIT actionRequested(id);
}

void ChromeController::openContextMenu(const QPointF& at, const QVariantList& items)
{
    // The menu that this one replaces closes with nothing chosen.
    if (contextMenuOpen())
        Q_EMIT contextMenuDismissed();
    m_contextMenu = {{QStringLiteral("open"), true},
                     {QStringLiteral("x"), at.x()},
                     {QStringLiteral("y"), at.y()},
                     {QStringLiteral("items"), items}};
    Q_EMIT contextMenuChanged();
}

void ChromeController::closeContextMenu()
{
    if (hideContextMenu())
        Q_EMIT contextMenuDismissed();
}

bool ChromeController::hideContextMenu()
{
    if (!contextMenuOpen()) {
        return false;
    }
    m_contextMenu.insert(QStringLiteral("open"), false);
    Q_EMIT contextMenuChanged();
    return true;
}

void ChromeController::activateMenuItem(int id)
{
    hideContextMenu();
    Q_EMIT menuItemActivated(id);
}

void ChromeController::askTitle(const QString& heading, const QString& current)
{
    m_titlePrompt = {{QStringLiteral("open"), true},
                     {QStringLiteral("heading"), heading},
                     {QStringLiteral("text"), current}};
    Q_EMIT titlePromptChanged();
}

void ChromeController::answerTitle(const QString& title)
{
    if (!titlePromptOpen()) {
        return;
    }
    m_titlePrompt.insert(QStringLiteral("open"), false);
    Q_EMIT titlePromptChanged();
    Q_EMIT titleAnswered(title.trimmed());
}

void ChromeController::cancelTitle()
{
    if (!titlePromptOpen()) {
        return;
    }
    m_titlePrompt.insert(QStringLiteral("open"), false);
    Q_EMIT titlePromptChanged();
}

void ChromeController::askConfirm(const QString& heading, const QString& body, const QString& accept)
{
    m_confirmPrompt = {{QStringLiteral("open"), true},
                       {QStringLiteral("heading"), heading},
                       {QStringLiteral("body"), body},
                       {QStringLiteral("accept"), accept}};
    Q_EMIT confirmPromptChanged();
}

void ChromeController::answerConfirm(bool accepted)
{
    if (!confirmPromptOpen()) {
        return;
    }
    m_confirmPrompt.insert(QStringLiteral("open"), false);
    Q_EMIT confirmPromptChanged();
    Q_EMIT confirmAnswered(accepted);
}

} // namespace Afterglow
