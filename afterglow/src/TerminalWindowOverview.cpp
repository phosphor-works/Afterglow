// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "TerminalWindow.h"
#include "DockArea.h"
#include "KeyMapping.h"
#include "audio/AudioController.h"
#include "chrome/ChromeController.h"
#include "desktop/Accessibility.h"
#include <PhosphorAnimation/CurveRegistry.h>
#include <PhosphorAnimation/Spring.h>
#include <PhosphorShaders/BaseUniforms.h>
#include <QKeyEvent>
#include <QLoggingCategory>
#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

Q_DECLARE_LOGGING_CATEGORY(lcWindow)

namespace Afterglow {

namespace {

/// The direction of an arrow key of the overview, or of h, j, k and l.
std::optional<SplitTree::Neighbor> overviewDirection(int key)
{
    switch (key) {
    case Qt::Key_Left:
    case Qt::Key_H:
        return SplitTree::Neighbor::Left;
    case Qt::Key_Right:
    case Qt::Key_L:
        return SplitTree::Neighbor::Right;
    case Qt::Key_Up:
    case Qt::Key_K:
        return SplitTree::Neighbor::Up;
    case Qt::Key_Down:
    case Qt::Key_J:
        return SplitTree::Neighbor::Down;
    default:
        return std::nullopt;
    }
}

/// How far an effect of @p durationMs that started at @p at has run, 0 to 1.
float progressSince(std::chrono::steady_clock::time_point at, int durationMs)
{
    const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - at).count();
    return std::clamp(seconds * 1000.0f / float(std::max(1, durationMs)), 0.0f, 1.0f);
}

/// Where the deck heads for card @p index of @p count from @p now, the short
/// way round: the position counts on past the last card.
qreal shortWay(qreal now, int index, int count)
{
    qreal delta = std::fmod(qreal(index) - now, qreal(count));
    if (delta > count / 2.0)
        delta -= count;
    if (delta < -count / 2.0)
        delta += count;
    return now + delta;
}

/// The deck position @p now, counted in @p before, re-counted in @p after:
/// the card it shows keeps its place when zooms add or take away cards.
qreal rebased(qreal now, const std::vector<Pane*>& before, const std::vector<Pane*>& after)
{
    if (before == after || before.empty() || after.empty())
        return now;
    const int count = int(before.size());
    const qreal whole = std::round(now);
    const int shown = (int(std::fmod(whole, qreal(count))) + count) % count;
    // The shown card, or the nearest one before it that is still a card.
    for (int back = 0; back < count; ++back) {
        const auto it = std::find(after.begin(), after.end(), before[std::size_t((shown - back + count) % count)]);
        if (it != after.end())
            return qreal(it - after.begin()) + back + (now - whole);
    }
    return now - whole;
}

} // namespace

bool TerminalWindow::overviewShowing() const
{
    return m_overview.open || m_overview.amount.isAnimating() || std::abs(m_overview.amount.value()) > 1e-3;
}

std::vector<OverviewCard> TerminalWindow::overviewLayout() const
{
    // The panes of overviewPanes(), in its order.
    std::vector<OverviewCard> cards;
    const bool allTabs = overviewShowing();
    for (std::size_t tab = 0; tab < m_tabs.size(); ++tab) {
        const SplitTree* tree = m_tabs[tab]->splits.get();
        if (!tree || (!allTabs && int(tab) != m_currentTab))
            continue;
        tree->forEachPane([&](Pane*, const QRect& rect) {
            if (!rect.isEmpty())
                cards.push_back({rect, int(tab)});
        });
    }
    return cards;
}

std::vector<Pane*> TerminalWindow::overviewPanes() const
{
    // While the overview shows, every tab's panes; otherwise the current tab's.
    std::vector<Pane*> panes;
    const bool allTabs = overviewShowing();
    for (std::size_t tab = 0; tab < m_tabs.size(); ++tab) {
        const SplitTree* tree = m_tabs[tab]->splits.get();
        if (!tree || (!allTabs && int(tab) != m_currentTab))
            continue;
        tree->forEachPane([&](Pane* pane, const QRect& rect) {
            if (!rect.isEmpty())
                panes.push_back(pane);
        });
    }
    return panes;
}

std::optional<int> TerminalWindow::overviewCardUnder(const QPointF& pos) const
{
    if (!m_overviewPickFresh || !m_overviewPick)
        return std::nullopt;
    if (m_overviewPick->point != pos * devicePixelRatio())
        return std::nullopt;
    return m_overviewPick->card;
}

void TerminalWindow::invalidateOverviewPick()
{
    m_overviewPickFresh = false;
    if (!m_overview.open || m_overviewChooseSerial)
        return;
    requestOverviewCardPick(false, true);
}

void TerminalWindow::requestOverviewCardPick(bool moveHighlight, bool force)
{
    if (!m_overview.open || !m_renderer->hasOverviewCardMap() || m_pointer.x() < 0 || m_pointer.y() < 0)
        return;
    if (m_controller->wantsKeyboard() || (dockAt(m_pointer) && !dividerTakesDock(m_pointer)))
        return;
    if (m_overviewChooseSerial)
        return;
    const QPointF pixel = m_pointer * devicePixelRatio();
    if (!force && m_overviewPickPoint && *m_overviewPickPoint == pixel)
        return;
    m_overviewPickPoint = pixel;
    m_overviewPickSerial = m_renderer->requestOverviewCard(pixel);
    if (moveHighlight) {
        if (!m_overviewHoverPending)
            m_overviewHoverSinceSerial = m_overviewPickSerial;
        m_overviewHoverPending = true;
    }
    scheduleRender();
}

