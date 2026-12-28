/*
 * SPDX-FileCopyrightText:
 * 2026 Erik Sundén
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

import QtQuick

import org.kde.kirigami as Kirigami

// List of queued jobs (a JobQueueModel) where a row can be dragged to another place in the queue.
// The delegate follows the mouse by using dragRow and dragOffset.
ListView {
    id: root

    // All rows have the same height
    property int rowHeight: 30
    // Width of the buttons at the right end of the rows, a drag can't start there
    property int buttonsWidth: 32
    property bool dragEnabled: true

    // The row being dragged (-1 for none), how far it was dragged and the row it ends up on
    property int dragRow: -1
    readonly property real dragOffset: dragRow < 0 ? 0 : Math.max(-dragRow * rowPitch,
        Math.min((count - 1 - dragRow) * rowPitch, dragArea.mouseY - dragArea.pressY + contentY - dragArea.pressContentY))
    readonly property int dropRow: dragRow + Math.round(dragOffset / rowPitch)

    readonly property real rowPitch: rowHeight + spacing

    signal rowSelected(int row)

    function endDrag(drop) {
        const from = dragRow
        const to = dropRow
        dragArea.pressRow = -1
        dragRow = -1
        if (drop && from !== to) {
            model.moveRow(from, to)
            rowSelected(to)
        }
    }

    spacing: Kirigami.Units.smallSpacing
    // Dragging moves a row instead of the list, which scrolls with the wheel and the scroll bar
    interactive: false

    MouseArea {
        id: dragArea

        property int pressRow: -1
        property real pressY: 0
        property real pressContentY: 0

        anchors.fill: parent
        anchors.rightMargin: root.buttonsWidth
        enabled: root.dragEnabled
        preventStealing: true

        onPressed: mouse => {
            const row = root.indexAt(mouse.x, mouse.y + root.contentY)
            if (row < 0) {
                mouse.accepted = false
                return
            }
            pressRow = row
            pressY = mouse.y
            pressContentY = root.contentY
            root.currentIndex = row
            root.rowSelected(row)
        }
        onPositionChanged: mouse => {
            // A click where the mouse moves a little isn't a drag
            if (pressRow >= 0 && Math.abs(mouse.y - pressY) > 3) {
                root.dragRow = pressRow
            }
        }
        onReleased: root.endDrag(true)
        onCanceled: root.endDrag(false)
    }

    // Scrolls while a row is held near the top or bottom
    Timer {
        readonly property int direction: dragArea.mouseY < Math.min(20, dragArea.pressY) ? -1
            : dragArea.mouseY > Math.max(root.height - 20, dragArea.pressY) ? 1 : 0

        interval: 30
        repeat: true
        running: root.dragRow >= 0 && direction !== 0
        onTriggered: root.contentY = Math.max(root.originY,
            Math.min(root.originY + root.contentHeight - root.height, root.contentY + 8 * direction))
    }

    Shortcut {
        sequence: "Esc"
        enabled: root.dragRow >= 0
        onActivated: root.endDrag(false)
    }

    Connections {
        target: root.model
        // The queue changed while dragging, so the row may be another job now
        function onModelReset() { root.endDrag(false) }
    }

    // Line where the dragged job ends up
    Rectangle {
        readonly property int gap: root.dropRow > root.dragRow ? root.dropRow + 1 : root.dropRow

        parent: root.contentItem
        visible: root.dragRow >= 0 && root.dropRow !== root.dragRow
        y: root.originY + Math.max(0, Math.min(root.contentHeight - height,
            gap * root.rowPitch - (root.spacing + height) / 2))
        z: 3
        width: root.width
        height: 4
        radius: 2
        color: Kirigami.Theme.highlightColor
        opacity: 0.95
    }
}
