// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "TerminalWindow.h"
#include "KeyMapping.h"
#include "ProjectStore.h"
#include "chrome/ChromeController.h"
#include "app/NotificationCenter.h"
#include "scripting/PackageCatalog.h"
#include "scripting/ScriptHost.h"
#include "shaders/ShaderRefs.h"
#include <AfterglowRender/GpuDevice.h>
#include <QKeyEvent>
#include <QPointer>
#include <QKeySequence>
#include <PhosphorShaders/BaseUniforms.h>
#include <algorithm>
#include <cmath>

namespace Afterglow {
namespace {
/// The menu ids of the rows of a script menu: above those of the window's
/// own menus.
constexpr int ScriptMenuBase = 50000;

/// The rows of a script menu, which ScriptHost checked, as ContextMenu.qml
/// reads them. Each row to choose gets the next menu id, and its id and
/// title go to @p chosen at that index.
QVariantList scriptMenuRows(const QVariantList& items, QVariantList& chosen)
{
    QVariantList rows;
    for (const QVariant& value : items) {
        QVariantMap row = value.toMap();
        if (row.contains(QStringLiteral("items"))) {
            row.insert(QStringLiteral("items"), scriptMenuRows(row.value(QStringLiteral("items")).toList(), chosen));
        } else if (!row.value(QStringLiteral("separator")).toBool()) {
            chosen.append(QVariantMap{{QStringLiteral("id"), row.value(QStringLiteral("id"))},
                                      {QStringLiteral("title"), row.value(QStringLiteral("title"))}});
            row.insert(QStringLiteral("id"), ScriptMenuBase + int(chosen.size()) - 1);
        }
        rows.append(row);
    }
    return rows;
}
} // namespace

QString TerminalWindow::openScriptMenu(const QString& owner, Pane* pane, const QVariantMap& effect, ScriptReply reply)
{
    const int tab = tabOf(pane);
    if (tab < 0)
        return QStringLiteral("Pane closed");
    // As the tab menu: not over a prompt or the palette, and an open menu
    // gives way.
    if (m_scriptDialog || m_controller->confirmPromptOpen() || m_controller->titlePromptOpen()
        || m_controller->pasteConfirmOpen() || m_controller->clipboardPromptOpen() || m_controller->paletteOpen())
        return QStringLiteral("A prompt or the palette is open");
    QPointF at;
    if (effect.value(QStringLiteral("at")) == QLatin1String("cursor")) {
        // As Show Menu: the cursor that shows, an overlay's while one runs,
        // in the layout of the pane's tab.
        if (tab != m_currentTab)
            switchTab(tab);
        ensureLayout();
        Pane* shown = inputPane(pane);
        shown->refreshSnapshot();
        at = cursorCellRect(shown).center();
    } else {
        at = std::exchange(m_dockClickAt, std::nullopt).value_or(m_pointer.x() >= 0 ? m_pointer : QPointF(0, 0));
    }
    // The menu that is open answers before this one takes its place: a
    // script's menu gets cancelled.
    m_controller->closeContextMenu();
    QVariantList chosen;
    const QVariantList rows = scriptMenuRows(effect.value(QStringLiteral("items")).toList(), chosen);
    m_scriptMenu =
        ScriptMenu{owner, std::move(reply), effect.value(QStringLiteral("request_id")).toString(), std::move(chosen)};
    // The pane's close closes the menu; no item of the window's menus is in it.
    m_menuPane = pane;
    m_menuTab = 0;
    m_menuFromPress = m_rightPressAt.has_value();
    m_controller->openContextMenu(at, rows);
    return {};
}

void TerminalWindow::finishScriptMenu(int row)
{
    if (!m_scriptMenu)
        return;
    auto pending = std::move(*m_scriptMenu);
    m_scriptMenu.reset();
    const qsizetype index = qsizetype(row) - ScriptMenuBase;
    if (row < 0 || index < 0 || index >= pending.items.size())
        pending.reply(QStringLiteral("The menu closed with no item chosen"), {});
    else
        pending.reply({}, pending.items[index].toMap());
}

QString TerminalWindow::showScriptDialog(const QString& owner, Pane* pane, const QVariantMap& effect, ScriptReply reply)
{
    if (m_scriptDialog || m_controller->wantsKeyboard())
        return QStringLiteral("Another dialog is already open");
    if (!pane || tabOf(pane) < 0)
        return QStringLiteral("Pane closed");
    // An overlay that has the focus keeps it, and so does one over the
    // dialog's pane, which the dialog would focus.
    if (inputPane(m_focused) != m_focused || pane->overlay())
        return QStringLiteral("An overlay has the keyboard");
    // Another script's key mode would take the dialog's keys from the user.
    if (m_scriptKeyMode && m_scriptKeyMode->owner != owner)
        return QStringLiteral("Another script holds the keyboard");
    // The dialog takes the keyboard: no mode is left behind it.
    stopCopyMode();
    cancelKeyMode();
    stopUrlMode();
    // Onto the dialog's pane, which could be in another tab: closing the
    // overview there shows that tab; the switch below covers a closed one.
    closeOverview(pane);
    stopUnicodeInput();
    if (tabOf(pane) != m_currentTab)
        switchTab(tabOf(pane));
    setFocusedPane(pane);
    m_scriptDialog = ScriptDialog{owner, pane, std::move(reply), effect.value(QStringLiteral("request_id")).toString()};
    QVariantMap model = effect;
    model.insert(QStringLiteral("open"), true);
    m_controller->setScriptDialog(model);
    // The dialog shows here; the window does not jump forward for a script.
    if (!isActive())
        alert(0);
    scheduleRender();
    return {};
}
void TerminalWindow::finishScriptDialog(bool accepted, const QString& value)
{
    if (!m_scriptDialog)
        return;
    const auto model = m_controller->scriptDialog();
    auto pending = std::move(*m_scriptDialog);
    m_scriptDialog.reset();
    m_controller->setScriptDialog({});
    QVariantMap data;
    QString error;
    if (!accepted || !pending.pane)
        error = QStringLiteral("Dialog canceled");
    else if (model.value(QStringLiteral("kind")) == QLatin1String("select")) {
        for (const auto& item : model.value(QStringLiteral("items")).toList()) {
            if (item.toMap().value(QStringLiteral("id")).toString() == value) {
                data = item.toMap();
                break;
            }
        }
        if (data.isEmpty())
            error = QStringLiteral("Dialog canceled");
    } else
        data.insert(QStringLiteral("text"), textPrefix(value, 4096));
    if (pending.reply)
        pending.reply(error, data);
    scheduleRender();
}
QString TerminalWindow::setScriptAppearance(const QString& owner, Pane* pane, const QVariantMap& effect)
{
    if (!pane || tabOf(pane) < 0)
        return QStringLiteral("Pane closed");
    auto found = std::find_if(m_scriptAppearance.begin(), m_scriptAppearance.end(), [&](const auto& item) {
        return item.owner == owner && item.pane == pane;
    });
    if (found == m_scriptAppearance.end()) {
        if (m_scriptAppearance.size() >= 256)
            return QStringLiteral("Too many UI contributions");
        m_scriptAppearance.push_back({owner, pane, {}, {}, {}, 0});
        found = std::prev(m_scriptAppearance.end());
    }
    if (effect.value(QStringLiteral("kind")) == QLatin1String("override")) {
        found->values = effect.value(QStringLiteral("values")).toMap();
        found->order = ++m_scriptAppearanceOrder;
    } else {
        found->status = effect.value(QStringLiteral("text")).toString();
        found->tab = effect.value(QStringLiteral("tab_title")).toString();
    }
    if (found->values.isEmpty() && found->status.isEmpty() && found->tab.isEmpty())
        m_scriptAppearance.erase(found);
    updateChrome();
    scheduleRender();
    return {};
}
QVariantMap TerminalWindow::scriptOverrides(Pane* pane) const
{
    QVariantMap values;
    QHash<QString, quint64> order;
    for (const auto& item : m_scriptAppearance) {
        if (item.pane != pane)
            continue;
        for (auto it = item.values.begin(); it != item.values.end(); ++it) {
            if (item.order >= order.value(it.key())) {
                order[it.key()] = item.order;
                values[it.key()] = it.value();
            }
        }
    }
    return values;
}
QSize TerminalWindow::scriptGraphCanvas(Pane* pane, bool window) const
{
    QSize canvas = m_renderer ? m_renderer->pixelSize() : QSize();
    if (const int index = tabOf(pane); index >= 0 && !window)
        if (const QRect area = m_tabs[std::size_t(index)]->splits->rectOf(pane); !area.isEmpty())
            canvas = (area.size().toSizeF() * devicePixelRatio()).toSize();
    return canvas;
}
QVariantMap TerminalWindow::scriptGraphFrame(std::uint64_t graph)
{
    QVariantMap info;
    quint32 paneId = 0;
    if (!m_shaderControls.graphProgram({}, graph, &paneId))
        return info;
    Pane* pane = nullptr;
    for (Pane* p : panes())
        if (p->id() == paneId)
            pane = p;
    const QSize canvas = scriptGraphCanvas(pane, paneId == 0);
    info.insert(QStringLiteral("canvas"),
                QVariantMap{{QStringLiteral("width"), canvas.width()}, {QStringLiteral("height"), canvas.height()}});
    if (!m_renderer)
        return info;
    if (const auto frame = m_renderer->takeGraphFrame(graph)) {
        info.insert(QStringLiteral("ran"), frame->ran);
        info.insert(QStringLiteral("frame"), frame->frame);
        info.insert(QStringLiteral("time"), frame->time);
    }
    QVariantMap readback;
    for (auto& [name, data] : m_renderer->graphReadbacks(graph))
        readback.insert(name, std::move(data));
    info.insert(QStringLiteral("readback"), readback);
    return info;
}
std::vector<AfterglowRender::PostChain::GraphWriteBatch>
TerminalWindow::scriptGraphWritesWaiting(std::uint64_t graph) const
{
    return m_renderer ? m_renderer->graphWritesWaiting(graph)
                      : std::vector<AfterglowRender::PostChain::GraphWriteBatch>{};
}
void TerminalWindow::dropScriptGraphWrites(std::uint64_t graph, std::uint64_t serial)
{
    if (m_renderer)
        m_renderer->dropGraphWrites(graph, serial);
}
QString TerminalWindow::graphMemoryProblem(const AfterglowRender::GraphProgram& graph,
                                           const AfterglowRender::GraphProgram* before, QSize canvas) const
{
    const std::uint64_t bytes = graph.memory(canvas);
    const std::uint64_t held = before ? before->memory(canvas) : 0;
    if (bytes <= held || m_device.graphMemory().fits(bytes - held))
        return {};
    const std::uint64_t limit = m_device.graphMemory().limit();
    const std::uint64_t used = std::min(m_device.graphMemory().used(), limit);
    return QStringLiteral("The graph needs %1 MiB of GPU memory, and %2 MiB of Shaders.graphMemory are free")
        .arg(double(bytes) / (1024.0 * 1024.0), 0, 'f', 1)
        .arg(double(limit - used + std::min(held, used)) / (1024.0 * 1024.0), 0, 'f', 1);
}
QString TerminalWindow::scriptShader(const QString& owner, Pane* pane, const QVariantMap& effect, QVariantMap& result)
{
    if (!pane || tabOf(pane) < 0)
        return QStringLiteral("Pane closed");
    if (effect.value(QStringLiteral("kind")) == QLatin1String("shaders")) {
        m_shaderControls.advance();
        result.insert(QStringLiteral("shaders"), m_shaderControls.describe(pane->id()));
        return {};
    }
    const auto kind = effect.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("push_shader")) {
        const QString pack = effect.value(QStringLiteral("pack")).toString();
        QString error;
        const auto program = m_shaders.loadForPane(pack, m_settings.settings().shaderParams.value(pack).toMap(),
                                                   effect.value(QStringLiteral("values")).toMap(), error);
        if (!program)
            return error;
        QString instance;
        error = m_shaderControls.push(owner, effect.value(QStringLiteral("command_run")).toULongLong(), pane->id(),
                                      effect.value(QStringLiteral("chain")).toString(), program, instance);
        if (!error.isEmpty())
            return error;
        applyPaneShaders({pane->id()});
        result.insert(QStringLiteral("instance"), instance);
        return {};
    }
    if (kind == QLatin1String("graph")) {
        // ScriptHost compiled the graph: it joins the pane's chain as a
        // push, or the window's graphs when it is a window graph.
        const auto program = effect.value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
        if (!program || !ShaderControls::graphId(*program))
            return QStringLiteral("The graph has no program");
        const QString chain = effect.value(QStringLiteral("chain")).toString();
        const bool window = chain == QLatin1String("window") || program->windowBackground();
        // The memory that the graph takes on its canvas now. The renderer
        // stops it when a later resize takes it past the limit.
        if (const QString error = graphMemoryProblem(*program->graph(), nullptr, scriptGraphCanvas(pane, window));
            !error.isEmpty())
            return error;
        QString instance;
        const QString error =
            m_shaderControls.push(owner, effect.value(QStringLiteral("command_run")).toULongLong(), pane->id(), chain,
                                  program, instance, effect.value(QStringLiteral("parameters")).toList());
        if (!error.isEmpty())
            return error;
        applyPaneShaders({window ? 0 : pane->id()});
        result.insert(QStringLiteral("instance"), instance);
        return {};
    }
    if (kind == QLatin1String("graph_update")) {
        // ScriptHost compiled the new spec of a graph of this window: it
        // takes the place of the program that runs, in one frame.
        const auto program = effect.value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
        const std::uint64_t graph = effect.value(QStringLiteral("graph")).toULongLong();
        if (!program || !program->graph() || ShaderControls::graphId(*program) != graph)
            return QStringLiteral("The graph has no program");
        // The changes of the last frame first: a suspension that it made
        // reaches the script before the update starts the graph again, and
        // a graph that it ended is no longer here.
        reportScriptGraphs();
        quint32 graphPane = 0;
        const AfterglowRender::ShaderProgramPtr before = m_shaderControls.graphProgram(owner, graph, &graphPane);
        if (!before || !before->graph())
            return QStringLiteral("The graph has ended");
        const bool window = graphPane == 0;
        const QSize canvas = scriptGraphCanvas(pane, window);
        // The new shape must fit with what the old one holds counted as free.
        if (const QString error = graphMemoryProblem(*program->graph(), before->graph(), canvas); !error.isEmpty())
            return error;
        const AfterglowRender::GraphReset reset = program->graph()->reset(*before->graph(), canvas);
        if (!m_shaderControls.updateGraph(owner, graph, program, effect.value(QStringLiteral("parameters")).toList()))
            return QStringLiteral("A graph_update cannot move a graph between its pane and its window");
        applyPaneShaders({graphPane});
        // An update starts a graph that was suspended for GPU time again,
        // and the budget counts from zero.
        if (m_renderer && m_renderer->graphStopped(graph)) {
            m_renderer->resumeGraph(graph);
            m_scripts.graphChanged(graph, QStringLiteral("running"), QStringLiteral("updated"));
        }
        const auto names = [](const std::vector<QString>& list) {
            QVariantList out;
            for (const QString& name : list)
                out.append(name);
            return out;
        };
        result.insert(QStringLiteral("reset"),
                      QVariantMap{{QStringLiteral("targets"), names(reset.targets)},
                                  {QStringLiteral("buffers"), names(reset.buffers)}});
        return {};
    }
    if (kind == QLatin1String("graph_frame")) {
        // ScriptHost checked the writes against the newest spec that this
        // window took, and the limits of the script. The uniforms go first:
        // a value that the spec refuses fails the whole effect.
        const std::uint64_t graph = effect.value(QStringLiteral("graph")).toULongLong();
        if (!m_shaderControls.holdsGraph(graph))
            return QStringLiteral("The graph has ended");
        if (const QVariantMap values = effect.value(QStringLiteral("uniforms")).toMap(); !values.isEmpty())
            if (const QString error = m_shaderControls.setGraphValues(owner, graph, values); !error.isEmpty())
                return error;
        std::vector<AfterglowRender::GraphBufferWrite> writes;
        for (const QVariant& entry : effect.value(QStringLiteral("writes")).toList()) {
            const QVariantMap write = entry.toMap();
            writes.push_back({write.value(QStringLiteral("buffer")).toString(),
                              write.value(QStringLiteral("offset")).toUInt(),
                              write.value(QStringLiteral("data")).toByteArray()});
        }
        // They wait in the renderer for the next step of the graph, also
        // while its pane does not show.
        if (!writes.empty() && m_renderer)
            m_renderer->writeGraphBuffers(graph, std::move(writes),
                                          effect.value(QStringLiteral("serial")).toULongLong());
        scheduleRender();
        return {};
    }
    if (kind == QLatin1String("release_shader") || kind == QLatin1String("graph_release")) {
        // A push that has gone already (its pane closed, its run ended) is no error.
        const std::optional<quint32> released = kind == QLatin1String("graph_release")
            ? m_shaderControls.releaseGraph(owner, effect.value(QStringLiteral("graph")).toULongLong())
            : m_shaderControls.release(owner, effect.value(QStringLiteral("instance")).toString());
        if (released)
            applyPaneShaders({*released});
        endScriptGraphs(QStringLiteral("released"));
        result.insert(QStringLiteral("released"), released.has_value());
        return {};
    }
    if (kind == QLatin1String("scene_state")) {
        const qint64 now = std::chrono::duration_cast<std::chrono::milliseconds>(m_clock->now()).count();
        if (now - m_sceneSampleMs >= 100 || m_sceneSample.value(QStringLiteral("tab_id")).toUInt() != activeTabId()) {
            quint64 rows = 0;
            for (Pane* p : panes())
                if (tabIdOf(p) == activeTabId())
                    rows += p->readTerminal([](const auto& t) {
                        return t.primaryScreen().historySize();
                    });
            const auto& audio = m_device.audioLevels();
            m_sceneSample = {{QStringLiteral("tab_id"), activeTabId()},
                             {QStringLiteral("history_rows"), rows},
                             {QStringLiteral("history_normalized"), double(rows) / (double(rows) + 5000.)},
                             {QStringLiteral("sample_ms"), now},
                             {QStringLiteral("audio_available"), m_device.audioSpectrumSize() > 0},
                             {QStringLiteral("bass"), audio[0]},
                             {QStringLiteral("mids"), audio[1]},
                             {QStringLiteral("treble"), audio[2]},
                             {QStringLiteral("overall"), audio[3]}};
            m_sceneSampleMs = now;
        }
        result.insert(QStringLiteral("scene"), m_sceneSample);
        return {};
    }
    QVariantMap values = effect.value(QStringLiteral("values")).toMap();
    const auto instanceId = effect.value(QStringLiteral("instance")).toString();
    if (kind == QLatin1String("shader_presets") || kind == QLatin1String("shader_preset")
        || kind == QLatin1String("save_shader_preset")) {
        m_shaderControls.advance();
        QVariantMap instance;
        for (const auto& item : m_shaderControls.describe(pane->id()))
            if (item.toMap().value(QStringLiteral("instance")) == instanceId) {
                instance = item.toMap();
                break;
            }
        if (instance.isEmpty())
            return QStringLiteral("Shader instance expired. Query shaders again");
        if (instance.value(QStringLiteral("kind")) == QLatin1String("graph"))
            return QStringLiteral("A render graph has no presets: set its uniforms with shader_parameters");
        const auto ref = instance.value(QStringLiteral("shader")).toString();
        if (kind == QLatin1String("shader_presets")) {
            result.insert(QStringLiteral("presets"), m_shaders.presets(ref));
            return {};
        }
        if (kind == QLatin1String("save_shader_preset"))
            return m_shaders.savePreset(ref, effect.value(QStringLiteral("name")).toString(),
                                        instance.value(QStringLiteral("values")).toMap(), result);
        const auto error = m_shaders.presetParameters(ref, effect.value(QStringLiteral("preset")).toString(), values);
        if (!error.isEmpty())
            return error;
    }
    const auto scope = effect.value(QStringLiteral("scope")).toString();
    QList<quint32> targets;
    QVariantList ids;
    for (Pane* p : panes()) {
        if (scope == QLatin1String("window") || (scope == QLatin1String("tab") && tabOf(p) == tabOf(pane))
            || (scope == QLatin1String("pane") && p == pane)) {
            targets.append(p->id());
            ids.append(p->id());
        }
    }
    const auto error = m_shaderControls.update(owner, targets, effect.value(QStringLiteral("instance")).toString(),
                                               scope, values, effect.value(QStringLiteral("transition")).toMap());
    if (!error.isEmpty())
        return error;
    // The preset's own values: a later edit keeps them instead of releasing them.
    if (kind == QLatin1String("shader_preset"))
        result.insert(QStringLiteral("values"), values);
    result.insert(QStringLiteral("panes"), ids);
    scheduleRender();
    return {};
}
namespace {
/// A key press as a script's on_key sees it.
QVariantMap scriptKeyEvent(const QKeyEvent* e)
{
    static const QHash<int, QString> names{
        {Qt::Key_Left, QStringLiteral("Left")},     {Qt::Key_Right, QStringLiteral("Right")},
        {Qt::Key_Up, QStringLiteral("Up")},         {Qt::Key_Down, QStringLiteral("Down")},
        {Qt::Key_Return, QStringLiteral("Enter")},  {Qt::Key_Enter, QStringLiteral("Enter")},
        {Qt::Key_Escape, QStringLiteral("Escape")}, {Qt::Key_Tab, QStringLiteral("Tab")},
        {Qt::Key_Backtab, QStringLiteral("Tab")},   {Qt::Key_Backspace, QStringLiteral("Backspace")},
        {Qt::Key_Delete, QStringLiteral("Delete")}, {Qt::Key_Insert, QStringLiteral("Insert")},
        {Qt::Key_Home, QStringLiteral("Home")},     {Qt::Key_End, QStringLiteral("End")},
        {Qt::Key_PageUp, QStringLiteral("PageUp")}, {Qt::Key_PageDown, QStringLiteral("PageDown")},
        {Qt::Key_Space, QStringLiteral("Space")}};
    QString text = e->text();
    // With Ctrl, or as a control character (Ctrl+A), the key is reported
    // and the text is empty, as the docs promise: Ctrl+1 is not "1" typed.
    if ((e->modifiers() & Qt::ControlModifier) || std::any_of(text.cbegin(), text.cend(), [](QChar c) {
            return c.category() == QChar::Other_Control;
        }))
        text.clear();
    QString key = names.value(e->key());
    if (key.isEmpty() && e->key() >= Qt::Key_F1 && e->key() <= Qt::Key_F35)
        key = QStringLiteral("F%1").arg(e->key() - Qt::Key_F1 + 1);
    if (key.isEmpty())
        key = !text.isEmpty() ? text : QKeySequence(e->key()).toString(QKeySequence::PortableText).toLower();
    const auto mods = e->modifiers();
    return {{QStringLiteral("key"), key},
            {QStringLiteral("text"), text},
            {QStringLiteral("ctrl"), bool(mods & Qt::ControlModifier)},
            {QStringLiteral("shift"), bool(mods & Qt::ShiftModifier)},
            {QStringLiteral("alt"), bool(mods & Qt::AltModifier)},
            {QStringLiteral("meta"), bool(mods & Qt::MetaModifier)},
            {QStringLiteral("repeat"), e->isAutoRepeat()}};
}
} // namespace

