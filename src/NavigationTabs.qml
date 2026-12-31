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

                    width: Math.round(170 * theme.textScale)
                    height: tabsRow.height
                    hoverEnabled: true
                    focusPolicy: Qt.NoFocus
                    Accessible.role: Accessible.PageTab
                    Accessible.name: title + ", " + path + (attention ? ", " + qsTr("Needs attention") : "")
                    Accessible.selected: selected
                    onClicked: strip.activateRequested(modelData)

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
}
