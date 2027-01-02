import QtQuick
import Folio 1.0
import QtQuick.Layouts
import QtQuick.Effects
import "Format.js" as Format

// One item as a row, for the list and column views: a small picture or
// glyph, the name, and in the list the size and date beside it.
Item {
    id: row

    required property int index
    required property string name
    required property string path
    required property bool isDir
    required property string kind
    required property string mime
    required property string extension
    required property var size
    required property var modified
    required property int itemCount
    required property string icon
    required property bool selected
    required property int depth
    required property bool expanded

    property string archiveId: ""
    property string folderSizeState: ""
    property var folderTotalBytes: 0
    property bool current: false
    // The keyboard's cursor on an item that isn't selected (moved there with
    // Ctrl+arrows, or taken out with Ctrl+Space): a thin frame shows where
    // Ctrl+Space would act.
    property bool cursor: false
    // Cut and not yet pasted: drawn in the colour of a disabled menu entry.
    readonly property bool cut: !!path && fileOps.cutCount > 0 && fileOps.isCut(path)
    // In a column to the left: the folder the next column is showing.
    property bool trail: false
    property bool detailed: false
    property bool chevron: false
    // In the list, a tree: each level indented, and a folder's arrow opens
    // it in place (or closes it).
    property bool tree: false
    // The pane's size step: the row's height and picture grow with it, the
    // name and details don't, as with the grid's tiles.
    property real zoom: 1
    readonly property int picture: Math.round(20 * zoom * theme.textScale)

    signal clicked(int modifiers)
    signal activated()
    signal middleClicked()
    signal toggled()

    implicitHeight: Math.round(32 * zoom * theme.textScale)

    readonly property int metaWidth: Math.round(96 * theme.textScale)
    readonly property int sizeCellWidth: folderSizeLabel ? Math.round(152 * theme.textScale) : metaWidth
    readonly property int leadingInset: row.tree ? 4 + row.depth * (Math.round(row.picture / 2) + 10) : 14
    readonly property int leadingWidth: leadingInset + (row.tree ? Math.round(18 * theme.textScale) + 4 : 0) + row.picture + 12
    readonly property int minWidthForSize: leadingWidth + 120 + (12 + sizeCellWidth) + 14
    readonly property int minWidthForDate: minWidthForSize + (24 + metaWidth)

    // The name always gets room: in a narrow window the date goes first,
    // then the size. (The icon says what kind a file is; there's no column
    // for it.)
    readonly property bool showDate: detailed && width >= Math.max(Math.round(480 * theme.textScale), minWidthForDate)
    readonly property bool showSize: detailed && width >= Math.max(Math.round(380 * theme.textScale), minWidthForSize)

    readonly property string folderSizeLabel: {
        translator.language
        return folderSizeState === "known" ? Format.size(folderTotalBytes)
            : folderSizeState === "partial" ? qsTr("%1 (partial)").arg(Format.size(folderTotalBytes))
            : folderSizeState === "unavailable" ? qsTr("Size unavailable")
            : folderSizeState === "pending" ? qsTr("Calculating…") : ""
    }
    readonly property string folderDetails: {
        translator.language
        return folderSizeLabel ? qsTr("%1 · %2").arg(folderSizeLabel).arg(Format.count(itemCount)) : Format.count(itemCount)
    }
    Accessible.name: isDir ? name + ", " + folderDetails : name

    readonly property string glyph: Format.itemGlyph(row)

    // A folder row takes files dropped on it, lighting up while they hover.
    readonly property bool dropLit: folderDrop.lit
    // Pointer hover only shows during mouse navigation; the keyboard cursor
    // ring only shows during keyboard navigation.
    readonly property bool pointerHovered: hover.hovered && InputMode.pointer
    readonly property bool showCursor: row.cursor && InputMode.keyboard
    ItemDrop {
        id: folderDrop
        folder: row.isDir && !row.archiveId ? row.path : ""
        onOpened: row.activated()
    }

    Rectangle {
        objectName: "rowHighlight"
        anchors.fill: parent
        anchors.leftMargin: 4
        anchors.rightMargin: 4
        radius: Math.min(4, theme.radius)
        border.width: row.dropLit ? 2 : row.showCursor ? 1 : 0
        border.color: theme.accent
        color: row.current || row.dropLit ? Qt.alpha(theme.accent, 0.18)
             : row.trail ? Qt.alpha(theme.foreground, 0.08)
             : row.pointerHovered ? Qt.alpha(theme.foreground, 0.05)
             : "transparent"
    }

    RowLayout {
        anchors.fill: parent
        // Each level is indented by half a picture and 10, which keeps an
        // open folder's arrows under its picture at any size.
        anchors.leftMargin: row.leadingInset
        anchors.rightMargin: 14
        spacing: 12

        // The folder's arrow: pointing on (with the reading direction)
        // while it's closed, down while it's open.
        Item {
            id: treeArrow
            visible: row.tree
            Layout.rightMargin: -8
            implicitWidth: Math.round(18 * theme.textScale)
            implicitHeight: row.implicitHeight
            Glyph {
                visible: row.isDir
                anchors.centerIn: parent
                name: row.LayoutMirroring.enabled ? "back" : "forward"
                size: 12
                rotation: row.expanded ? (row.LayoutMirroring.enabled ? -90 : 90) : 0
                color: arrowHover.hovered && InputMode.pointer ? theme.foreground : theme.secondaryForeground
            }
            HoverHandler { id: arrowHover; enabled: row.isDir }
            TapHandler {
                enabled: row.isDir
                onTapped: row.toggled()
            }
        }

        Item {
            objectName: "picture"
            opacity: row.cut ? 0.4 : 1
            implicitWidth: row.picture
            implicitHeight: row.picture
            Layout.fillHeight: true
            Image {
                id: thumb
                // Laid out at the picture's own shape, centred in the square,
                // so the mask rounds its corners: a video's frame fills the
                // square, a picture or a page (a PDF's) shows whole.
                readonly property bool crop: row.kind === "video"
                readonly property size natural: implicitWidth > 0 ? Qt.size(implicitWidth, implicitHeight) : Qt.size(1, 1)
                readonly property real fit: Math.min(row.picture / natural.width, row.picture / natural.height)
                width: crop ? row.picture : natural.width * fit
                height: crop ? row.picture : natural.height * fit
                anchors.horizontalCenter: parent.horizontalCenter
                // Round once in the row so the thumbnail starts on a whole pixel.
                y: Math.floor((parent.height - height) / 2)
                layer.enabled: theme.radius > 0 && status === Image.Ready
                layer.effect: MultiEffect {
                    maskEnabled: true
                    maskSource: rowMask
                    maskThresholdMin: 0.5
                    maskSpreadAtMin: 1
                }
                asynchronous: true
                fillMode: crop ? Image.PreserveAspectCrop : Image.Stretch
                // A small picture of any file there's one of, as the tiles
                // have; a text's opening lines would be unreadable this
                // small, and folders and plugins' items keep their glyph.
                source: !row.path || row.isDir || row.kind === "item" || backend.readsAsText(row.kind, row.mime)
                        ? "" : Format.thumb(row.path, row.mime, 128, row.modified)
                visible: status === Image.Ready
            }
            Rectangle {
                id: rowMask
                anchors.fill: thumb
                radius: Math.min(4, theme.radius)
                visible: false
                layer.enabled: thumb.layer.enabled
            }
            Glyph {
                anchors.centerIn: parent
                anchors.alignWhenCentered: false
                visible: !thumb.visible
                name: row.glyph
                size: Math.round(16 * row.zoom)
                color: row.isDir && !row.cut ? theme.accent : theme.secondaryForeground
            }
        }
        // The name and the date are aligned explicitly, so that they're
        // mirrored: left as they are, they'd follow their own script, and a
        // Latin name would sit at the far end of a right-to-left row.
        FolioText {
            Layout.fillWidth: true
            Layout.minimumWidth: 120
            horizontalAlignment: Text.AlignLeft
            text: row.name
            color: row.cut ? theme.secondaryForeground : row.current ? theme.accent : theme.foreground
            elide: Text.ElideMiddle
        }
        // The size and date columns grow with the text, so the system's text
        // size doesn't push them into the name.
        Item {
            id: sizeCell
            visible: row.showSize
            Layout.preferredWidth: row.sizeCellWidth
            implicitHeight: sizeLabel.implicitHeight
            readonly property int gap: 3
            readonly property bool hasCount: row.isDir && !!row.folderSizeLabel && countLabel.text.length > 0
            FontMetrics {
                id: metadataFont
                font: sizeLabel.font
            }
            FolioText {
                id: sizeLabel
                objectName: "rowSize"
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - (countLabel.width > 0 ? countLabel.width + sizeCell.gap : 0)
                horizontalAlignment: Text.AlignRight
                text: {
                    translator.language
                    return row.kind === "item" ? row.extension : row.isDir
                        ? (row.folderSizeLabel || Format.count(row.itemCount)) : row.size >= 0 ? Format.size(row.size) : ""
                }
                color: theme.secondaryForeground
                size: 12
                elide: Text.ElideRight
            }
            FolioText {
                id: countLabel
                objectName: "rowCount"
                anchors.right: sizeLabel.left
                anchors.rightMargin: sizeCell.gap
                anchors.verticalCenter: parent.verticalCenter
                visible: sizeCell.hasCount
                width: visible ? Math.min(Math.ceil(metadataFont.advanceWidth(text)),
                                          Math.max(0, parent.width - Math.ceil(metadataFont.advanceWidth(sizeLabel.text)) - sizeCell.gap)) : 0
                elide: Text.ElideRight
                text: { translator.language; return Format.count(row.itemCount) }
                color: theme.secondaryForeground
                size: 12
            }
        }
        FolioText {
            visible: row.showDate
            Layout.preferredWidth: row.metaWidth
            Layout.leftMargin: 12
            horizontalAlignment: Text.AlignLeft
            text: Format.when(row.modified, translator.dateLocale)
            color: theme.secondaryForeground
            size: 12
            elide: Text.ElideRight
        }
        // Points to where the next column opens.
        Glyph {
            visible: row.chevron && row.isDir
            name: row.LayoutMirroring.enabled ? "back" : "forward"
            size: 12
            color: theme.secondaryForeground
        }
    }

    // The picture that follows the pointer while dragging; taken ahead of
    // time because a drag can't wait for it.
    property url dragImage
    DragPicture {
        id: dragPicture
        onReady: row.dragImage = url
    }

    HoverHandler {
        id: hover
        onHoveredChanged: if (hovered) dragPicture.capture(row)
    }
    // Given another file by the list, a row still under the pointer stays
    // hovered: its picture is retaken, not kept from the file before.
    ListView.onReused: {
        row.dragImage = ""
        if (hover.hovered)
            dragPicture.capture(row)
    }
    readonly property point tapScenePosition: tap.point.scenePosition
    Item {
        id: rowHitArea
        anchors.fill: parent
        // Keep arrow presses out of the row's tap sequence while allowing list flicks and drags
        containmentMask: row.tree && row.isDir ? rowTapMask : null
        QtObject {
            id: rowTapMask
            function contains(point: point): bool {
                return point.x >= 0 && point.x < rowHitArea.width
                    && point.y >= 0 && point.y < rowHitArea.height
                    && !treeArrow.contains(treeArrow.mapFromItem(rowHitArea, point))
            }
        }
        TapHandler {
            id: tap
            onTapped: row.clicked(tap.point.modifiers)
            onDoubleTapped: if (tap.point.modifiers === Qt.NoModifier) row.activated()
        }
    }

    TapHandler {
        acceptedButtons: Qt.MiddleButton
        enabled: row.isDir && !!row.path && !row.archiveId
        onTapped: row.middleClicked()
    }

    // Like the tiles: dragged, a row is a file for the sidebar or another
    // app. The window carries the drag (see FileDrag).
    DragHandler {
        target: null
        enabled: (!!row.path && row.kind !== "item") || (!!row.archiveId && !chooser)
        // Dragging a selected item takes the whole selection along. The list
        // is built as the drag starts, not again on every change of selection.
        // The pointer holds the picture by its icon and name, which are at
        // its right end when mirrored.
        onActiveChanged: if (active && row.Window.window && row.Window.window.drags) {
            const hotspot = Qt.point(LayoutMirroring.enabled ? row.width : 0, 0)
            if (row.archiveId)
                row.Window.window.drags.startZip(backend.zipDragToken(row.archiveId, row.selected),
                    row.dragImage, hotspot, fileOps)
            else
                row.Window.window.drags.startItem(row.path, row.selected, row.dragImage,
                    hotspot, backend.folder, fileOps)
        }
    }
}