bool TerminalWindow::scriptKeyModeKey(QKeyEvent* e, bool& shortcut)
{
    if (!m_scriptKeyMode)
        return false;
    // The user's ways out, which no script can take. An overlay under the
    // mode is the same script's; without one, the key is the script's. They
    // match the keys as they are too: a remap that leaves no key for one of
    // their modifiers (ctrl:super alone) must not leave the user no way out.
    const Keybinds& keybinds = m_settings.settings().keybinds;
    Action action = keybinds.match(e, bindingBaseKey(e));
    if (action != Action::EndScriptKeyMode && action != Action::CancelOverlay && m_physicalKeyEvent) {
        if (const Action physical = keybinds.match(m_physicalKeyEvent, bindingBaseKey(m_physicalKeyEvent));
            physical == Action::EndScriptKeyMode || physical == Action::CancelOverlay)
            action = physical;
    }
    if (action == Action::EndScriptKeyMode) {
        performAction(action);
        return true;
    }
    if (action == Action::CancelOverlay && performAction(action)) {
        // Its repeats would reach on_key once the overlay is gone.
        shortcut = true;
        return true;
    }
    // A modifier on its own is not a key for on_key: it comes with the key it changes.
    if (isModifierKey(e->key()) || e->key() == Qt::Key_AltGr || e->key() == Qt::Key_CapsLock
        || e->key() == Qt::Key_NumLock)
        return true;
    Pane* pane = m_scriptKeyMode->pane ? m_scriptKeyMode->pane.data() : m_focused.data();
    Q_EMIT scriptKey(m_scriptKeyMode->owner, pane ? pane->id() : 0, scriptKeyEvent(e));
    return true;
}