void TerminalWindow::pollOverviewCardPick()
{
    if (!m_overview.open)
        return;
    if (m_overviewChooseSerial && !m_renderer->hasOverviewCardMap()) {
        // A pack whose card test cannot be drawn answers nothing: the
        // highlight is the choice, as a click on the backdrop.
        m_overviewChooseAt.reset();
        m_overviewChooseSerial = 0;
        closeOverview(m_overview.highlighted.data());
        return;
    }
    const auto pick = m_renderer->takeOverviewCard();
    if (!pick)
        return;
    // A press waits for the exact pick it requested: an older answer (even at
    // the same pixel, before the deck moved) is not its own.
    if (m_overviewChooseSerial) {
        if (pick->serial != m_overviewChooseSerial)
            return;
        m_overviewChooseAt.reset();
        m_overviewChooseSerial = 0;
        if (pick->card >= 0)
            moveOverview(pick->card);
        // A press on the backdrop closes onto the highlight, as without a card.
        closeOverview(m_overview.highlighted.data());
        return;
    }
    // Apply picks in order as they arrive even while the pointer is still
    // moving (so hover responds every frame instead of waiting for motion to
    // stop), while keeping m_overviewPickFresh strict for clicks.
    if (pick->serial <= m_overviewAppliedSerial || m_pointer.x() < 0 || m_pointer.y() < 0)
        return;
    m_overviewAppliedSerial = pick->serial;
    const bool changed = !m_overviewPick || m_overviewPick->card != pick->card;
    m_overviewPick = OverviewPick{pick->point, pick->card};
    const bool moving =
        m_overview.amount.isAnimating() || m_overview.position.isAnimating() || m_renderer->overviewAnimated();
    m_overviewPickFresh =
        !moving && pick->serial == m_overviewPickSerial && pick->point == m_pointer * devicePixelRatio();
    if (changed)
        applyPointerShape(); // the hand over a card
    const bool moveHighlight = m_overviewHoverPending && pick->serial >= m_overviewHoverSinceSerial;
    if (pick->serial >= m_overviewPickSerial)
        m_overviewHoverPending = false;
    if (!moveHighlight || pick->card < 0)
        return;
    const std::vector<Pane*> panes = overviewPanes();
    if (pick->card < int(panes.size()) && panes[std::size_t(pick->card)] != m_overview.highlighted)
        moveOverview(pick->card);
}

void TerminalWindow::hoverOverview(const QPointF& pos)
{
    if (!m_overview.open || m_controller->wantsKeyboard())
        return;
    // A press is waiting for the card at its own point: the highlight moves
    // when it arrives, and the overview closes.
    if (m_overviewChooseSerial)
        return;
    // A dock over the cards is its script's, as a press there.
    if (dockAt(pos) && !dividerTakesDock(pos))
        return;
    // The pack says which card the pointer is on (pOverviewCard): its answer
    // comes a frame or two later, and pollOverviewCardPick() moves the
    // highlight then.
    requestOverviewCardPick(true);
    const std::optional<int> index = overviewCardUnder(pos);
    if (!index || *index < 0)
        return;
    const std::vector<Pane*> panes = overviewPanes();
    if (*index < int(panes.size()) && panes[std::size_t(*index)] != m_overview.highlighted)
        moveOverview(*index);
}

void TerminalWindow::layoutOtherTabs()
{
    // Hidden tabs keep the layout of when they were last shown; the overview
    // shows them at the window's current size.
    const int dividerWidth = dividerPixels();
    for (std::size_t tab = 0; tab < m_tabs.size(); ++tab) {
        if (int(tab) == m_currentTab || !m_tabs[tab]->splits)
            continue;
        m_tabs[tab]->splits->layout(paneArea(), dividerWidth);
        // The cards show the panes' docks: a pane that a zoom hid shows
        // again in the overview, with its docks.
        placeTabDocks(int(tab));
    }
}

PhosphorAnimation::MotionSpec<qreal> TerminalWindow::motionSpec(const QString& curve, int durationMs, CurveCache& cache,
                                                                const char* setting, const QString& fallback)
{
    if (!cache.curve || curve != cache.spec) {
        cache.spec = curve;
        cache.curve = m_shaders.curves().tryCreate(curve);
        if (!cache.curve) {
            qCWarning(lcWindow).noquote() << setting << curve << "is not a curve; using the default" << fallback;
            if (!fallback.isEmpty())
                cache.curve = m_shaders.curves().tryCreate(fallback);
            // Only for a caller that names no default.
            if (!cache.curve)
                cache.curve = std::make_shared<PhosphorAnimation::Spring>(12.0, 1.0);
        }
    }
    PhosphorAnimation::MotionSpec<qreal> spec;
    spec.clock = m_clock.get();
    spec.profile.curve = cache.curve;
    spec.profile.duration = durationMs;
    spec.retargetPolicy = PhosphorAnimation::RetargetPolicy::PreserveVelocity;
    return spec;
}

PhosphorAnimation::MotionSpec<qreal> TerminalWindow::overviewSpec()
{
    const AnimationSettings& anim = m_settings.settings().animation;
    return motionSpec(anim.overviewCurve, anim.overviewDuration, m_overviewCurve, "Animation.overviewCurve",
                      AnimationSettings{}.overviewCurve);
}

