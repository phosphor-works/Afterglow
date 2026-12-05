// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QString>
#include <QStringList>

#include <map>
#include <optional>

namespace Afterglow {

/// The strikes of scripts whose render graphs ran when the GPU device was
/// lost (section 9.4 of the render graph RFC). A shader that does not end
/// hangs the GPU until the driver resets it, and Afterglow does not recover a
/// lost device, so the strikes stay across a restart in a file:
/// $XDG_STATE_HOME/phosphor-works/afterglow/graph-strikes.json. A script with
/// a strike cannot make graphs. The strike is for the script, with the hash of
/// its source, not for a shader: a script that makes new code each time cannot
/// go around it. It goes when the source changes, or with clear().
class GraphStrikes
{
public:
    /// The file in the state directory of Afterglow.
    static QString defaultPath();
    /// The hash of a script's source that a strike keeps: SHA-256, in hex.
    static QByteArray sourceHash(const QByteArray& source);

    explicit GraphStrikes(QString path = defaultPath())
        : m_path(std::move(path))
    {
    }
    const QString& path() const noexcept
    {
        return m_path;
    }

    struct Strike
    {
        QByteArray source; ///< sourceHash() of the script when it got the strike
        QDateTime at; ///< UTC
        bool operator==(const Strike&) const = default;
    };
    /// Reads the file. A file that does not exist holds no strikes. A file
    /// that is not valid holds none either: the error says why.
    QString load();
    const std::map<QString, Strike>& strikes() const noexcept
    {
        return m_strikes;
    }
    /// The strike of script @p id whose source has the hash @p source now.
    /// A strike for another source does not apply.
    std::optional<Strike> strike(const QString& id, const QByteArray& source) const;
    /// Gives each script of @p sources (ID to sourceHash()) a strike at @p at,
    /// and writes the file. Returns the error of the write.
    QString add(const QHash<QString, QByteArray>& sources, const QDateTime& at);
    /// Drops the strikes of the scripts of @p sources whose source changed,
    /// and writes the file when it dropped one. The strikes of scripts that
    /// @p sources does not name stay: such a script can load again unchanged.
    QString prune(const QHash<QString, QByteArray>& sources, QStringList* dropped = nullptr);
    /// Removes every strike, and the file. @p cleared gets the IDs that had one.
    QString clear(QStringList* cleared = nullptr);

private:
    QString write() const;

    QString m_path;
    std::map<QString, Strike> m_strikes;
};

} // namespace Afterglow
