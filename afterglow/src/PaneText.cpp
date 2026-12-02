// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Pane.h"
#include "mux/MuxClient.h"

#include <AfterglowProto/Json.h>

#include <QLoggingCategory>
#include <QVariant>

#include <algorithm>

Q_DECLARE_LOGGING_CATEGORY(lcPane)

namespace Afterglow {

namespace Json = AfterglowProto::Json;

bool Pane::rowsAbsentLocked(std::uint64_t first, std::uint64_t last) const
{
    if (!m_session || m_sessionGone)
        return false;
    const AfterglowVt::Screen& screen = m_terminal.primaryScreen();
    const std::uint64_t dropped = screen.rowsDropped();
    const std::uint64_t absentEnd = dropped + screen.absentRows();
    if (last < first || last < dropped || first >= absentEnd)
        return false;
    first = std::max(first, dropped);
    last = std::min(last, absentEnd - 1);
    return !screen.rowsPresent(std::size_t(first - dropped), std::size_t(last - dropped));
}

std::optional<Pane::SessionText> Pane::sessionText(const SessionTextRead& read) const
{
    if (!m_session || m_sessionGone)
        return std::nullopt;
    Json::Object object{{"scope", read.scope},
                        {"limit", std::int64_t(std::min(read.limit, MaxText))},
                        {"ansi", read.format.ansi},
                        {"cursor", read.format.cursor},
                        {"wrap_markers", read.format.wrapMarkers},
                        {"keep_end", read.format.keepEnd}};
    const std::string_view scope = read.scope;
    if (scope == "since") {
        object.emplace_back("row", std::int64_t(read.since.row));
        object.emplace_back("col", std::int64_t(read.since.col));
    } else if (scope == "region") {
        object.emplace_back("region", std::int64_t(read.region));
    } else if (scope == "selection") {
        const auto place = [](AfterglowVt::SelectionPoint point) {
            return Json::Array{std::int64_t(point.row), std::int64_t(point.col)};
        };
        object.emplace_back("anchor", place(read.selection.anchor));
        object.emplace_back("head", place(read.selection.head));
        object.emplace_back("mode", std::int64_t(read.selection.mode));
    }
    QString error;
    const auto answer = m_session->paneText(m_sessionPane, std::move(object), &error);
    const Json::Value* text = answer && answer->isObject() ? answer->find("text") : nullptr;
    if (!text || !text->isString()) {
        qCDebug(lcPane) << "the daemon did not read the rows that the window does not keep:" << error;
        return std::nullopt;
    }
    const auto flag = [&answer](const char* key) {
        const Json::Value* value = answer->find(key);
        return value && value->isBool() && value->toBool();
    };
    const Json::Value* available = answer->find("available");
    return SessionText{text->toString(), flag("truncated"), flag("trimmed"), flag("stale"),
                       !available || !available->isBool() || available->toBool()};
}

QVariantMap Pane::readSelection(std::size_t limit) const
{
    // The rows that the selection names as the program has them now.
    refreshSession();
    bool available = false;
    bool truncated = false;
    std::string text;
    std::optional<SessionTextRead> remote;
    {
        std::lock_guard lock(m_mutex);
        available = selectionShown();
        // ScriptHost::MaxReadTextBytes checks the effect first: this only
        // bounds a direct caller.
        if (available && !m_selectionOnAltScreen
            && rowsAbsentLocked(selectionRowsLocked().first, selectionRowsLocked().second)) {
            remote.emplace();
            remote->scope = "selection";
            remote->limit = std::min(limit, MaxText);
            remote->selection = m_selection;
        } else if (available) {
            text = m_selection.text(m_terminal.screen(), m_terminal.options().wordBoundaries, std::min(limit, MaxText),
                                    &truncated);
        }
    }
    if (remote) {
        if (auto read = sessionText(*remote)) {
            text = std::move(read->text);
            truncated = read->truncated;
        } else {
            // The text that the window has, with blank rows.
            std::lock_guard lock(m_mutex);
            text = m_selection.text(m_terminal.screen(), m_terminal.options().wordBoundaries, std::min(limit, MaxText),
                                    &truncated);
        }
    }
    // Converted after the lock: the reader thread waits on it.
    return {{QStringLiteral("text"), QString::fromStdString(text)},
            {QStringLiteral("available"), available},
            {QStringLiteral("truncated"), truncated}};
}

bool Pane::regionArrivingLocked(std::uint64_t id) const
{
    if (!m_session)
        return false;
    for (const AfterglowVt::SemanticRegion& region : m_terminal.semanticRegions()) {
        if (region.id == id)
            return regionArrivingLocked(region);
    }
    return false;
}

bool Pane::regionArrivingLocked(const AfterglowVt::SemanticRegion& region) const
{
    // Its rows by their stable ids, as lastOutputArrivingLocked() checks
    // those of the last output.
    return rowsArrivingLocked(region.start.row, std::max(region.start.row, region.end.row));
}

bool Pane::regionArriving(std::uint64_t id) const
{
    std::lock_guard lock(m_mutex);
    return regionArrivingLocked(id);
}

QVariantMap Pane::semanticRegions() const
{
    // Whether a region is available depends on the rows that came.
    refreshSession();
    std::vector<AfterglowVt::SemanticRegion> found;
    std::vector<bool> arriving;
    {
        std::lock_guard lock(m_mutex);
        found = m_terminal.semanticRegions();
        arriving.reserve(found.size());
        for (const auto& region : found)
            arriving.push_back(regionArrivingLocked(region));
    }
    // The maps are made after the lock: the reader thread waits on it.
    QVariantList regions;
    for (std::size_t i = 0; i < found.size(); ++i) {
        const AfterglowVt::SemanticRegion& region = found[i];
        const auto position = [](const auto& point) {
            return QVariantMap{{QStringLiteral("row"), QString::number(point.row)}, {QStringLiteral("col"), point.col}};
        };
        QString kind;
        switch (region.kind) {
        case AfterglowVt::SemanticZoneKind::Prompt:
            kind = QStringLiteral("prompt");
            break;
        case AfterglowVt::SemanticZoneKind::Input:
            kind = QStringLiteral("input");
            break;
        case AfterglowVt::SemanticZoneKind::Output:
            kind = QStringLiteral("output");
            break;
        }
        QVariantMap value{{QStringLiteral("id"), QString::number(region.id)},
                          {QStringLiteral("kind"), kind},
                          {QStringLiteral("start"), position(region.start)},
                          {QStringLiteral("finish"), position(region.end)},
                          {QStringLiteral("open"), region.open},
                          {QStringLiteral("start_trimmed"), region.startTrimmed},
                          {QStringLiteral("available"), region.available && !arriving[i]}};
        if (region.exitCode)
            value.insert(QStringLiteral("exit_code"), *region.exitCode);
        regions.append(value);
    }
    return {{QStringLiteral("regions"), regions}};
}

QString Pane::regionText(std::uint64_t id, const AfterglowVt::TextFormat& format) const
{
    refreshSession();
    RegionRead read;
    {
        std::lock_guard lock(m_mutex);
        read = readRegionLocked(id, MaxText, format);
    }
    finishRegionRead(read, id, MaxText, format);
    // Converted after the lock: the reader thread waits on it.
    return read.text ? QString::fromStdString(*read.text) : QString();
}

Pane::RegionRead Pane::readRegionLocked(std::uint64_t id, std::size_t limit,
                                        const AfterglowVt::TextFormat& format) const
{
    RegionRead read;
    // Rows on their way are blank places in the text: it is not the
    // program's yet.
    if (regionArrivingLocked(id)) {
        read.arriving = true;
        return read;
    }
    for (const AfterglowVt::SemanticRegion& region : m_terminal.semanticRegions()) {
        if (region.id == id && rowsAbsentLocked(region.start.row, std::max(region.start.row, region.end.row))) {
            read.absent = true;
            return read;
        }
    }
    read.text = m_terminal.semanticRegionText(id, limit, &read.truncated, format);
    return read;
}

void Pane::finishRegionRead(RegionRead& read, std::uint64_t id, std::size_t limit,
                            const AfterglowVt::TextFormat& format) const
{
    if (!read.absent)
        return;
    read.absent = false;
    SessionTextRead what;
    what.scope = "region";
    what.format = format;
    what.limit = limit;
    what.region = id;
    if (auto text = sessionText(what)) {
        // A region that the session no longer has is not available.
        if (text->available)
            read.text = std::move(text->text);
        read.truncated = text->truncated;
        return;
    }
    // The text that the window has, with blank rows.
    std::lock_guard lock(m_mutex);
    read.text = m_terminal.semanticRegionText(id, limit, &read.truncated, format);
}

QVariantMap Pane::regionResult(RegionRead read)
{
    return {{QStringLiteral("text"), read.text ? QString::fromStdString(*read.text) : QString()},
            {QStringLiteral("available"), read.text.has_value()},
            {QStringLiteral("truncated"), read.truncated}};
}

QVariantMap Pane::readRegion(std::uint64_t id, std::size_t limit) const
{
    refreshSession();
    RegionRead read;
    {
        // Scripts and control check the limit first (1 MiB); the pager of an
        // output takes Terminal.pagerOutputLimit.
        std::lock_guard lock(m_mutex);
        read = readRegionLocked(id, limit, {});
    }
    finishRegionRead(read, id, limit, {});
    // Converted after the lock: the text can be many megabytes.
    return regionResult(std::move(read));
}

QVariantMap Pane::readOutputRegion(OutputRegion which, std::size_t limit, const AfterglowVt::TextFormat& format,
                                   bool* arriving) const
{
    // One refresh and one lock for the lookup and the read: the answer to a
    // refresh of a pane that the user cannot see makes it held again, and a
    // second read would ask the daemon again.
    refreshSession();
    RegionRead read;
    std::uint64_t regionId = 0;
    {
        std::lock_guard lock(m_mutex);
        std::optional<std::uint64_t> id;
        if (which == OutputRegion::LastVisited) {
            id = m_lastVisitedOutput;
        } else if (!m_terminal.modes().altScreen) {
            const AfterglowVt::Screen& scr = m_terminal.screen();
            const std::uint64_t top = scr.rowsDropped() + scr.viewportTop();
            id = m_terminal.firstCommandOutputIn(top, top + std::uint64_t(std::max(1, scr.rows())) - 1);
        }
        if (id) {
            read = readRegionLocked(*id, limit, format);
            regionId = *id;
        }
    }
    finishRegionRead(read, regionId, limit, format);
    if (arriving)
        *arriving = read.arriving;
    return regionResult(std::move(read));
}

} // namespace Afterglow