AfterglowRender::WindowRenderer::OverviewTab TerminalWindow::prepareOtherTab(int tab, const std::vector<Pane*>* only,
                                                                             std::uint8_t backgroundAlpha,
                                                                             bool& holding, bool& animating)
{
    AfterglowRender::WindowRenderer::OverviewTab other{tab, {}, {}};
    if (tab < 0 || tab >= int(m_tabs.size()) || !m_tabs[std::size_t(tab)]->splits)
        return other;
    const Tab& owner = *m_tabs[std::size_t(tab)];
    const bool multiple = owner.splits->paneCount() > 1;
    owner.splits->forEachPane([&](Pane* p, const QRect& r) {
        if (r.isEmpty() || (only && std::find(only->begin(), only->end(), p) == only->end()))
            return;
        AfterglowRender::WindowRenderer::Pane wp;
        preparePane(p, r, wp.params, holding, animating);
        wp.snapshot = &p->snapshot();
        addPaneDocks(p, wp.params.rect, wp.docks);
        wp.params.focused = false;
        wp.params.highlighted = overviewShowing() && p == m_overview.highlighted;
        wp.params.highlightOrigin = overviewShowing() && p == m_overview.movedFrom;
        applyPaneEffectState(p, wp.params, animating);
        wp.params.cursorBlinkOn = m_blinkOn;
        wp.params.textBlinkOn = m_textBlinkOn;
        const QVariantMap overrides = applyScriptOverrides(p, wp.params, backgroundAlpha);
        const QRect shown = wp.params.rect;
        prepareOverlay(p, r, wp, holding, animating);
        if (p == owner.focused)
            other.focusedPane = int(other.panes.size());
        other.panes.push_back(std::move(wp));
        // The dim and dividers the tab had while it was current, so a tab switch
        // starts from exactly what was shown.
        addPaneShading(other.overlays, shown, multiple && p != owner.focused, overrides);
    });
    return other;
}

void TerminalWindow::applyPaneEffectState(Pane* pane, AfterglowRender::FrameBuilder::PaneParams& params,
                                          bool& animating)
{
    if (const auto pulse = m_panePulse.constFind(pane); pulse != m_panePulse.constEnd()) {
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - pulse->at).count();
        params.pulseProgress = std::clamp(seconds * 1000.0f / float(std::max(1, pulse->durationMs)), 0.0f, 1.0f);
        params.pulseEffect = pulse->effect;
        params.pulseColor = pulse->color;
        params.pulseSeed = pulse->seed;
        animating |= params.pulseProgress < 1.0f;
    }
    // A change of host, user or container animates; the first sighting does
    // not. A session pane's first sighting is that of its first frame: the
    // blank replica before it is in no context of the program's.
    if (!pane->sessionSynced()) {
        params.context = params.previousContext = 0;
        params.contextProgress = 1.0f;
        return;
    }
    const QString kind = pane->contextKind();
    const int context = kind == QLatin1String("remote") ? 1
        : kind == QLatin1String("elevated")             ? 2
        : kind == QLatin1String("container")            ? 3
                                                        : 0;
    auto known = m_paneContext.find(pane);
    if (known == m_paneContext.end()) {
        known =
            m_paneContext.insert(pane, {context, std::chrono::steady_clock::now() - std::chrono::hours(1), context});
    } else if (known->kind != context && paneEffectsAllowed()) {
        // The pack eases from the old context's mark to the new one's.
        *known = {context, std::chrono::steady_clock::now(), known->kind, PhosphorShaders::drawLegSeed()};
    } else {
        known->kind = context;
    }
    params.context = context;
    params.previousContext = known->previous;
    params.contextProgress = contextChangeProgress(known->at);
    params.contextSeed = known->seed;
    m_anyPaneAway |= context != 0;
    animating |= params.contextProgress < 1.0f;
}

void TerminalWindow::addPaneShading(std::vector<std::pair<QRect, std::uint32_t>>& shading, const QRect& shown, bool dim,
                                    const QVariantMap& overrides) const
{
    const WindowSettings& window = m_settings.settings().window;
    if (dim) {
        // The overview shader draws the cards: the dim fades out under it.
        const double overviewAmount = std::clamp(m_overview.amount.value(), 0.0, 1.0);
        const auto custom = overrides.constFind(QStringLiteral("unfocusedDim"));
        const double paneDim = custom != overrides.constEnd() ? custom->toDouble() : window.unfocusedDim;
        if (const auto alpha = std::uint8_t(std::lround(paneDim * (1.0 - overviewAmount) * 255)); alpha > 0)
            shading.emplace_back(shown, AfterglowRender::packRgba(0, 0, 0, alpha));
    }
    // Dividers follow the drawn edges, so they move with split animations.
    const QRect area = paneArea();
    const int dividerWidth = dividerPixels();
    if (shown.right() < area.right())
        shading.emplace_back(QRect(shown.right() + 1, shown.top(), dividerWidth, shown.height()), window.dividerColor);
    if (shown.bottom() < area.bottom())
        shading.emplace_back(QRect(shown.left(), shown.bottom() + 1, shown.width(), dividerWidth), window.dividerColor);
}

