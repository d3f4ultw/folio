import QtQuick

// The temporary order for the current folder
FolioMenu {
    id: sortMenu

    // The pane's, so sort order definitions live in one place.
    property var orders: []
    // The backend of the pane whose folder it sorts.
    property var target: typeof backend !== "undefined" ? backend : null

    Instantiator {
        model: sortMenu.orders
        delegate: FolioMenuItem {
            required property var modelData
            text: modelData.label
            checked: !!sortMenu.target && sortMenu.target.folder.sortMode === modelData.mode
            onTriggered: if (sortMenu.target) sortMenu.target.chooseSort(modelData.mode)
        }
        onObjectAdded: (index, object) => sortMenu.insertItem(index, object)
        onObjectRemoved: (index, object) => sortMenu.removeItem(object)
    }
}
