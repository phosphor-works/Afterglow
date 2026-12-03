// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC

// The tab bar. Tabs share the width between a minimum and a maximum; past
// that the bar scrolls (mouse wheel) and keeps the current tab in view.
// Press a tab to switch to it. Drag inside the bar to reorder, or outside
// to detach. Middle-click closes, double-click renames, right-click opens
// its menu. Double-clicking the empty bar opens a new tab.
QQC.ToolBar {
    id: bar

    required property QtObject controller

    SystemPalette {
        id: systemPalette
    }

    readonly property color ink: systemPalette.windowText
    // The badge of an agent session's window (ChromeController::agentMarker),
    // which gives both or neither.
    readonly property var agent: controller.agentMarker || ({})
    readonly property string agentLabel: agent.label || ""
    readonly property color agentColor: agent.color ?? "transparent"
    readonly property int count: controller.tabTitles.length
    readonly property real minTab: 110
    readonly property real maxTab: 220
    // The tabs start after the badge.
    readonly property real stripX: agentBadge.visible ? agentBadge.x + agentBadge.width + 6 : 0
    readonly property real available: width - stripX - addButton.width - 4
    readonly property real tabWidth: Math.max(minTab, Math.min(maxTab, available / Math.max(1, count)))

    // Dragging: the tab being moved, where it would land, and where it is drawn.
    property int dragFrom: -1
    property int dragTo: -1
    property real dragX: 0
    // The pointer in the bar, where the tab was grabbed, and whether it is
    // outside the bar, where a release opens a new window.
    property real dragPointerX: 0
    property real dragPointerY: 0
    property real dragGrab: 0
    property real dragGrabY: 0
    property bool detaching: false
    // The pointer reached the window's edge and the compositor took the drag
    // as a system drag, which draws the tab beyond the window too.
    property bool systemDragging: false
    readonly property string dragTitle: dragFrom >= 0 && dragFrom < controller.tabTitles.length ? controller.tabTitles[dragFrom] : ""
    // The tabs moved under the press (onTabsMoved): no drag until the next one.
    property bool dragCut: false
    // Set for the frame a move lands in, so tabs take their new places at once.
    property bool settling: false
    // How long the strip scrolls and a tab slides to its new place.
    readonly property int scrollDuration: 120
    readonly property int slideDuration: 140
    // What revealCurrent last saw, so a title change alone does not scroll.
    property int revealedTab: -1
    property int revealedCount: -1
    // Double-clicks, from two presses: the window passes both on as presses.
    property double lastPress: 0
    property int lastPressTab: -2

    // True when this press, on tab @p index (-1 for the empty bar), is the
    // second of a double-click.
    function secondClick(index: int): bool {
        const now = Date.now();
        const second = lastPressTab === index && now - lastPress < Qt.styleHints.mouseDoubleClickInterval;
        lastPress = second ? 0 : now;
        lastPressTab = index;
        return second;
    }

    padding: 0

    // The colour for a context kind: elevated, remote or container.
    function contextColor(kind: string): color {
        return kind === "elevated" ? controller.badColor : kind === "remote" ? controller.warnColor : systemPalette.highlight;
    }

    // Where tab @p i is drawn while another is being dragged.
    function slotOf(i: int): int {
        if (dragFrom < 0 || i === dragFrom)
            return i;
        if (dragFrom < dragTo && i > dragFrom && i <= dragTo)
            return i - 1;
        if (dragTo < dragFrom && i >= dragTo && i < dragFrom)
            return i + 1;
        return i;
    }

    // True where a release detaches the tab: outside the bar, by the distance
    // a press must move before it is a drag.
    function outsideBar(x: real, y: real): bool {
        const margin = Qt.styleHints.startDragDistance;
        return x < -margin || x > width + margin || y < -margin || y > height + margin;
    }

    function endDrag() {
        dragFrom = -1;
        dragTo = -1;
        detaching = false;
    }

    function revealCurrent() {
        const left = controller.currentTab * tabWidth;
        if (left < strip.contentX)
            strip.contentX = left;
        else if (left + tabWidth > strip.contentX + strip.width)
            strip.contentX = left + tabWidth - strip.width;
    }

    // Scroll to the current tab when it or the number of tabs changes. Titles
    // also emit tabsChanged, and they must not undo the user's wheel scroll.
    Connections {
        target: bar.controller
        function onTabsChanged() {
            const current = bar.controller.currentTab;
            const count = bar.controller.tabTitles.length;
            if (current === bar.revealedTab && count === bar.revealedCount)
                return;
            bar.revealedTab = current;
            bar.revealedCount = count;
            Qt.callLater(bar.revealCurrent);
        }
        // Show Tab Menu: the menu of the tab, below it, once it is in view.
        function onTabMenuKeyRequested(index: int) {
            bar.revealCurrent();
            const item = tabs.itemAt(index);
            if (!item)
                return;
            const p = item.mapToItem(bar, 0, item.height);
            bar.controller.tabMenu(index, Math.max(0, p.x), p.y);
        }
        // A key or a script moved a tab: the press now holds another tab's
        // place, so the drag stops until the next press.
        function onTabsMoved() {
            bar.endDrag();
            bar.dragCut = true;
        }
    }
    // The delegates are made again when the count changes, and a drag under
    // way gets neither its release nor a cancel.
    onCountChanged: {
        endDrag();
        settling = false;
    }
    onWidthChanged: Qt.callLater(revealCurrent)

    // The empty bar: double-click for a new tab.
    MouseArea {
        anchors.fill: parent
        onPressed: {
            if (bar.secondClick(-1))
                bar.controller.newTab();
        }
    }

    // The window shows an agent session: once for the window, before its
    // tabs. Its own area takes the clicks, so a double-click on it opens no
    // tab.
    Rectangle {
        id: agentBadge
        objectName: "agentBadge"
        visible: bar.agentLabel.length > 0
        x: 8
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: 1
        // A long label is cut short: the tabs keep most of the bar.
        width: visible ? Math.min(agentText.implicitWidth + 10, Math.max(40, bar.width * 0.2)) : 0
        height: 16
        radius: 4
        color: Qt.rgba(bar.agentColor.r, bar.agentColor.g, bar.agentColor.b, 0.18)
        border.color: Qt.rgba(bar.agentColor.r, bar.agentColor.g, bar.agentColor.b, 0.6)
        Accessible.role: Accessible.StaticText
        Accessible.name: qsTr("Agent session: %1").arg(bar.agentLabel)
        Text {
            id: agentText
            // The badge's name says it once.
            Accessible.ignored: true
            anchors.centerIn: parent
            width: Math.min(implicitWidth, parent.width - 8)
            text: bar.agentLabel
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: bar.agentColor
            font.pixelSize: 10
            font.bold: true
        }
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            QQC.ToolTip.visible: containsMouse
            QQC.ToolTip.text: qsTr("An agent drives this session")
        }
    }

    Flickable {
        id: strip
        x: bar.stripX
        width: Math.min(bar.available, contentWidth)
        height: bar.height
        contentWidth: bar.count * bar.tabWidth
        contentHeight: height
        interactive: false
        clip: true
        boundsBehavior: Flickable.StopAtBounds

        Behavior on contentX {
            enabled: bar.dragFrom < 0
            NumberAnimation {
                duration: bar.scrollDuration
                easing.type: Easing.OutCubic
            }
        }

        WheelHandler {
            onWheel: event => {
                const delta = event.angleDelta.y !== 0 ? event.angleDelta.y : event.angleDelta.x;
                const max = Math.max(0, strip.contentWidth - strip.width);
                strip.contentX = Math.max(0, Math.min(max, strip.contentX - delta));
            }
        }

        Repeater {
            id: tabs
            // By count, not titles: tabs keep their items (and hover, clicks
            // under way and animations) when titles or the current tab change.
            model: bar.count

            delegate: Item {
                id: tab

                required property int index
                readonly property string title: bar.controller.tabTitles[index] || ""
                readonly property string shownTitle: title.length > 0 ? title : qsTr("Shell")
                readonly property bool current: index === bar.controller.currentTab
                readonly property bool dragged: index === bar.dragFrom
                readonly property bool hovered: body.containsMouse || closeButton.hovered

                width: bar.tabWidth
                height: strip.height
                z: dragged ? 10 : (current ? 2 : 1)
                x: dragged ? bar.dragX : bar.slotOf(index) * bar.tabWidth

                Behavior on x {
                    enabled: !tab.dragged && !bar.settling
                    NumberAnimation {
                        duration: bar.slideDuration
                        easing.type: Easing.OutCubic
                    }
                }

                // The preview under the pointer is the tab.
                opacity: tab.dragged ? 0 : 1

                QQC.TabButton {
                    anchors.fill: parent
                    checked: tab.current
                    down: tab.dragged || body.pressed
                    focusPolicy: Qt.NoFocus
                    Accessible.name: tab.shownTitle
                    Accessible.description: status.description
                    onClicked: bar.controller.activateTab(tab.index)
                }

                // Its Tab Color: a band along the bottom edge.
                Rectangle {
                    objectName: "tabColor"
                    readonly property string tint: bar.controller.tabColors[tab.index] || ""
                    visible: tint.length > 0
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 4
                    anchors.rightMargin: 4
                    height: 3
                    radius: 1
                    color: visible ? tint : "transparent"
                }

                // A separator between two tabs that are neither current nor hovered.
                Rectangle {
                    readonly property int next: tab.index + 1
                    visible: !tab.current && !tab.hovered && !tab.dragged && next < bar.count && next !== bar.controller.currentTab && bar.dragFrom < 0
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.verticalCenterOffset: 1
                    width: 1
                    height: parent.height * 0.45
                    color: Qt.rgba(bar.ink.r, bar.ink.g, bar.ink.b, 0.15)
                }

                StatusIndicator {
                    id: status
                    controller: bar.controller
                    status: bar.controller.tabStatus[tab.index] || ({})
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.verticalCenterOffset: 1
                    anchors.leftMargin: visible ? 12 : 0
                    z: 10
                }

                // Where the tab's shell runs, when not here as you.
                Rectangle {
                    id: contextChip
                    readonly property var context: bar.controller.tabContexts[tab.index] || ({})
                    readonly property color tint: bar.contextColor(context.kind || "")
                    visible: (context.label || "").length > 0
                    anchors.left: status.right
                    anchors.leftMargin: visible ? (status.visible ? 6 : 10) : 0
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.verticalCenterOffset: 1
                    width: visible ? Math.min(chipText.implicitWidth + 10, tab.width * 0.45) : 0
                    height: 16
                    radius: 4
                    color: Qt.rgba(tint.r, tint.g, tint.b, 0.18)
                    border.color: Qt.rgba(tint.r, tint.g, tint.b, 0.6)
                    Text {
                        id: chipText
                        anchors.centerIn: parent
                        width: Math.min(implicitWidth, parent.width - 8)
                        text: contextChip.context.label || ""
                        textFormat: Text.PlainText
                        elide: Text.ElideMiddle
                        color: contextChip.tint
                        font.pixelSize: 10
                        font.bold: true
                    }
                }

                QQC.Label {
                    anchors.left: contextChip.right
                    anchors.right: closeButton.left
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.verticalCenterOffset: 1
                    anchors.leftMargin: contextChip.visible || status.visible ? 6 : 14
                    anchors.rightMargin: 4
                    text: tab.shownTitle
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    color: bar.ink
                    opacity: tab.current ? 1.0 : (tab.hovered ? 0.8 : 0.55)
                }

                // The tab itself: switch, drag to move, and the other buttons.
                MouseArea {
                    id: body
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: bar.dragFrom >= 0 ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                    acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
                    property point pressPosition: Qt.point(0, 0)
                    property real grabOffset: 0
                    property real grabOffsetY: 0

                    onPressed: mouse => {
                        // The menu opens on the press, as the menu of a pane
                        // does: a drag to an item and a release choose it.
                        if (mouse.button === Qt.RightButton) {
                            const p = mapToItem(bar, mouse.x, mouse.y);
                            bar.controller.tabMenu(tab.index, p.x, p.y);
                        }
                        if (mouse.button === Qt.LeftButton) {
                            bar.dragCut = false;
                            pressPosition = mapToItem(bar, mouse.x, mouse.y);
                            grabOffset = mouse.x;
                            grabOffsetY = mouse.y;
                            if (bar.secondClick(tab.index))
                                bar.controller.renameTab(tab.index);
                            else if (!tab.current)
                                bar.controller.activateTab(tab.index);
                        }
                    }
                    onPositionChanged: mouse => {
                        if (!(mouse.buttons & Qt.LeftButton) || bar.dragCut)
                            return;
                        const at = mapToItem(strip.contentItem, mouse.x, 0).x;
                        const position = mapToItem(bar, mouse.x, mouse.y);
                        if (bar.dragFrom < 0 && Math.hypot(position.x - pressPosition.x, position.y - pressPosition.y) < Qt.styleHints.startDragDistance)
                            return;
                        const max = (bar.count - 1) * bar.tabWidth;
                        bar.dragX = Math.max(0, Math.min(max, at - grabOffset));
                        bar.dragTo = Math.max(0, Math.min(bar.count - 1, Math.round(bar.dragX / bar.tabWidth)));
                        bar.dragPointerX = position.x;
                        bar.dragPointerY = position.y;
                        bar.dragGrab = grabOffset;
                        bar.dragGrabY = grabOffsetY;
                        bar.detaching = bar.outsideBar(position.x, position.y);
                        bar.dragFrom = tab.index;
                        bar.lastPress = 0;
                        bar.lastPressTab = -2;
                        // When the tab would be clipped by the window, the
                        // compositor takes it over as a system drag, which
                        // goes on over the desktop and onto another window.
                        // The tab is whole at that moment, so the two images
                        // meet without a jump.
                        const height = bar.parent ? bar.parent.height : bar.height;
                        const ghostX = position.x - bar.dragGrab;
                        const ghostY = position.y - grabOffsetY;
                        const belowBar = position.y > bar.height;
                        const outsideWindow = (position.x < 0 || position.x > bar.width || position.y < 0 || position.y > height || (belowBar && (ghostX < 0 || ghostX + bar.tabWidth > bar.width || ghostY + bar.height > height)));
                        if (outsideWindow && !bar.systemDragging) {
                            const from = tab.index;
                            bar.systemDragging = true;
                            bar.endDrag();
                            bar.controller.startTabDrag(from, grabOffset, grabOffsetY, bar.tabWidth, bar.height);
                            bar.systemDragging = false;
                            return;
                        }
                    }
                    onReleased: mouse => {
                        if (mouse.button === Qt.LeftButton && bar.dragFrom >= 0) {
                            const from = bar.dragFrom;
                            const to = bar.dragTo;
                            const position = mapToItem(bar, mouse.x, mouse.y);
                            const detach = bar.outsideBar(position.x, position.y);
                            bar.settling = true;
                            bar.endDrag();
                            if (detach) {
                                bar.settling = false;
                                bar.controller.detachTab(from);
                            } else {
                                if (to !== from)
                                    bar.controller.moveTab(from, to);
                                Qt.callLater(() => bar.settling = false);
                            }
                        }
                    }
                    onCanceled: {
                        bar.endDrag();
                    }
                    onClicked: mouse => {
                        if (mouse.button === Qt.MiddleButton)
                            bar.controller.closeTab(tab.index);
                    }
                }

                // Above the tab's own area, so a click here only closes.
                QQC.ToolButton {
                    id: closeButton
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.rightMargin: 4
                    width: Math.min(implicitWidth, tab.height)
                    height: Math.min(implicitHeight, tab.height)
                    z: 20
                    visible: (tab.current || tab.hovered) && !tab.dragged
                    icon.name: "window-close"
                    text: qsTr("Close tab")
                    display: QQC.AbstractButton.IconOnly
                    focusPolicy: Qt.NoFocus
                    onClicked: bar.controller.closeTab(tab.index)
                    TapHandler {
                        acceptedButtons: Qt.MiddleButton
                        onTapped: bar.controller.closeTab(tab.index)
                    }
                }
            }
        }
    }

    QQC.ToolButton {
        id: addButton
        x: strip.x + strip.width + 4
        anchors.verticalCenter: parent.verticalCenter
        height: Math.min(implicitHeight, bar.height)
        icon.name: "list-add"
        text: qsTr("New tab")
        display: QQC.AbstractButton.IconOnly
        focusPolicy: Qt.NoFocus
        onClicked: bar.controller.newTab()
    }

    // The tab itself while it is dragged: the same size and title as the
    // strip's tab, so the system drag image takes over at the window edge
    // without a jump.
    Item {
        id: dragGhost
        objectName: "tabDragGhost"
        visible: bar.dragFrom >= 0
        z: 1000
        width: bar.tabWidth
        height: bar.height
        x: bar.dragPointerX - bar.dragGrab
        y: bar.dragPointerY - bar.dragGrabY
        opacity: 0.97
        enabled: false

        Rectangle {
            anchors.fill: parent
            radius: 5
            color: systemPalette.button
            border.width: 1
            border.color: Qt.rgba(bar.ink.r, bar.ink.g, bar.ink.b, 0.35)
        }

        QQC.Label {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            verticalAlignment: Text.AlignVCenter
            text: bar.dragTitle.length > 0 ? bar.dragTitle : qsTr("Shell")
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: systemPalette.buttonText
        }
    }
}