void TerminalWindow::updateAudioCapture()
{
    // An event chain that reads audio needs it only while it shows: an
    // overview pack must not keep capture running while the overview is shut.
    m_audioCapturing = m_audioUse.alwaysOn || m_audioUse.pushed || (m_audioUse.overview && overviewShowing())
        || (m_audioUse.tabTransition && m_tabTransition.progress.isAnimating())
        || (m_audioUse.paneEffects && m_paneEffectsShowing)
        || (m_audioUse.overlayTransition
            && std::any_of(m_overlayFades.begin(), m_overlayFades.end(), [](const auto& fade) {
                   return fade.second.progress.isAnimating();
               }));
    m_audio.setActive(this, m_audioCapturing && isExposed() && visibility() != QWindow::Minimized);
}

QVariantMap TerminalWindow::applyScriptOverrides(Pane* pane, AfterglowRender::FrameBuilder::PaneParams& params,
                                                 std::uint8_t backgroundAlpha) const
{
    QVariantMap overrides = scriptOverrides(pane);
    const auto blink = overrides.constFind(QStringLiteral("cursorBlink"));
    params.cursorBlinkOverride = blink != overrides.constEnd() ? int(blink->toBool()) : -1;
    const auto opacity = overrides.constFind(QStringLiteral("backgroundOpacity"));
    params.backgroundAlpha = opacity != overrides.constEnd()
        ? std::uint8_t(std::lround(std::clamp(opacity->toDouble(), 0.0, 1.0) * 255))
        : backgroundAlpha;
    return overrides;
}

void TerminalWindow::keepOrDrawSeed(float& seed, bool continues)
{
    if (!continues)
        seed = PhosphorShaders::drawLegSeed();
}

void TerminalWindow::startTabTransition(int from, int to)
{
    if (!m_tabTransitionAvailable || from == to || from < 0 || from >= int(m_tabs.size()) || overviewShowing()
        || !isExposed())
        return;
    const AnimationSettings& anim = m_settings.settings().animation;
    m_tabTransition.from = m_tabs[std::size_t(from)]->id;
    m_tabTransition.direction = to > from ? 1.0f : -1.0f;
    // Each switch starts again from the tab being left: a new seed.
    m_tabTransition.seed = PhosphorShaders::drawLegSeed();
    m_tabTransition.progress.start(
        0.0, 1.0,
        motionSpec(anim.tabCurve, anim.tabDuration, m_tabCurve, "Animation.tabCurve", AnimationSettings{}.tabCurve));
    m_tabTransition.startedAt = std::chrono::steady_clock::now();
}

bool TerminalWindow::paneEffectsAllowed() const
{
    return m_paneEffectsAvailable && m_settings.settings().animation.splits && !overviewShowing()
        && !m_tabTransition.progress.isAnimating() && isExposed();
}

float TerminalWindow::paneEffectProgress(std::chrono::steady_clock::time_point at) const
{
    return progressSince(at, m_settings.settings().animation.paneEffectDuration);
}

float TerminalWindow::contextChangeProgress(std::chrono::steady_clock::time_point at) const
{
    return progressSince(at, m_settings.settings().animation.contextDuration);
}

void TerminalWindow::advancePaneEffects(bool& animating)
{
    AfterglowRender::WindowRenderer::PaneEffects effects;
    if (!m_paneEffectsAvailable) {
        // The pack is off or did not compile: nothing it would draw is pending.
        m_paneOpening.clear();
        m_panePulse.clear();
        m_closingPane.reset();
    }
    for (auto it = m_paneOpening.begin(); it != m_paneOpening.end();) {
        if (paneEffectProgress(it->at) >= 1.0f)
            it = m_paneOpening.erase(it);
        else {
            effects.active = effects.moving = true;
            ++it;
        }
    }
    // The ghost belongs to the tab it closed in: a switch away ends it.
    if (m_closingPane
        && (paneEffectProgress(m_closingPane->at) >= 1.0f || !m_splits || m_currentTab >= int(m_tabs.size())
            || m_tabs[std::size_t(m_currentTab)]->id != m_closingPane->tab)) {
        m_closingPane.reset();
    }
    // Context changes animate, and panes away from here keep their mark.
    for (const auto& context : std::as_const(m_paneContext)) {
        if (contextChangeProgress(context.at) < 1.0f)
            effects.active = effects.moving = true;
    }
    // The frame that marks a pane away is part of the effects that
    // Animation.splits=false turns off.
    if (m_anyPaneAway && m_paneEffectsAvailable && m_settings.settings().animation.splits)
        effects.active = true;
    const bool overview = overviewShowing();
    for (auto it = m_panePulse.begin(); it != m_panePulse.end();) {
        const float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - it->at).count();
        if (seconds * 1000.0f >= float(it->durationMs)) {
            it = m_panePulse.erase(it);
            continue;
        }
        // A pulse moves only while its pane is drawn: in another tab, or hidden
        // by a zoom, it waits out its time without asking for frames.
        const bool drawn = overview || (tabOf(it.key()) == m_currentTab && m_splits && m_splits->isVisible(it.key()));
        if (drawn)
            effects.active = effects.moving = true;
        ++it;
    }
    if (m_closingPane) {
        AfterglowRender::WindowRenderer::Pane ghost;
        ghost.snapshot = m_closingPane->snapshot.get();
        ghost.params.rect = m_closingPane->rect;
        ghost.params.contentOrigin = m_closingPane->contentOrigin;
        for (const auto& [snapshot, rect] : m_closingPane->docks)
            ghost.docks.push_back({snapshot.get(), rect});
        ghost.params.focused = false;
        ghost.params.backgroundAlpha = m_closingPane->backgroundAlpha;
        ghost.params.signals = m_closingPane->signals;
        ghost.params.shaderParameters = m_closingPane->shaderParameters;
        effects.closing = ghost;
        effects.closingProgress = paneEffectProgress(m_closingPane->at);
        effects.closingSeed = m_closingPane->seed;
        effects.active = effects.moving = true;
    }
    animating |= effects.moving;
    m_paneEffectsShowing = effects.active;
    m_renderer->setPaneEffects(std::move(effects));
}

