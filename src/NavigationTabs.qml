import QtQuick
import Folio 1.0
import QtQuick.Controls

FocusScope {
    id: strip

    property var panes: []
    property var current: null
    readonly property int currentIndex: panes ? panes.indexOf(current) : -1
    readonly property real buttonSize: Math.round(26 * theme.textScale)
    readonly property real tabsWidth: tabsRow.width
    property var draggedTab: null
    readonly property int dragDestination: draggedTab && draggedTab.dragOver ? draggedTab.dragOver.index
                                          : draggedTab ? draggedTab.index : -1

    signal activateRequested(var pane)
    signal closeRequested(var pane)
    signal moveRequested(var pane, int index)

    implicitHeight: Math.round(30 * theme.textScale)
    Accessible.role: Accessible.PageTabList
    Accessible.name: qsTr("Tabs")

    function focusTabs() {
        forceActiveFocus()
        revealCurrent()
    }

    function revealCurrent() {
        const tab = tabRepeater.itemAt(currentIndex)
        if (!tab || viewport.width <= 0)
            return
        const left = tab.mapToItem(viewport, 0, 0).x
        const right = left + tab.width
        const offset = left < 0 ? left : Math.max(0, right - viewport.width)
        viewport.contentX = Math.max(0, Math.min(viewport.contentX + offset,
            Math.max(0, viewport.contentWidth - viewport.width)))
    }

    function tabAt(scenePosition) {
        if (!viewport.contains(viewport.mapFromItem(null, scenePosition)))
            return null
        const position = tabsRow.mapFromItem(null, scenePosition)
        for (let i = 0; i < tabRepeater.count; ++i) {
            const tab = tabRepeater.itemAt(i)
            if (tab && position.x >= tab.x && position.x < tab.x + tab.width)
                return tab
        }
        return null
    }

    function moveDraggedTab(pane, index) {
        moveRequested(pane, index)
        tabsRow.forceLayout()
    }

    onCurrentIndexChanged: Qt.callLater(revealCurrent)
    onWidthChanged: Qt.callLater(revealCurrent)
    LayoutMirroring.onEnabledChanged: Qt.callLater(revealCurrent)

    Keys.onPressed: event => {
        if (event.key !== Qt.Key_Left && event.key !== Qt.Key_Right)
            return
        if (event.modifiers !== Qt.NoModifier && event.modifiers !== Qt.ControlModifier)
            return
        const direction = (event.key === Qt.Key_Right ? 1 : -1) * (LayoutMirroring.enabled ? -1 : 1)
        const next = currentIndex + direction
        if (currentIndex >= 0 && next >= 0 && next < panes.length) {
            if (event.modifiers === Qt.ControlModifier)
                moveRequested(current, next)
            else
                activateRequested(panes[next])
        }
        event.accepted = true
    }

    Flickable {
        id: viewport
        anchors.fill: parent
        contentWidth: tabsRow.width
        contentHeight: height
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.HorizontalFlick

        WheelHandler {
            onWheel: event => {
                const delta = event.angleDelta.y || event.angleDelta.x
                viewport.contentX = Math.max(0, Math.min(viewport.contentX - delta,
                    Math.max(0, viewport.contentWidth - viewport.width)))
                event.accepted = true
            }
        }

        Row {
            id: tabsRow
            height: viewport.height
            onPositioningComplete: strip.revealCurrent()

            Repeater {
                id: tabRepeater
                model: strip.panes

                AbstractButton {
                    id: tab
                    required property var modelData
                    required property int index
                    readonly property bool selected: modelData === strip.current
                    readonly property string path: modelData && modelData.paneBackend ? modelData.paneBackend.path : ""
                    readonly property string title: {
                        translator.language
                        return modelData && modelData.paneBackend ? modelData.paneBackend.title : ""
                    }
                    readonly property bool attention: !!modelData && !!modelData.tabAttention
                    readonly property Item dragOver: tabDrag.active ? strip.tabAt(tabDrag.centroid.scenePosition) : null
                    readonly property point dragPosition: tabDrag.centroid.scenePosition
                    property real dragAnchorX: 0

                    width: Math.round(170 * theme.textScale)
                    height: tabsRow.height
                    hoverEnabled: true
                    focusPolicy: Qt.NoFocus
                    Accessible.role: Accessible.PageTab
                    Accessible.name: title + ", " + path + (attention ? ", " + qsTr("Needs attention") : "")
                    Accessible.selected: selected
                    onClicked: strip.activateRequested(modelData)
                    opacity: tabDrag.active ? 0 : 1

                    transform: Translate {
                        id: dragShift
                        x: {
                            if (!strip.draggedTab || tab === strip.draggedTab || strip.dragDestination < 0)
                                return 0
                            const from = strip.draggedTab.index
                            const to = strip.dragDestination
                            const direction = strip.LayoutMirroring.enabled ? -1 : 1
                            if (from < to && tab.index > from && tab.index <= to)
                                return -direction * tab.width
                            if (from > to && tab.index >= to && tab.index < from)
                                return direction * tab.width
                            return 0
                        }
                        Behavior on x { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
                    }

                    DragHandler {
                        id: tabDrag
                        enabled: strip.panes.length > 1
                        target: null
                        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                        cursorShape: Qt.ClosedHandCursor
                        onActiveChanged: {
                            if (active)
                                tab.dragAnchorX = tab.mapFromItem(null, centroid.scenePosition).x
                            strip.draggedTab = active ? tab : null
                        }
                        onGrabChanged: (transition, point) => {
                            if (transition !== PointerDevice.UngrabExclusive)
                                return
                            const destination = strip.tabAt(point.scenePosition)
                            if (destination && destination !== tab)
                                Qt.callLater(strip.moveDraggedTab, tab.modelData, destination.index)
                        }
                    }

                    background: Rectangle {
                        color: tab.selected ? Qt.alpha(theme.accent, 0.16)
                             : tab.hovered && InputMode.pointer ? Qt.alpha(theme.foreground, 0.08)
                             : "transparent"
                        border.width: tab.selected && strip.activeFocus ? 1 : 0
                        border.color: theme.accent
                        radius: Math.min(4, theme.radius)
                    }
                    contentItem: Item {
                        FolioText {
                            anchors.left: parent.left
                            anchors.leftMargin: Math.round(10 * theme.textScale)
                            anchors.right: closeButton.left
                            anchors.rightMargin: Math.round(4 * theme.textScale)
                            anchors.verticalCenter: parent.verticalCenter
                            text: (tab.attention ? "● " : "") + tab.title
                            color: tab.selected ? theme.brightForeground : theme.secondaryForeground
                            elide: Text.ElideRight
                            maximumLineCount: 1
                        }
                        IconButton {
                            id: closeButton
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            implicitWidth: strip.buttonSize
                            implicitHeight: strip.buttonSize
                            glyphSize: 12
                            glyph: "close"
                            text: qsTr("Close tab")
                            quiet: true
                            onClicked: strip.closeRequested(tab.modelData)
                        }
                    }
                    FolioToolTip {
                        visible: tab.hovered && InputMode.pointer && tab.path.length > 0
                        text: tab.path
                    }
                }
            }
        }
    }

    // A visual copy follows the pointer while the original retains its layout position
    Rectangle {
        id: draggedPreview
        objectName: "draggedTabPreview"
        visible: !!strip.draggedTab
        z: 2
        width: strip.draggedTab ? Math.min(strip.draggedTab.width, viewport.width) : 0
        height: strip.draggedTab ? strip.draggedTab.height : 0
        x: {
            if (!strip.draggedTab)
                return 0
            const pointerX = strip.mapFromItem(null, strip.draggedTab.dragPosition).x
            return Math.max(viewport.x, Math.min(pointerX - strip.draggedTab.dragAnchorX,
                viewport.x + viewport.width - width))
        }
        y: viewport.y
        radius: Math.min(4, theme.radius)
        color: theme.background
        border.width: 2
        border.color: theme.accent
        Rectangle {
            anchors.fill: parent
            anchors.margins: 2
            radius: Math.max(0, parent.radius - 2)
            color: Qt.alpha(theme.accent, 0.25)
        }
        FolioText {
            anchors.left: parent.left
            anchors.leftMargin: Math.round(10 * theme.textScale)
            anchors.right: parent.right
            anchors.rightMargin: Math.round(10 * theme.textScale)
            anchors.verticalCenter: parent.verticalCenter
            text: strip.draggedTab ? (strip.draggedTab.attention ? "● " : "") + strip.draggedTab.title : ""
            color: theme.brightForeground
            elide: Text.ElideRight
            maximumLineCount: 1
        }
    }
}