QString TerminalWindow::startScriptKeyMode(const QString& owner, Pane* pane, const QString& label)
{
    if (m_scriptKeyMode && m_scriptKeyMode->owner != owner)
        return QStringLiteral("Another script holds the keyboard");
    if (m_scriptDialog || m_controller->wantsKeyboard())
        return QStringLiteral("A dialog has the keyboard");
    // Another owner's overlay keeps the keys it has. The owner's own one
    // gives them to its key mode, which the script asked for.
    if (const PaneOverlay* overlay = m_focused ? m_focused->overlay() : nullptr; overlay && overlay->owner() != owner)
        return QStringLiteral("An overlay has the keyboard");
    stopCopyMode();
    cancelKeyMode();
    stopUrlMode();
    stopUnicodeInput();
    m_scriptKeyMode = ScriptKeyMode{owner, textPrefix(label, 160), pane, m_overview.open};
    updateKeyMode();
    return {};
}

void TerminalWindow::endScriptKeyMode(const QString& owner, const QString& reason)
{
    if (!m_scriptKeyMode || m_scriptKeyMode->owner != owner)
        return;
    // A caller can pass the mode's own owner, which the reset destroys.
    const QString endedOwner = owner;
    m_scriptKeyMode.reset();
    updateKeyMode();
    if (!reason.isEmpty())
        Q_EMIT scriptKeyModeEnded(endedOwner, id(), reason);
}