void TerminalWindow::advanceTabTransition(std::uint8_t backgroundAlpha, bool& holding, bool& animating)
{
    AfterglowRender::WindowRenderer::TabTransition transition;
    const bool wasAnimating = m_tabTransition.progress.isAnimating();
    if (m_tabTransition.progress.isAnimating()) {
        m_tabTransition.progress.advance();
        const auto from = std::find_if(m_tabs.begin(), m_tabs.end(), [&](const auto& tab) {
            return tab->id == m_tabTransition.from;
        });
        // A tab closed during its own switch has nothing left to show.
        if (from == m_tabs.end() || int(from - m_tabs.begin()) == m_currentTab) {
            m_tabTransition.progress.cancel();
        } else if (m_tabTransition.progress.isAnimating()) {
            // Only the tab being left is drawn: lay out that one at the window's size.
            if ((*from)->splits)
                (*from)->splits->layout(paneArea(), dividerPixels());
            transition = {true,
                          float(m_tabTransition.progress.value()),
                          m_tabTransition.direction,
                          m_tabTransition.startedAt,
                          prepareOtherTab(int(from - m_tabs.begin()), nullptr, backgroundAlpha, holding, animating),
                          m_tabTransition.seed};
            animating = true;
        }
    }
    // The tab that the switch left is no longer drawn: nobody sees its panes
    // now. Queued: this runs within a frame.
    if (wasAnimating && !m_tabTransition.progress.isAnimating()) {
        QMetaObject::invokeMethod(this, &TerminalWindow::updatePaneVisibility, Qt::QueuedConnection);
    }
    m_renderer->setTabTransition(std::move(transition));
}

bool TerminalWindow::overviewOpensOn(const Pane* pane) const
{
    if (!m_overviewAvailable || !m_splits || !pane)
        return false;
    // The overview takes the keyboard: not while a dialog or the chrome has it.
    if (m_scriptDialog || m_controller->wantsKeyboard())
        return false;
    // Refused before the unzoom in openOverview, which would snap the panes:
    // the pane is no card with no room to draw.
    if (paneArea().isEmpty())
        return false;
    bool found = false;
    for (std::size_t tab = 0; tab < m_tabs.size() && !found; ++tab) {
        if (!m_tabs[tab]->splits)
            continue;
        m_tabs[tab]->splits->forEachPane([&](Pane* p, const QRect&) {
            if (p == pane)
                found = true;
        });
    }
    return found;
}

bool TerminalWindow::openOverview()
{
    if (m_overview.open || !overviewOpensOn(m_focused))
        return false;
    const bool fresh = !overviewShowing();
    const auto before = overviewPanes();
    // Every tab shows all of its panes; closing zooms them again.
    m_overview.zoomed.clear();
    for (std::size_t tab = 0; tab < m_tabs.size(); ++tab) {
        SplitTree* tree = m_tabs[tab]->splits.get();
        Pane* zoomed = tree ? tree->zoomedPane() : nullptr;
        if (!zoomed)
            continue;
        m_overview.zoomed.emplace_back(zoomed);
        if (int(tab) == m_currentTab)
            setPaneZoom(nullptr);
        else
            tree->setZoomedPane(nullptr);
    }
    m_overview.open = true;
    // The cards of a previous open were drawn for other positions: a pick
    // that arrives from them says nothing about this open.
    m_overviewPick.reset();
    m_overviewPickFresh = false;
    m_overviewPickPoint.reset();
    m_overviewPickSerial = 0;
    m_overviewAppliedSerial = 0;
    m_overviewHoverPending = false;
    m_overviewHoverSinceSerial = 0;
    m_overviewChooseAt.reset();
    m_overviewChooseSerial = 0;
    m_overviewWasMoving = false;
    m_overviewLastPanes.clear();
    (void)m_renderer->takeOverviewCard();
    // Not laid out since a new tab, a split or the unzoom above: the current
    // tab's cards would have no rectangles, and the focused one none to find.
    ensureLayout();
    layoutOtherTabs();
    const auto panes = overviewPanes();
    const auto focused = std::find(panes.begin(), panes.end(), m_focused.data());
    if (focused == panes.end()) {
        // Not among the cards after all (a rectangle too small to lay out):
        // zoom again. The panes snap back, with no easing.
        m_overview.open = false;
        restoreOverviewZooms(nullptr);
        // The layout above set the overview's arrow.
        applyPointerShape();
        return false;
    }
    m_overviewWheel = 0;
    // The overview draws over every tab: a switch still running ends here.
    m_tabTransition.progress.cancel();
    // Cards in other tabs can be seen now (mode 2033).
    updatePaneVisibility();
    cancelKeyMode();
    stopCopyMode();
    stopUrlMode();
    stopUnicodeInput();
    if (fresh) {
        // Hidden tabs were laid out again at the window's size: their cards
        // start there, not from where they were when last shown.
        for (std::size_t tab = 0; tab < m_tabs.size(); ++tab) {
            if (int(tab) == m_currentTab || !m_tabs[tab]->splits)
                continue;
            m_tabs[tab]->splits->forEachPane([this](Pane* p, const QRect&) {
                motion(p).rectKnown = false;
            });
        }
    }
    m_overview.original = m_focused;
    m_overview.highlighted = m_focused;
    // The highlight has not moved yet: it fades from no pane.
    m_overview.movedFrom = nullptr;
    const auto spec = overviewSpec();
    // Reopening while it closes continues from where it is, with the seed of
    // that motion. An open from rest is a new one.
    keepOrDrawSeed(m_overview.changeSeed, m_overview.amount.isAnimating());
    keepOrDrawSeed(m_overview.moveSeed, m_overview.position.isAnimating());
    m_overview.amount.start(m_overview.amount.value(), 1.0, spec);
    const int index = int(focused - panes.begin());
    if (fresh) {
        m_overview.positionTarget = index;
        m_overview.position.start(index, index, spec);
    } else {
        // The short way round: the position may have counted on past many turns.
        const qreal now = rebased(m_overview.position.value(), before, panes);
        m_overview.positionTarget = shortWay(now, index, int(panes.size()));
        m_overview.position.start(now, m_overview.positionTarget, spec);
    }
    m_overview.changedAt = m_overview.movedAt = std::chrono::steady_clock::now();
    m_controller->setOverviewShowing(true);
    updateKeyMode();
    // The window docks that hide in the overview go now. A reopen while the
    // close still eased out finds them hidden.
    if (fresh)
        overviewDocksChanged();
    // Opened from the keyboard: the pointer shows what a click does now. A
    // dock item under it that went hears that the pointer left.
    applyPointerShape();
    // The pack says where the cards are: ask it for the one under the pointer
    // without moving the initial keyboard highlight.
    m_overviewLastPanes = panes;
    requestOverviewCardPick(false, true);
    Q_EMIT overviewChanged(m_id, overviewState());
    scheduleRender();
    return true;
}

