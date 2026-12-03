// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "Keybinds.h"

namespace Afterglow {
/// Immutable bindings; each window owns an independent State.
class KeyModes
{
public:
    /// QKeySequence holds no more keys than this.
    static constexpr int MaxSequenceKeys = 4;
    /// The defaults of Keybinds.sequenceTimeout and Keybinds.tableTimeout, in milliseconds.
    static constexpr int DefaultSequenceTimeout = 1000;
    static constexpr int DefaultTableTimeout = 5000;
    struct State
    {
        QList<int> prefix;
        QString table;
        qint64 prefixDeadline = 0; ///< when a pending prefix times out
        qint64 tableDeadline = 0; ///< when an idle table is left
        qint64 deadline = 0; ///< the earlier of the two that apply: when expire() next has work
        bool active() const
        {
            return !prefix.isEmpty() || !table.isEmpty();
        }
        QString label() const;
    };
    struct Result
    {
        bool consumed = false;
        QString target;
    };
    /// Timeouts arrive already clamped by the schema.
    static KeyModes fromConfig(const QVariantMap& bindings, const QVariantMap& tables, const QString& leader,
                               int sequenceTimeout, int tableTimeout, const Keybinds& singles, QStringList* errors);
    /// @p base is the unshifted key on the active layout (bindingBaseKey),
    /// as for Keybinds::combinations.
    Result press(const QKeyEvent* event, State& state, qint64 now, char32_t base = 0) const;
    /// Drops a prefix that timed out, and leaves a table that stayed idle too long.
    static void expire(State& state, qint64 now);
    /// Keybinds.leader in QKeySequence::PortableText, or empty when it is
    /// unset or does not work (fromConfig() reports why).
    QString leader() const
    {
        return m_leader;
    }
    /// The root sequences bound to @p target ("new_tab", "script:a.b"), for
    /// menus and the palette, in the order the config lists them. NativeText.
    QStringList bindingsOf(const QString& target) const;
    /// The chords of each bound script command ("<script id>.<command>"):
    /// its root sequences in binding order, then the keys that open its key
    /// table, through the tables that open that table, followed by its keys
    /// in the table. Each key is in QKeySequence::PortableText, with ", "
    /// between keys. A table that several paths open gives the shortest ones,
    /// MaxTableChords at most: each chord of a table that several keys open
    /// gives one chord to each table that it opens, so the count multiplies
    /// at each level.
    QHash<QString, QStringList> scriptBindings() const;
    static constexpr int MaxTableChords = 8;
    bool operator==(const KeyModes&) const = default;

private:
    struct Binding
    {
        QList<int> keys;
        QString target;
        bool operator==(const Binding&) const = default;
    };
    /// The bindings of table @p name, the root's for an empty name, without a copy.
    const QList<Binding>& table(const QString& name) const;
    QHash<QString, QList<Binding>> m_tables;
    QString m_leader;
    int m_sequenceTimeout = DefaultSequenceTimeout;
    int m_tableTimeout = DefaultTableTimeout;
};
}
