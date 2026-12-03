// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "KeyModes.h"
#include <QKeyEvent>
#include <QKeySequence>
#include <algorithm>
#include <optional>

namespace Afterglow {
namespace {
/// Keys in @p text as QKeySequence::fromString splits them, without its limit
/// of four, so a longer sequence is reported instead of cut short. A comma is
/// a key when it ends the text or follows "+" ("Ctrl+,").
int keyCount(QString text)
{
    int n = 0;
    while (!text.isEmpty()) {
        qsizetype p = text.indexOf(QLatin1Char(','));
        if (p != -1) {
            if (p == text.size() - 1) {
                p = -1;
            } else {
                if (text.at(p + 1) == QLatin1Char(','))
                    ++p;
                if (p + 1 < text.size() && text.at(p + 1) == QLatin1Char(' '))
                    ++p;
            }
        }
        text = p == -1 ? QString() : text.mid(p + 1);
        ++n;
    }
    return n;
}

/// Presses that only change modifiers or the level: they neither advance nor cancel a mode.
bool modifierOnly(int key)
{
    switch (key) {
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Alt:
    case Qt::Key_Meta:
    case Qt::Key_AltGr:
    case Qt::Key_Super_L:
    case Qt::Key_Super_R:
    case Qt::Key_Hyper_L:
    case Qt::Key_Hyper_R:
    case Qt::Key_CapsLock:
    case Qt::Key_NumLock:
    case Qt::Key_ScrollLock:
        return true;
    default:
        return false;
    }
}

/// The keys of @p text as bindings match them, with the modifiers of
/// Keybinds::combinations so that keypad keys match. Nothing when a key does
/// not parse. @p firstUnknown: the first key does not parse, which
/// Keybinds::fromMap reports for a root binding.
std::optional<QList<int>> sequenceKeys(const QString& text, bool* firstUnknown = nullptr)
{
    const QKeySequence sequence = QKeySequence::fromString(text, QKeySequence::PortableText);
    if (firstUnknown)
        *firstUnknown = sequence.isEmpty() || sequence[0].key() == Qt::Key_unknown;
    if (sequence.isEmpty())
        return std::nullopt;
    QList<int> keys;
    for (int i = 0; i < sequence.count(); ++i) {
        if (sequence[i].key() == Qt::Key_unknown || sequence[i].key() == 0)
            return std::nullopt;
        keys << QKeyCombination(sequence[i].keyboardModifiers() & Keybinds::RelevantMods, sequence[i].key())
                    .toCombined();
    }
    return keys;
}

/// @p keys as text, one key after the other with ", " between them. Unlike a
/// QKeySequence, it can hold more than four keys: the chord of a nested
/// key table.
QString keysText(const QList<int>& keys, QKeySequence::SequenceFormat format)
{
    QStringList parts;
    for (int key : keys)
        parts << QKeySequence(key).toString(format);
    return parts.join(QStringLiteral(", "));
}

void arm(KeyModes::State& state)
{
    if (!state.active()) {
        state = {};
    } else if (state.prefix.isEmpty()) {
        state.deadline = state.tableDeadline;
    } else {
        state.deadline =
            state.table.isEmpty() ? state.prefixDeadline : std::min(state.prefixDeadline, state.tableDeadline);
    }
}
} // namespace

QString KeyModes::State::label() const
{
    const QString keys = keysText(prefix, QKeySequence::NativeText);
    return table.isEmpty() ? keys : table + (keys.isEmpty() ? QString() : QStringLiteral(": ") + keys);
}

KeyModes KeyModes::fromConfig(const QVariantMap& bindings, const QVariantMap& tables, const QString& leader,
                              int sequenceTimeout, int tableTimeout, const Keybinds& singles, QStringList* errors)
{
    KeyModes result;
    result.m_sequenceTimeout = sequenceTimeout;
    result.m_tableTimeout = tableTimeout;
    auto error = [&](const QString& text) {
        if (errors)
            errors->append(text);
    };
    // Checked once: a leader that does not work is one problem, not one for
    // each binding that uses it, and those bindings bind nothing.
    const QString leaderText = leader.trimmed();
    bool leaderValid = false;
    if (!leaderText.isEmpty()) {
        const auto keys = keyCount(leaderText) <= MaxSequenceKeys ? sequenceKeys(leaderText) : std::nullopt;
        if (!keys) {
            error(QStringLiteral("leader \"%1\" is not a sequence of 1 to %2 keys. The bindings that use Leader "
                                 "bind nothing")
                      .arg(leaderText)
                      .arg(MaxSequenceKeys));
        } else if (singles.isBound(keys->front())) {
            error(QStringLiteral("leader \"%1\" starts with a key that has a single-key binding. Unbind it first. "
                                 "The bindings that use Leader bind nothing")
                      .arg(leaderText));
        } else {
            leaderValid = true;
            result.m_leader = keysText(*keys, QKeySequence::PortableText);
        }
    }
    QStringList actions;
    for (Action a : Keybinds::allActions())
        actions << Keybinds::token(a);
    auto add = [&](const QString& name, const QVariantMap& map) {
        // Keybinds::fromMap reads the root map too and reports its unknown
        // actions, bad text escapes and unparsable first keys; say them once.
        const bool root = name.isEmpty();
        auto& out = result.m_tables[name];
        for (auto it = map.begin(); it != map.end(); ++it) {
            const QString target = it.key();
            const bool tableAction = target.startsWith(Keybinds::TablePrefix);
            const bool pop = target == Keybinds::PopKeyTable;
            if (!actions.contains(target) && !target.startsWith(Keybinds::ScriptPrefix)
                && !target.startsWith(Keybinds::TextPrefix) && !tableAction && !pop) {
                if (!root)
                    error(QStringLiteral("unknown key-table action %1").arg(target));
                continue;
            }
            if (target.startsWith(Keybinds::ScriptPrefix) && !Keybinds::isScriptTarget(target)) {
                // Keybinds::fromMap reports the root's.
                if (!root)
                    error(
                        QStringLiteral("\"%1\" names no script command. Use script:<script id>.<command>").arg(target));
                continue;
            }
            if (root && pop) {
                // Outside a table it would only swallow its key.
                error(QStringLiteral("%1 works only inside a key table").arg(Keybinds::PopKeyTable));
                continue;
            }
            if (tableAction && !tables.contains(target.mid(Keybinds::TablePrefix.size()))) {
                error(QStringLiteral("unknown key table %1").arg(target.mid(Keybinds::TablePrefix.size())));
                continue;
            }
            if (target.startsWith(Keybinds::TextPrefix)
                && Keybinds::unescape(target.mid(Keybinds::TextPrefix.size())).isEmpty()) {
                if (!root)
                    error(QStringLiteral("invalid text binding %1").arg(target));
                continue;
            }
            QStringList sequences;
            if (it.value().typeId() == QMetaType::QString) {
                sequences << it.value().toString();
            } else if (it.value().typeId() == QMetaType::QVariantList
                       || it.value().typeId() == QMetaType::QStringList) {
                for (const QVariant& v : it.value().toList()) {
                    if (v.typeId() == QMetaType::QString)
                        sequences << v.toString();
                    else if (!root || tableAction)
                        error(QStringLiteral("binding for %1 must be a key string or a list of them").arg(target));
                }
            } else if (!root || tableAction) {
                error(QStringLiteral("binding for %1 must be a key string or a list of them").arg(target));
            }
            for (QString text : std::as_const(sequences)) {
                text = text.trimmed();
                if (text.isEmpty())
                    continue;
                const bool leaderUsed = Keybinds::usesLeader(text);
                if (leaderUsed) {
                    if (leaderText.isEmpty()) {
                        error(QStringLiteral("Leader used without Keybinds.leader"));
                        continue;
                    }
                    // The leader's own problem says it once.
                    if (!leaderValid)
                        continue;
                    // Only a leading Leader token is substituted.
                    text.replace(0, 6, result.m_leader);
                }
                if (keyCount(text) > MaxSequenceKeys) {
                    error(QStringLiteral("%1 has more than %2 keys").arg(text).arg(MaxSequenceKeys));
                    continue;
                }
                bool firstUnknown = false;
                const auto keys = sequenceKeys(text, &firstUnknown);
                if (!keys) {
                    if (!(root && !leaderUsed && firstUnknown))
                        error(QStringLiteral("invalid key sequence %1").arg(text));
                    continue;
                }
                const Binding binding{*keys, target};
                // Root single keys are Keybinds' own, except a bare Leader and table entries.
                if (root && binding.keys.size() == 1 && !tableAction && !leaderUsed)
                    continue;
                if (root && singles.isBound(binding.keys.front())) {
                    error(QStringLiteral("sequence %1 conflicts with an existing single-key binding. Unbind it first")
                              .arg(text));
                    continue;
                }
                bool conflict = false;
                for (const auto& previous : out) {
                    const auto n = std::min(previous.keys.size(), binding.keys.size());
                    if (std::equal(previous.keys.begin(), previous.keys.begin() + n, binding.keys.begin()))
                        conflict = true;
                }
                if (conflict) {
                    error(QStringLiteral("ambiguous key sequence %1 in table %2").arg(text, name));
                    continue;
                }
                out << binding;
            }
        }
    };
    add({}, bindings);
    for (auto it = tables.begin(); it != tables.end(); ++it) {
        if (it.key().isEmpty() || it.value().typeId() != QMetaType::QVariantMap) {
            error(QStringLiteral("key tables require a nonempty name and an action map"));
        } else
            add(it.key(), it.value().toMap());
    }
    return result;
}

void KeyModes::expire(State& state, qint64 now)
{
    // A table outlives a prefix that timed out inside it.
    if (!state.prefix.isEmpty() && now >= state.prefixDeadline)
        state.prefix.clear();
    if (!state.table.isEmpty() && now >= state.tableDeadline)
        state = {};
    arm(state);
}

KeyModes::Result KeyModes::press(const QKeyEvent* event, State& state, qint64 now, char32_t base) const
{
    expire(state, now);
    if (modifierOnly(event->key()))
        return {state.active(), {}};
    if (event->isAutoRepeat() && !state.prefix.isEmpty())
        return {true, {}};
    const auto combinations = Keybinds::combinations(event, base);
    // On mismatch discard the prefix/table and reconsider only this key at root.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto entries = m_tables.constFind(state.table);
        if (entries != m_tables.constEnd()) {
            for (int key : combinations) {
                QList<int> prefix = state.prefix;
                prefix << key;
                for (const auto& binding : *entries) {
                    if (binding.keys.size() < prefix.size()
                        || !std::equal(prefix.begin(), prefix.end(), binding.keys.begin()))
                        continue;
                    if (!state.table.isEmpty())
                        state.tableDeadline = now + m_tableTimeout;
                    if (binding.keys.size() > prefix.size()) {
                        state.prefix = prefix;
                        state.prefixDeadline = now + m_sequenceTimeout;
                        arm(state);
                        return {true, {}};
                    }
                    state.prefix.clear();
                    if (binding.target.startsWith(Keybinds::TablePrefix)) {
                        state.table = binding.target.mid(Keybinds::TablePrefix.size());
                        state.tableDeadline = now + m_tableTimeout;
                        arm(state);
                        return {true, {}};
                    }
                    // Leaves every table, not one level.
                    if (binding.target == Keybinds::PopKeyTable) {
                        state = {};
                        return {true, {}};
                    }
                    arm(state);
                    return {true, binding.target};
                }
            }
        }
        if (!state.active())
            break;
        // Checked after the table, so a table can bind Escape itself.
        if (event->key() == Qt::Key_Escape) {
            state = {};
            return {true, {}};
        }
        // Holding the key that entered a table must not type it.
        if (event->isAutoRepeat())
            return {true, {}};
        state = {};
    }
    return {};
}

