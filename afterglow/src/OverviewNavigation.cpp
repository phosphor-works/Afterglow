// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "OverviewNavigation.h"

#include <QRectF>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Afterglow {

namespace {

struct FlatGrid
{
    int firstTab = 0;
    int tabs = 1;
    int columns = 1;
    int rows = 1;
    double cellX = 1.0;
    double cellY = 1.0;
    double scale = 1.0;
    double areaCenterX = 0.0;
    double areaCenterY = 0.0;
    double gridCenterX = 0.0;
    double gridCenterY = 0.0;
};

FlatGrid computeFlatGrid(const std::vector<OverviewCard>& cards, const QSize& window,
                         const OverviewLayoutParams& params)
{
    FlatGrid g;
    const double resX = std::max(1.0, double(window.width()));
    const double resY = std::max(1.0, double(window.height()));
    g.firstTab = cards.front().tab;

    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    for (const OverviewCard& card : cards) {
        if (card.tab == g.firstTab) {
            minX = std::min(minX, double(card.rect.x()));
            minY = std::min(minY, double(card.rect.y()));
            maxX = std::max(maxX, double(card.rect.x() + card.rect.width()));
            maxY = std::max(maxY, double(card.rect.y() + card.rect.height()));
        }
    }
    const double areaW = std::max(maxX - minX, 1.0);
    const double areaH = std::max(maxY - minY, 1.0);

    g.tabs = std::max(cards.back().tab - g.firstTab + 1, 1);
    g.columns = 1;
    while (g.columns * g.columns < g.tabs)
        ++g.columns;
    g.rows = (g.tabs + g.columns - 1) / g.columns;

    const double badgePad = std::min(40.0, resY * 0.06);
    const double usableX = resX * (1.0 - 2.0 * params.margin);
    const double usableY = std::max(1.0, resY * (1.0 - 2.0 * params.margin) - badgePad);
    g.cellX = usableX / double(g.columns);
    g.cellY = usableY / double(g.rows);
    g.scale = std::min(g.cellX / areaW, g.cellY / areaH) * (g.tabs > 1 ? 1.0 - params.tabGap : 1.0);
    g.areaCenterX = (minX + maxX) * 0.5;
    g.areaCenterY = (minY + maxY) * 0.5;
    g.gridCenterX = resX * 0.5;
    g.gridCenterY = resY * 0.5 - badgePad * 0.5;
    return g;
}

QRectF cardRectInGrid(const OverviewCard& card, const FlatGrid& g, const QSize& window, int currentTab, double amount,
                      double focus, const OverviewLayoutParams& params)
{
    const double resX = std::max(1.0, double(window.width()));
    const double rx = double(card.rect.x());
    const double ry = double(card.rect.y());
    const double rw = double(card.rect.width());
    const double rh = double(card.rect.height());

    const double inWinCenterX = rx + double(card.tab - currentTab) * resX + rw * 0.5;
    const double inWinCenterY = ry + rh * 0.5;

    const int tab = card.tab - g.firstTab;
    const int row = tab / g.columns;
    const int inRow = row == g.rows - 1 ? g.tabs - row * g.columns : g.columns;
    const double slotX = double(tab % g.columns) - double(inRow - 1) * 0.5;
    const double slotY = double(row) - double(g.rows - 1) * 0.5;

    const double centerX = g.gridCenterX + slotX * g.cellX + (rx + rw * 0.5 - g.areaCenterX) * g.scale;
    const double centerY = g.gridCenterY + slotY * g.cellY + (ry + rh * 0.5 - g.areaCenterY) * g.scale;

    double sizeX = std::max(rw * g.scale - params.gap, 1.0);
    double sizeY = std::max(rh * g.scale - params.gap, 1.0);
    sizeX += std::min(sizeX * params.lift, params.gap) * focus;
    sizeY += std::min(sizeY * params.lift, params.gap) * focus;

    const double centerNowX = inWinCenterX + (centerX - inWinCenterX) * amount;
    const double centerNowY = inWinCenterY + (centerY - inWinCenterY) * amount;
    const double sizeNowX = std::max(rw + (sizeX - rw) * amount, 1.0);
    const double sizeNowY = std::max(rh + (sizeY - rh) * amount, 1.0);
    return QRectF(centerNowX - sizeNowX * 0.5, centerNowY - sizeNowY * 0.5, sizeNowX, sizeNowY);
}

} // namespace

