// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "GraphStrikes.h"

#include <PhosphorPaths/SuiteDirectories.h>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>

namespace Afterglow {

namespace {

/// A file of strikes is small: one entry for each script.
constexpr qint64 MaxFileBytes = 1 << 20;

bool validHash(const QByteArray& hash)
{
    return hash.size() == 64 && std::all_of(hash.begin(), hash.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

} // namespace

QString GraphStrikes::defaultPath()
{
    return PhosphorPaths::appStateDir() + QStringLiteral("/graph-strikes.json");
}

QByteArray GraphStrikes::sourceHash(const QByteArray& source)
{
    return QCryptographicHash::hash(source, QCryptographicHash::Sha256).toHex();
}

QString GraphStrikes::load()
{
    m_strikes.clear();
    QFile file(m_path);
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly))
        return QStringLiteral("cannot read %1: %2").arg(m_path, file.errorString());
    if (file.size() > MaxFileBytes)
        return QStringLiteral("%1 is larger than %2 bytes").arg(m_path).arg(MaxFileBytes);
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return QStringLiteral("%1 is not a JSON object").arg(m_path);
    const QJsonObject scripts = document.object().value(QLatin1String("scripts")).toObject();
    for (auto it = scripts.begin(); it != scripts.end(); ++it) {
        const QJsonObject entry = it.value().toObject();
        Strike strike;
        strike.source = entry.value(QLatin1String("source")).toString().toLatin1();
        strike.at = QDateTime::fromString(entry.value(QLatin1String("at")).toString(), Qt::ISODate);
        // An entry that is not valid holds no strike: a source that no
        // script has would never apply.
        if (it.key().isEmpty() || !validHash(strike.source))
            continue;
        m_strikes[it.key()] = strike;
    }
    return {};
}

std::optional<GraphStrikes::Strike> GraphStrikes::strike(const QString& id, const QByteArray& source) const
{
    const auto it = m_strikes.find(id);
    if (it == m_strikes.end() || it->second.source != source)
        return std::nullopt;
    return it->second;
}

QString GraphStrikes::add(const QHash<QString, QByteArray>& sources, const QDateTime& at)
{
    if (sources.isEmpty())
        return {};
    for (auto it = sources.begin(); it != sources.end(); ++it)
        m_strikes[it.key()] = {it.value(), at.toUTC()};
    return write();
}

QString GraphStrikes::prune(const QHash<QString, QByteArray>& sources, QStringList* dropped)
{
    QStringList gone;
    for (auto it = m_strikes.begin(); it != m_strikes.end();) {
        const auto source = sources.constFind(it->first);
        if (source != sources.cend() && *source != it->second.source) {
            gone << it->first;
            it = m_strikes.erase(it);
        } else {
            ++it;
        }
    }
    if (dropped)
        *dropped = gone;
    return gone.isEmpty() ? QString() : write();
}

QString GraphStrikes::clear(QStringList* cleared)
{
    QStringList ids;
    for (const auto& [id, strike] : m_strikes)
        ids << id;
    m_strikes.clear();
    if (cleared)
        *cleared = ids;
    if (QFile file(m_path); file.exists() && !file.remove())
        return QStringLiteral("cannot remove %1: %2").arg(m_path, file.errorString());
    return {};
}

QString GraphStrikes::write() const
{
    if (m_strikes.empty()) {
        if (QFile file(m_path); file.exists() && !file.remove())
            return QStringLiteral("cannot remove %1: %2").arg(m_path, file.errorString());
        return {};
    }
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath()))
        return QStringLiteral("cannot make the folder of %1").arg(m_path);
    QJsonObject scripts;
    for (const auto& [id, strike] : m_strikes)
        scripts.insert(id,
                       QJsonObject{{QStringLiteral("source"), QString::fromLatin1(strike.source)},
                                   {QStringLiteral("at"), strike.at.toString(Qt::ISODate)}});
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly))
        return QStringLiteral("cannot write %1: %2").arg(m_path, file.errorString());
    file.write(QJsonDocument(QJsonObject{{QStringLiteral("scripts"), scripts}}).toJson());
    if (!file.commit())
        return QStringLiteral("cannot write %1: %2").arg(m_path, file.errorString());
    return {};
}

} // namespace Afterglow