void TerminalWindow::restoreOverviewZooms(Pane* target)
{
    // Each zoom goes back to the tab that holds it now, onto the target when
    // the target is in that tab.
    const int targetTab = target ? tabOf(target) : -1;
    for (const QPointer<Pane>& zoomed : std::exchange(m_overview.zoomed, {})) {
        const int tab = zoomed ? tabOf(zoomed) : -1;
        if (tab < 0)
            continue;
        Pane* pane = tab == targetTab ? target : zoomed.data();
        if (tab == m_currentTab) {
            setPaneZoom(pane);
        } else {
            // The panes that the zoom hides again hide their docks too.
            m_tabs[std::size_t(tab)]->splits->setZoomedPane(pane);
            placeTabDocks(tab);
            scheduleSessionLayout();
        }
    }
}

void TerminalWindow::closeOverview(Pane* chosen)
{
    if (!m_overview.open)
        return;
    const auto before = overviewPanes();
    m_overview.open = false;
    Pane* target =
        chosen && std::find(before.begin(), before.end(), chosen) != before.end() ? chosen : m_overview.original.data();
    restoreOverviewZooms(target);
    if (target) {
        const int tab = tabOf(target);
        if (tab >= 0 && tab != m_currentTab) {
            // Switch the tab now, so the cards close onto the chosen tab's
            // layout and that tab shows when the close has finished, instead
            // of the tab the overview opened on, then a switch. A hidden
            // window has no frames to close with: show it here, as revealPane
            // does.
            switchTab(tab);
            setFocusedPane(target);
            if (!isExposed())
                bringToFront();
        } else if (tab >= 0) {
            setFocusedPane(target);
        }
    }
    const auto spec = overviewSpec();
    keepOrDrawSeed(m_overview.changeSeed, m_overview.amount.isAnimating());
    const bool highlightMoving = m_overview.position.isAnimating();
    m_overview.amount.start(m_overview.amount.value(), 0.0, spec);
    // The zooms can take cards away: count from the card the deck shows.
    const auto after = overviewPanes();
    if (const auto at = std::find(after.begin(), after.end(), target); at != after.end()) {
        // The chosen card, the short way round from where the deck is.
        const qreal now = rebased(m_overview.position.value(), before, after);
        m_overview.positionTarget = shortWay(now, int(at - after.begin()), int(after.size()));
        m_overview.position.start(now, m_overview.positionTarget, spec);
    }
    m_overview.changedAt = std::chrono::steady_clock::now();
    // The card it closes onto stays highlighted until the close ends
    // (advanceOverview). A highlight that goes to it from another card fades
    // from there, as a move does. A fade that still runs toward it goes on.
    if (target != m_overview.highlighted) {
        m_overview.movedFrom = m_overview.highlighted;
        m_overview.movedAt = m_overview.changedAt;
        keepOrDrawSeed(m_overview.moveSeed, highlightMoving);
    }
    if (m_overview.movedFrom == target)
        m_overview.movedFrom = nullptr;
    m_overview.highlighted = target;
    m_overview.original = nullptr;
    // The pointer is no longer over a card: the packs drew the deck for the
    // cards of this open.
    m_overviewPick.reset();
    m_overviewPickFresh = false;
    m_overviewPickPoint.reset();
    m_overviewPickSerial = 0;
    m_overviewAppliedSerial = 0;
    m_overviewHoverPending = false;
    m_overviewHoverSinceSerial = 0;
    m_overviewChooseAt.reset();
    m_overviewChooseSerial = 0;
    m_overviewWasMoving = false;
    m_overviewLastPanes.clear();
    // A script key mode that drove the overview goes with it, so its next
    // key reaches the shell (a click closes the overview without the script).
    std::optional<QString> endedMode;
    if (m_scriptKeyMode && m_scriptKeyMode->withOverview) {
        endedMode = m_scriptKeyMode->owner;
        m_scriptKeyMode.reset();
    }
    m_keyMode = {};
    updateKeyMode();
    updatePaneVisibility();
    applyPointerShape();
    Q_EMIT overviewChanged(m_id, overviewState());
    if (endedMode)
        Q_EMIT scriptKeyModeEnded(*endedMode, m_id, QStringLiteral("overview"));
    scheduleRender();
}