QVariantMap TerminalWindow::overviewState() const
{
    // Every tab's cards while it is open; the current tab's otherwise, even
    // while it is still easing shut.
    QVariantList cards;
    for (Pane* pane : overviewPanes())
        if (m_overview.open || tabOf(pane) == m_currentTab)
            cards.append(pane->id());
    return {
        {QStringLiteral("open"), m_overview.open},
        {QStringLiteral("highlighted"), m_overview.open && m_overview.highlighted ? m_overview.highlighted->id() : 0},
        {QStringLiteral("cards"), cards}};
}

QString TerminalWindow::scriptOverview(const QString& owner, Pane* pane, const QString& operation, QVariantMap& result,
                                       QString* code)
{
    if (operation == QLatin1String("open")) {
        if (!m_overview.open) {
            // Refuse before moving the user's focus for an overview that
            // cannot open on the pane.
            if (!overviewOpensOn(pane ? pane : m_focused.data()))
                return QStringLiteral("The overview is not available");
            // Another script's key mode would take the overview's keys from the user.
            if (m_scriptKeyMode && m_scriptKeyMode->owner != owner) {
                if (code)
                    *code = QStringLiteral("busy");
                return QStringLiteral("Another script holds the keyboard");
            }
            if (pane && pane != m_focused)
                revealPane(pane);
            if (!openOverview())
                return QStringLiteral("The overview is not available");
        }
    } else if (operation == QLatin1String("close") || operation == QLatin1String("choose")) {
        if (!m_overview.open)
            return QStringLiteral("The overview is not open");
        closeOverview(operation == QLatin1String("choose") ? m_overview.highlighted.data() : nullptr);
    } else {
        return QStringLiteral("Overview operation must be open, close or choose");
    }
    result = overviewState();
    return {};
}

