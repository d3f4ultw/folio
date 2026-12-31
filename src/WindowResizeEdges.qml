import QtQuick

Item {
    id: grips
    required property Window targetWindow
    anchors.fill: parent
    visible: enabled && targetWindow.visibility === Window.Windowed
    readonly property int grip: 5

    // Resize directions follow the physical window edges in mirrored layouts
    LayoutMirroring.enabled: false
    LayoutMirroring.childrenInherit: true

    component ResizeEdge: MouseArea {
        required property int edge
        readonly property bool horizontal: edge === Qt.TopEdge || edge === Qt.BottomEdge
        readonly property int resizeEdges: !horizontal ? edge
            : edge | (mouseX < 10 ? Qt.LeftEdge : mouseX > width - 10 ? Qt.RightEdge : 0)
        hoverEnabled: true
        cursorShape: {
            if (resizeEdges === edge)
                return horizontal ? Qt.SizeVerCursor : Qt.SizeHorCursor
            return resizeEdges === (Qt.TopEdge | Qt.LeftEdge) || resizeEdges === (Qt.BottomEdge | Qt.RightEdge)
                ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
        }
        onPressed: mouse => mouse.accepted = grips.targetWindow.startSystemResize(resizeEdges)
    }

    ResizeEdge {
        edge: Qt.TopEdge
        height: grips.grip
        anchors { left: parent.left; right: parent.right; top: parent.top }
    }
    ResizeEdge {
        edge: Qt.BottomEdge
        height: grips.grip
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
    }
    ResizeEdge {
        edge: Qt.LeftEdge
        width: grips.grip
        anchors { left: parent.left; top: parent.top; bottom: parent.bottom; topMargin: grips.grip; bottomMargin: grips.grip }
    }
    ResizeEdge {
        edge: Qt.RightEdge
        width: grips.grip
        anchors { right: parent.right; top: parent.top; bottom: parent.bottom; topMargin: grips.grip; bottomMargin: grips.grip }
    }
}