int overviewNeighbor(const std::vector<OverviewCard>& cards, int current, SplitTree::Neighbor direction,
                     const QSize& window)
{
    if (current < 0 || current >= int(cards.size()) || window.isEmpty())
        return -1;
    // The grid of tabs, as flat_overview.glsl lays it out. The cards are in
    // tab order, so the first and the last give the tabs that have cards.
    const int first = cards.front().tab;
    const int tabs = cards.back().tab - first + 1;
    int columns = 1;
    while (columns * columns < tabs)
        ++columns;
    const int rows = (tabs + columns - 1) / columns;
    // Where a card is among the tabs: its rectangle in its tab, moved to its
    // tab's cell. A cell has the size of the window, so the distances
    // between panes of two tabs compare with those inside one tab.
    auto placed = [&](const OverviewCard& card) {
        const int rank = card.tab - first;
        const int row = rank / columns;
        const int inRow = row == rows - 1 ? tabs - row * columns : columns;
        const double column = rank % columns + (columns - inRow) * 0.5;
        return QRectF(card.rect).translated(column * window.width(), double(row) * window.height());
    };
    const QRectF from = placed(cards[std::size_t(current)]);
    // SplitTree::neighbor()'s rule: a pane that lies wholly past this one's
    // edge, the nearest first, and among equals the one most in line.
    auto score = [&](const QRectF& to) {
        double along = 0, across = 0;
        switch (direction) {
        case SplitTree::Neighbor::Left:
            along = from.left() - to.right();
            across = std::abs(to.center().y() - from.center().y());
            break;
        case SplitTree::Neighbor::Right:
            along = to.left() - from.right();
            across = std::abs(to.center().y() - from.center().y());
            break;
        case SplitTree::Neighbor::Up:
            along = from.top() - to.bottom();
            across = std::abs(to.center().x() - from.center().x());
            break;
        case SplitTree::Neighbor::Down:
            along = to.top() - from.bottom();
            across = std::abs(to.center().x() - from.center().x());
            break;
        }
        // A pane that touches the edge is past it, as for the whole pixels of
        // SplitTree: panes with no divider between them, and the panes at
        // the facing edges of two tabs.
        return along >= 0 ? (along + 1) * 4 + across : -1.0;
    };
    // A pane of this tab first: a far pane of the tab must not lose to a
    // near pane of the next tab.
    for (const bool sameTab : {true, false}) {
        int best = -1;
        double bestScore = std::numeric_limits<double>::max();
        for (int i = 0; i < int(cards.size()); ++i) {
            if (i == current || (cards[std::size_t(i)].tab == cards[std::size_t(current)].tab) != sameTab)
                continue;
            const double s = score(placed(cards[std::size_t(i)]));
            if (s >= 0 && s < bestScore) {
                bestScore = s;
                best = i;
            }
        }
        if (best >= 0)
            return best;
    }
    return -1;
}

QRectF overviewCardRect(const std::vector<OverviewCard>& cards, int index, const QSize& window, int currentTab,
                        double amount, double focus, const OverviewLayoutParams& params)
{
    if (cards.empty() || index < 0 || index >= int(cards.size()) || window.isEmpty())
        return {};
    const FlatGrid g = computeFlatGrid(cards, window, params);
    return cardRectInGrid(cards[std::size_t(index)], g, window, currentTab, amount, focus, params);
}

} // namespace Afterglow