QString TerminalWindow::scriptOverviewMove(Pane*, Pane* target, int step, const QString& direction, QVariantMap& result)
{
    if (!m_overview.open)
        return QStringLiteral("The overview is not open");
    const auto panes = overviewPanes();
    if (target) {
        const auto at = std::find(panes.begin(), panes.end(), target);
        if (at == panes.end())
            return QStringLiteral("That pane is not in the overview");
        moveOverview(int(at - panes.begin()));
    } else if (!direction.isEmpty()) {
        if (direction == QLatin1String("left"))
            moveOverviewToward(SplitTree::Neighbor::Left);
        else if (direction == QLatin1String("right"))
            moveOverviewToward(SplitTree::Neighbor::Right);
        else if (direction == QLatin1String("up"))
            moveOverviewToward(SplitTree::Neighbor::Up);
        else if (direction == QLatin1String("down"))
            moveOverviewToward(SplitTree::Neighbor::Down);
        else
            return QStringLiteral("direction must be left, right, up or down");
    } else if (step != 0) {
        const auto at = std::find(panes.begin(), panes.end(), m_overview.highlighted.data());
        const int current = at == panes.end() ? 0 : int(at - panes.begin());
        moveOverview(current + step, step > 0 ? 1 : -1);
    }
    result = overviewState();
    return {};
}