const QList<KeyModes::Binding>& KeyModes::table(const QString& name) const
{
    static const QList<Binding> none;
    const auto it = m_tables.constFind(name);
    return it == m_tables.constEnd() ? none : *it;
}

QStringList KeyModes::bindingsOf(const QString& target) const
{
    QStringList out;
    for (const auto& binding : table(QString())) {
        if (binding.target == target)
            out << keysText(binding.keys, QKeySequence::NativeText);
    }
    return out;
}

QHash<QString, QStringList> KeyModes::scriptBindings() const
{
    QHash<QString, QStringList> out;
    auto record = [&out](const QString& target, const QString& keys) {
        if (!target.startsWith(Keybinds::ScriptPrefix))
            return;
        auto& list = out[target.mid(Keybinds::ScriptPrefix.size())];
        if (!list.contains(keys))
            list.append(keys);
    };
    const QList<Binding>& root = table(QString());
    for (const auto& binding : root)
        record(binding.target, keysText(binding.keys, QKeySequence::PortableText));
    // The chords that open each table, the shortest first: level by level
    // from the root, each table at the first level that reaches it, so a
    // table that opens another one ends.
    QStringList order; ///< tables in the order that they were reached
    QHash<QString, QStringList> chords;
    auto reach = [&](const QString& from, const QList<Binding>& bindings, QHash<QString, QStringList>& found,
                     QStringList& next) {
        for (const auto& binding : bindings) {
            if (!binding.target.startsWith(Keybinds::TablePrefix))
                continue;
            const QString name = binding.target.mid(Keybinds::TablePrefix.size());
            if (chords.contains(name))
                continue;
            const QString keys = keysText(binding.keys, QKeySequence::PortableText);
            const QStringList prefixes = from.isNull() ? QStringList{QString()} : chords.value(from);
            if (!found.contains(name))
                next << name;
            QStringList& chordsOfName = found[name];
            for (const QString& prefix : prefixes) {
                if (chordsOfName.size() >= MaxTableChords)
                    break;
                const QString chord = prefix.isEmpty() ? keys : prefix + QStringLiteral(", ") + keys;
                if (!chordsOfName.contains(chord))
                    chordsOfName << chord;
            }
        }
    };
    QHash<QString, QStringList> found;
    QStringList level;
    reach(QString(), root, found, level);
    while (!level.isEmpty()) {
        for (const QString& name : std::as_const(level))
            chords.insert(name, found.value(name));
        order << level;
        QHash<QString, QStringList> deeper;
        QStringList next;
        for (const QString& name : std::as_const(level))
            reach(name, table(name), deeper, next);
        found = std::move(deeper);
        level = std::move(next);
    }
    for (const QString& name : std::as_const(order)) {
        for (const auto& entry : table(name)) {
            const QString keys = keysText(entry.keys, QKeySequence::PortableText);
            for (const QString& chord : chords.value(name))
                record(entry.target, chord + QStringLiteral(", ") + keys);
        }
    }
    return out;
}
}