void TerminalWindow::overviewHidden()
{
    // The overview opened again before this ran: it still shows.
    if (overviewShowing())
        return;
    m_controller->setOverviewShowing(false);
    overviewDocksChanged();
    // A dock item can be under a pointer that does not move.
    applyPointerShape();
}

void TerminalWindow::overviewDocksChanged()
{
    // Assistive technology hears that these docks went or came, and where
    // their items are now.
    bool any = false;
    for (const auto& dock : m_docks) {
        if (dock->hidesInOverview() && !dock->rect().isEmpty())
            any = true;
    }
    if (!any)
        return;
    windowAccessibilityChanged(this);
    for (const auto& dock : m_docks) {
        if (dock->hidesInOverview() && !dock->rect().isEmpty())
            dockAccessibilityChanged(dock.get());
    }
}

void TerminalWindow::moveOverview(int index, int direction)
{
    const auto panes = overviewPanes();
    if (!m_overview.open || panes.empty())
        return;
    const int count = int(panes.size());
    index = ((index % count) + count) % count;
    if (panes[std::size_t(index)] == m_overview.highlighted)
        return;
    const auto at = std::find(panes.begin(), panes.end(), m_overview.highlighted.data());
    const int current = at == panes.end() ? 0 : int(at - panes.begin());
    // The position keeps counting, so wrapping round carries the deck on.
    int delta = ((index - current) % count + count) % count;
    if (direction < 0 || (direction == 0 && delta * 2 > count))
        delta -= count;
    m_overview.positionTarget += delta;
    keepOrDrawSeed(m_overview.moveSeed, m_overview.position.isAnimating());
    m_overview.movedFrom = m_overview.highlighted;
    m_overview.highlighted = panes[std::size_t(index)];
    m_overview.movedAt = std::chrono::steady_clock::now();
    // The highlight changed (cards may lift or a carousel may turn), so the
    // previous pick is no longer guaranteed fresh.
    m_overviewPickFresh = false;
    scheduleRender();
}

void TerminalWindow::rebaseOverview(const std::vector<Pane*>& before)
{
    if (!overviewShowing())
        return;
    const auto after = overviewPanes();
    const qreal value = m_overview.position.value();
    const qreal now = rebased(value, before, after);
    if (now == value)
        return;
    // The motion goes on toward the highlighted card, the short way round
    // from where the deck is now: also while the overview closes, when no
    // frame aims it again (advanceOverview).
    const auto at = std::find(after.begin(), after.end(), m_overview.highlighted.data());
    if (at != after.end())
        m_overview.positionTarget = shortWay(now, int(at - after.begin()), int(after.size()));
    else
        m_overview.positionTarget += now - value;
    m_overview.position.start(now, m_overview.positionTarget, overviewSpec());
}

void TerminalWindow::moveOverviewToward(SplitTree::Neighbor direction)
{
    const auto panes = overviewPanes();
    if (!m_overview.open || panes.empty())
        return;
    const auto at = std::find(panes.begin(), panes.end(), m_overview.highlighted.data());
    const int current = at == panes.end() ? 0 : int(at - panes.begin());
    if (m_overviewByDirection) {
        // The pack draws the panes where they are in their tabs: the
        // highlight goes to the pane that shows in the direction, and stays
        // when there is none. It takes the short way there in the count.
        if (const int index = overviewNeighbor(overviewLayout(), current, direction, paneArea().size()); index >= 0)
            moveOverview(index);
        return;
    }
    if (direction == SplitTree::Neighbor::Left || direction == SplitTree::Neighbor::Right) {
        const int step = direction == SplitTree::Neighbor::Right ? 1 : -1;
        moveOverview(current + step, step);
        return;
    }
    // The first pane of the previous or next tab, wrapping round.
    const bool down = direction == SplitTree::Neighbor::Down;
    const int count = int(panes.size());
    const int here = tabOf(panes[std::size_t(current)]);
    int index = current;
    for (int step = 1; step <= count; ++step) {
        const int candidate = ((current + (down ? step : -step)) % count + count) % count;
        if (tabOf(panes[std::size_t(candidate)]) != here) {
            index = candidate;
            break;
        }
    }
    // Up lands on the first pane of that tab, as Down does.
    const int tab = tabOf(panes[std::size_t(index)]);
    while (index > 0 && tabOf(panes[std::size_t(index - 1)]) == tab)
        --index;
    moveOverview(index, down ? 1 : -1);
}