bool TerminalWindow::usePackageShaders()
{
    const QVariantList suggestions = m_scripts.packageSuggestions();
    if (!m_focused)
        return false;
    QVariantList items;
    if (suggestions.isEmpty())
        items.append(QVariantMap{{QStringLiteral("id"), QStringLiteral("none")},
                                 {QStringLiteral("title"), tr("No loaded script package suggests shaders")}});
    for (int i = 0; i < suggestions.size(); ++i) {
        const auto s = suggestions[i].toMap();
        items.append(QVariantMap{
            {QStringLiteral("id"), QString::number(i)},
            {QStringLiteral("title"),
             tr("%1: Shaders.%2 = %3")
                 .arg(s.value(QStringLiteral("package")).toString(), s.value(QStringLiteral("key")).toString(),
                      s.value(QStringLiteral("ref")).toString())}});
    }
    const QVariantMap dialog{{QStringLiteral("kind"), QStringLiteral("select")},
                             {QStringLiteral("title"), tr("Use package shaders (writes the config file)")},
                             {QStringLiteral("items"), items}};
    const QString error = showScriptDialog(
        QStringLiteral("afterglow"), m_focused, dialog,
        [this, suggestions, pane = QPointer<Pane>(m_focused.data())](const QString& error, const QVariantMap& data) {
            bool chosen = false;
            const int index = data.value(QStringLiteral("id")).toString().toInt(&chosen);
            if (!error.isEmpty() || !chosen || index < 0 || index >= suggestions.size())
                return;
            const auto s = suggestions[index].toMap();
            const QString key = s.value(QStringLiteral("key")).toString(),
                          ref = s.value(QStringLiteral("ref")).toString();
            // One pack keys take the pack; chains gain it at the end.
            QVariant value = ref;
            if (!ShaderEventKeys.contains(key)) {
                // The chain the file holds: a command-line override must not reach it.
                // Its entries as read() takes them: one that is not a string
                // would come back as text the user did not write.
                QStringList chain;
                for (const QVariant& entry : m_settings.persisted(QStringLiteral("Shaders"), key).toList()) {
                    const QString item = entry.typeId() == QMetaType::QString ? entry.toString().trimmed() : QString();
                    if (!item.isEmpty())
                        chain.append(item);
                }
                if (!chain.contains(ref))
                    chain.append(ref);
                // The schema keeps chains as lists of variants.
                value = QVariant(QVariantList(chain.cbegin(), chain.cend()));
            }
            if (!m_settings.write(QStringLiteral("Shaders"), key, value)) {
                // On the pane that asked: the focus can have moved since.
                NotificationCenter::instance().showNotice(
                    pane, tr("Could not use the package shaders"),
                    tr("Shaders.%1 could not be written to the config file.").arg(key));
            }
        });
    return error.isEmpty();
}

bool TerminalWindow::chooseTheme(Pane* pane)
{
    const auto fail = [](Pane* on, const QString& body) {
        NotificationCenter::instance().showNotice(on, tr("Could not choose a theme"), body);
        return true;
    };
    const QStringList names = m_settings.themeNames();
    if (names.isEmpty())
        return fail(pane, tr("No theme file was found."));
    // As the file holds it: a -o override is not the user's choice.
    const QString current =
        m_settings.persisted(QStringLiteral("Colors"), QStringLiteral("theme")).toString().trimmed();
    QVariantList items;
    for (const QString& name : names) {
        items << QVariantMap{{QStringLiteral("id"), name},
                             {QStringLiteral("title"), name == current ? tr("%1 (current)").arg(name) : name}};
    }
    const QPointer<TerminalWindow> self(this);
    const QPointer<Pane> guard(pane);
    const QString error = showScriptDialog(
        QStringLiteral("@themes"), pane,
        {{QStringLiteral("kind"), QStringLiteral("select")},
         {QStringLiteral("title"), tr("Choose theme")},
         {QStringLiteral("items"), items}},
        [self, guard, fail](const QString& error, const QVariantMap& data) {
            const QString name = data.value(QStringLiteral("id")).toString();
            if (!self || !error.isEmpty() || name.isEmpty())
                return;
            if (!self->m_settings.write(QStringLiteral("Colors"), QStringLiteral("theme"), name) && guard)
                fail(guard,
                     tr("Colors.theme could not be written to the "
                        "config file."));
        });
    if (!error.isEmpty())
        return fail(pane, error);
    return true;
}

