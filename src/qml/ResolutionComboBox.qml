/*
 * SPDX-FileCopyrightText:
 * 2026 Erik Sundén
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

import QtQuick
import QtQuick.Controls

// The common sizes to choose from, and the current size if it is another one
ComboBox {
    id: root

    property int value: 0
    readonly property var commonSizes: [256, 512, 1024, 2048, 3072, 4096, 8192]

    function sizeText(size) {
        return size + "x" + size + " px"
    }

    model: commonSizes.includes(value) ? commonSizes : commonSizes.concat(value).sort((a, b) => a - b)
    currentIndex: model.indexOf(value)
    displayText: sizeText(currentValue)
    delegate: ItemDelegate {
        required property int modelData
        text: root.sizeText(modelData)
        width: ListView.view.width
    }
}