void TerminalWindow::overviewKey(QKeyEvent* e)
{
    // A keyboard choice supersedes any in-flight hover pick.
    m_overviewHoverPending = false;
    m_overviewHoverSinceSerial = m_overviewPickSerial + 1;
    // Key sequences and key tables first, as outside the overview: a pending
    // prefix or an open key table takes its keys, so a table can bind
    // Escape, Space or the pane_overview key itself. The first key of a root
    // sequence starts a prefix here too, even a key that moves the highlight.
    const bool chordWasActive = m_keyMode.active();
    const auto chord = m_settings.settings().keyModes.press(e, m_keyMode, m_keyModeClock.elapsed(), bindingBaseKey(e));
    if (chordWasActive || m_keyMode.active())
        updateKeyMode();
    if (chord.consumed) {
        if (chord.target == Keybinds::token(Action::PaneOverview)) {
            closeOverview(nullptr);
        } else if (chord.target.startsWith(Keybinds::ScriptPrefix)) {
            // As handleShortcut runs it, for the pane of the highlighted
            // card: the one that the user looks at. A held key does not run
            // it again.
            if (!e->isAutoRepeat())
                runScriptCommand(chord.target.mid(Keybinds::ScriptPrefix.size()), m_overview.highlighted.data(),
                                 QStringLiteral("key"));
        }
        // An action or text would go to the panes, which the cards cover.
        // A key table stays open, as outside the overview.
        return;
    }
    if (e->key() == Qt::Key_Escape
        || m_settings.settings().keybinds.match(e, bindingBaseKey(e)) == Action::PaneOverview) {
        closeOverview(nullptr);
        return;
    }
    const auto panes = overviewPanes();
    const auto at = std::find(panes.begin(), panes.end(), m_overview.highlighted.data());
    const int current = at == panes.end() ? 0 : int(at - panes.begin());
    // Shift is part of Backtab and of the digits on some layouts: only
    // Control, Alt and Meta make another key of these.
    const bool noMods = (e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == Qt::NoModifier;
    if (!noMods)
        return;
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space) {
        closeOverview(m_overview.highlighted);
    } else if (e->key() == Qt::Key_Backtab) {
        moveOverview(current - 1, -1);
    } else if (e->key() == Qt::Key_Tab) {
        moveOverview(current + 1, 1);
    } else if (const auto direction = overviewDirection(e->key())) {
        moveOverviewToward(*direction);
    } else if (e->key() == Qt::Key_Home) {
        moveOverview(0);
    } else if (e->key() == Qt::Key_End) {
        moveOverview(int(panes.size()) - 1);
    } else if (e->key() >= Qt::Key_1 && e->key() <= Qt::Key_9 && e->key() - Qt::Key_1 < int(panes.size())) {
        closeOverview(panes[std::size_t(e->key() - Qt::Key_1)]);
    }
}

void TerminalWindow::advanceOverview(bool& animating)
{
    if (overviewShowing())
        layoutOtherTabs();
    const auto panes = overviewPanes();
    if (m_overview.open) {
        // A tab switch or a closed pane can take the overview's panes away.
        if (panes.empty()
            || (std::find(panes.begin(), panes.end(), m_overview.highlighted.data()) == panes.end()
                && std::find(panes.begin(), panes.end(), m_overview.original.data()) == panes.end())) {
            closeOverview(nullptr);
        } else if (std::find(panes.begin(), panes.end(), m_overview.highlighted.data()) == panes.end()) {
            m_overview.highlighted = m_overview.original;
        }
    }
    if (m_overview.open && !panes.empty()) {
        // Panes opened or closed meanwhile shift the indices: keep the target
        // on the highlighted card, the short way round.
        const int count = int(panes.size());
        const auto at = std::find(panes.begin(), panes.end(), m_overview.highlighted.data());
        const int index = int(at - panes.begin());
        const int heading =
            int(std::lround(std::fmod(std::fmod(m_overview.positionTarget, count) + count, count))) % count;
        if (heading != index) {
            int delta = ((index - heading) % count + count) % count;
            if (delta * 2 > count)
                delta -= count;
            m_overview.positionTarget += delta;
        }
        const qreal target = m_overview.positionTarget;
        if (target != m_overview.position.to() || !m_overview.position.isAnimating()) {
            if (m_overview.position.isAnimating())
                m_overview.position.retarget(target);
            else if (m_overview.position.value() != target)
                m_overview.position.start(m_overview.position.value(), target, overviewSpec());
        }
    }
    m_overview.amount.advance();
    m_overview.position.advance();
    const bool moving = m_overview.amount.isAnimating() || m_overview.position.isAnimating();
    animating |= moving;
    if (m_overview.open) {
        const bool packAnimated = m_renderer->overviewAnimated();
        const bool panesChanged = panes != m_overviewLastPanes;
        if (panesChanged)
            m_overviewLastPanes = panes;
        const bool settled = m_overviewWasMoving && !moving;
        if (moving || packAnimated || settled || panesChanged) {
            m_overviewPickFresh = false;
            // Refresh the card under a resting pointer while cards move (and
            // unconditionally once motion settles or panes change), without
            // moving the highlight so a turning carousel never chases the
            // pointer.
            if (!m_overviewChooseSerial && (settled || panesChanged || !m_renderer->overviewCardPickPending()))
                requestOverviewCardPick(false, true);
        }
        m_overviewWasMoving = moving;
    } else {
        m_overviewWasMoving = false;
        m_overviewLastPanes.clear();
    }
    const bool showing = overviewShowing();
    if (m_overview.wasShowing && !showing) {
        // The close has finished: other tabs' cards are hidden again, and
        // the docks that the overview hid show. Not inside this frame, which
        // has started on the current tab's layout.
        QMetaObject::invokeMethod(
            this,
            [this] {
                updatePaneVisibility();
                overviewHidden();
            },
            Qt::QueuedConnection);
    }
    if (!showing)
        m_overview.highlighted = nullptr;
    m_overview.wasShowing = showing;
}

} // namespace Afterglow