bool TerminalWindow::managePackages(Pane* pane)
{
    const auto scan = [this] {
        return scanPackages(m_scripts.searchPaths(), m_scripts.libraryPaths(), installedLibraryPath(),
                            m_settings.settings().scriptPackages, m_settings.settings().scriptPackagePermissions,
                            m_scripts.packageProfile());
    };
    const QList<PackageEntry> packages = scan();
    // The entries that turn on an ID that nothing has, as afterglow pkg list
    // shows them.
    const auto missing = [this](const QList<PackageEntry>& found) {
        return missingPackages(found, m_scripts.searchPaths(), m_scripts.libraryPaths(),
                               m_settings.settings().scriptPackages);
    };
    const QStringList absent = missing(packages);
    if (packages.isEmpty() && absent.isEmpty()) {
        NotificationCenter::instance().showNotice(pane, tr("No packages"),
                                                  tr("Afterglow found no package in the scripts directories or in "
                                                     "the package library."));
        return true;
    }
    QVariantList items;
    for (const PackageEntry& entry : packages) {
        const QString name = entry.package.name.isEmpty() ? entry.id : entry.package.name;
        const QString state = !entry.error.isEmpty() ? tr("does not load")
            : entry.on                               ? tr("on")
            : !entry.unapproved.isEmpty()            ? tr("needs approval")
                                                     : tr("off");
        QStringList detail;
        if (!entry.error.isEmpty()) {
            detail << entry.error;
        } else {
            if (!entry.package.description.isEmpty())
                detail << entry.package.description;
            QStringList permissions;
            for (const QString& permission : packagePermissionNames())
                if (entry.package.permissions.contains(permission))
                    permissions << permission;
            if (!permissions.isEmpty())
                detail << tr("Permissions: %1.").arg(permissions.join(QStringLiteral(", ")));
        }
        items << QVariantMap{{QStringLiteral("id"), entry.id},
                             {QStringLiteral("title"), QStringLiteral("%1 (%2)").arg(name, state)},
                             {QStringLiteral("detail"), detail.join(QLatin1Char(' '))}};
    }
    for (const QString& id : absent)
        items << QVariantMap{{QStringLiteral("id"), id},
                             {QStringLiteral("title"), QStringLiteral("%1 (%2)").arg(id, tr("missing"))},
                             {QStringLiteral("detail"),
                              tr("Scripts.packages turns it on, but no package or script has "
                                 "the ID. Choose it to turn the entry off.")}};
    const QPointer<TerminalWindow> self(this);
    const QPointer<Pane> guard(pane);
    const QString error = showScriptDialog(
        QStringLiteral("@packages"), pane,
        {{QStringLiteral("kind"), QStringLiteral("select")},
         {QStringLiteral("title"), tr("Packages: choose one to turn it on or off")},
         {QStringLiteral("items"), items}},
        [self, guard, scan, missing](const QString& error, const QVariantMap& data) {
            const QString id = data.value(QStringLiteral("id")).toString();
            if (!self || !error.isEmpty() || id.isEmpty())
                return;
            const auto notice = [guard](const QString& body) {
                NotificationCenter::instance().showNotice(guard, tr("Could not change the package"), body);
            };
            // Again: the files and the config can have changed while the
            // list was open.
            const QList<PackageEntry> now = scan();
            const auto found = std::find_if(now.cbegin(), now.cend(), [&id](const PackageEntry& entry) {
                return entry.id == id;
            });
            if (found == now.cend()) {
                // An entry that turns on nothing: the choice turns it off.
                if (missing(now).contains(id)) {
                    if (!self->m_settings.setPackageEnabled(id, false, std::nullopt))
                        notice(tr("Scripts.packages could not be written to the config file."));
                    return;
                }
                return notice(tr("The package %1 is gone.").arg(id));
            }
            if (!found->error.isEmpty())
                return notice(tr("%1 does not load: %2").arg(id, found->error));
            const ScriptPackage& package = found->package;
            // The permissions that the user approves with a Turn On: all that it
            // declares, which a package of the library needs to load.
            std::optional<QStringList> approved;
            if (!package.permissions.isEmpty()) {
                approved.emplace();
                for (const QString& permission : packagePermissionNames())
                    if (package.permissions.contains(permission))
                        *approved << permission;
            }
            const auto turn = [self, notice, id, approved](bool on) {
                if (self && !self->m_settings.setPackageEnabled(id, on, on ? approved : std::nullopt))
                    notice(tr("Scripts.packages could not be written to the config file."));
            };
            if (found->on || package.permissions.isEmpty())
                return turn(!found->on);
            // A bundled package is trusted as Afterglow is: one question,
            // with what it declares (workspace#121, D4). Not over another
            // question, whose answer this would take.
            if (self->m_controller->confirmPromptOpen())
                return notice(tr("Answer the open question first."));
            QStringList lines;
            for (const QString& permission : packagePermissionNames())
                if (package.permissions.contains(permission))
                    lines << QStringLiteral("%1 (%2): %3")
                                 .arg(permissionSummary(permission), permission, package.permissions.value(permission));
            lines << permissionWarnings(package.permissions.keys());
            // An update that declares a new permission asks again (D13).
            if (!found->unapproved.isEmpty() && found->unapproved.size() < package.permissions.size())
                lines << tr("New since you approved it: %1.").arg(found->unapproved.join(QStringLiteral(", ")));
            self->m_pendingConfirm = [turn] {
                turn(true);
            };
            self->m_pendingConfirmPanes.clear();
            self->m_controller->askConfirm(tr("Turn on %1?").arg(package.name.isEmpty() ? id : package.name),
                                           lines.join(QLatin1Char('\n')), tr("Turn On"));
        });
    if (!error.isEmpty())
        NotificationCenter::instance().showNotice(pane, tr("Could not show the packages"), error);
    return true;
}

QColor TerminalWindow::tabColor(const QString& name) const
{
    // ANSI colors 1 to 6: each tab color is the theme's.
    const qsizetype index = ProjectStore::tabColors().indexOf(name);
    if (index < 0)
        return {};
    const auto& color = m_settings.settings().terminal.basePalette[std::size_t(index + 1)];
    return QColor(color.r, color.g, color.b);
}

bool TerminalWindow::chooseTabColor(int index, Pane* pane)
{
    if (index < 0 || index >= int(m_tabs.size()) || !pane)
        return false;
    const Tab& tab = *m_tabs[std::size_t(index)];
    const auto title = [&tab](const QString& id, const QString& text) {
        return QVariantMap{
            {QStringLiteral("id"), id},
            {QStringLiteral("title"),
             id == (tab.color.isEmpty() ? QStringLiteral("none") : tab.color) ? tr("%1 (current)").arg(text) : text}};
    };
    const QStringList names{tr("Red"), tr("Green"), tr("Yellow"), tr("Blue"), tr("Magenta"), tr("Cyan")};
    QVariantList items{title(QStringLiteral("none"), tr("None"))};
    for (qsizetype i = 0; i < ProjectStore::tabColors().size(); ++i)
        items << title(ProjectStore::tabColors()[i], names[i]);
    // By id: the tab can move or close while the chooser is open.
    const quint32 id = tab.id;
    const QPointer<TerminalWindow> self(this);
    const QString error =
        showScriptDialog(QStringLiteral("@tab-color"), pane,
                         {{QStringLiteral("kind"), QStringLiteral("select")},
                          {QStringLiteral("title"), tr("Tab color")},
                          {QStringLiteral("items"), items}},
                         [self, id](const QString& error, const QVariantMap& data) {
                             const QString name = data.value(QStringLiteral("id")).toString();
                             if (self && error.isEmpty() && !name.isEmpty())
                                 self->setTabColor(id, name == QLatin1String("none") ? QString() : name);
                         });
    if (!error.isEmpty()) {
        NotificationCenter::instance().showNotice(pane, tr("Could not choose a tab color"), error);
        return false;
    }
    return true;
}

void TerminalWindow::setTabColor(quint32 tabId, const QString& name)
{
    for (auto& tab : m_tabs) {
        if (tab->id == tabId && tab->color != name) {
            tab->color = name;
            Q_EMIT tabsChanged();
            updateChrome();
            scheduleRender();
        }
    }
}

QString TerminalWindow::pulsePane(Pane* pane, int effect, int durationMs, int color)
{
    if (!pane || tabOf(pane) < 0)
        return QStringLiteral("Pane closed");
    if (!m_paneEffectsAvailable)
        return QStringLiteral("Shaders.paneEffects is off");
    // A pulse that replaces one that runs starts again from 0: a new seed.
    m_panePulse.insert(pane,
                       {std::chrono::steady_clock::now(), durationMs, effect, color, PhosphorShaders::drawLegSeed()});
    scheduleRender();
    return {};
}

void TerminalWindow::closeRunWaits(const QString& owner, const QString& prefix)
{
    if (m_scriptDialog && m_scriptDialog->owner == owner && m_scriptDialog->request.startsWith(prefix))
        finishScriptDialog(false, {});
    if (m_scriptMenu && m_scriptMenu->owner == owner && m_scriptMenu->request.startsWith(prefix))
        m_controller->closeContextMenu();
    // An overlay the run waits for closes the same way: first, its program
    // gets SIGHUP, and the handler's wait ends with "cancelled".
    closeOverlays(owner, prefix, QStringLiteral("The run ended"));
}

void TerminalWindow::endScriptRun(const QString& owner, quint64 run)
{
    applyPaneShaders(m_shaderControls.releaseRun(owner, run));
    endScriptGraphs(QStringLiteral("run_ended"));
}

void TerminalWindow::endScriptGraphs(const QString& reason)
{
    for (const std::uint64_t graph : m_shaderControls.takeEndedGraphs()) {
        if (m_renderer)
            m_renderer->endGraph(graph);
        m_scripts.graphChanged(graph, QStringLiteral("ended"), reason);
    }
}

void TerminalWindow::reportScriptGraphs()
{
    if (!m_renderer)
        return;
    for (const std::uint64_t graph : m_renderer->takeGraphResets())
        m_scripts.graphChanged(graph, QStringLiteral("reset"), QStringLiteral("released_gpu"));
    for (const auto& change : m_renderer->takeGraphMemoryChanges())
        m_scripts.graphChanged(change.graph, change.suspended ? QStringLiteral("suspended") : QStringLiteral("running"),
                               QStringLiteral("memory"));
    QList<quint32> released;
    for (const auto& change : m_renderer->takeGraphTimeChanges()) {
        if (!change.ended) {
            m_scripts.graphChanged(change.graph, QStringLiteral("suspended"), QStringLiteral("gpu_time"));
            continue;
        }
        // The third suspension in a minute ends the graph: its push goes.
        if (const std::optional<quint32> pane = m_shaderControls.releaseGraph({}, change.graph);
            pane && !released.contains(*pane))
            released.append(*pane);
    }
    applyPaneShaders(released);
    endScriptGraphs(QStringLiteral("gpu_time"));
}

void TerminalWindow::applyPaneShaders(const QList<quint32>& panes)
{
    // The window's destructor frees the renderer before the panes go.
    if (panes.isEmpty() || !m_renderer)
        return;
    // Pane 0 stands for the window graphs of scripts.
    for (const quint32 pane : panes) {
        if (pane == 0)
            m_renderer->setWindowGraphs(m_shaderControls.windowGraphs());
        else
            m_renderer->setPaneChains(pane, m_shaderControls.paneChains(pane));
    }
    m_audioUse.pushed = m_shaderControls.anyPushed([](const AfterglowRender::ShaderProgram& p) {
        return p.requiresAudio();
    });
    m_readsMouse = m_configReadsMouse || m_shaderControls.anyPushed([](const AfterglowRender::ShaderProgram& p) {
        return p.readsMouse();
    });
    updateAudioCapture();
    scheduleRender();
}

void TerminalWindow::clearScriptOwner(const QString& owner)
{
    endScriptKeyMode(owner);
    applyPaneShaders(m_shaderControls.clearOwner(owner));
    // The script has gone: it hears nothing of these.
    endScriptGraphs(QStringLiteral("script_stopped"));
    if (m_scriptDialog && m_scriptDialog->owner == owner)
        finishScriptDialog(false, {});
    if (m_scriptMenu && m_scriptMenu->owner == owner)
        m_controller->closeContextMenu();
    closeOverlays(owner, {}, QStringLiteral("The script stopped"));
    std::erase_if(m_scriptAppearance, [&](const auto& item) {
        return item.owner == owner;
    });
    eraseDocks(owner);
    updateChrome();
    scheduleRender();
}
}
