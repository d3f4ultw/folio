import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import QtCore

// The window: one bar across the top, under it the sidebar, one folder pane
// or two side by side in the selected tab
// Each pane's path sits in the bar above its files; the sidebar follows
// the pane used last.
ApplicationWindow {
    id: win
    // A file chooser's window is a dialog, the size of GTK's.
    width: chooser ? 875 : 1280
    height: chooser ? 600 : 800
    minimumWidth: 720
    minimumHeight: 460
    flags: Qt.Window | Qt.FramelessWindowHint
    visible: true
    // The backend's title (Home, Trash) is translated in C++, which
    // retranslating QML doesn't redo, so the language is read here too.
    title: {
        translator.language
        if (chooser && chooser.title.length > 0)
            return chooser.title
        return activePane && activePane.paneBackend.title.length > 0 ? activePane.paneBackend.title : qsTr("Files")
    }
    color: theme.background
    readonly property bool maximized: visibility === Window.Maximized

    function toggleMaximized() {
        if (maximized)
            showNormal()
        else
            showMaximized()
    }

    component WindowButton: IconButton {
        implicitWidth: Math.round(32 * theme.textScale)
        implicitHeight: Math.round(30 * theme.textScale)
        glyphSize: 14
    }

    // Rows and tiles start their drags through this.
    readonly property alias drags: drags
    FileDrag { id: drags }

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.foreground: theme.foreground
    Material.background: theme.background
    Material.roundedScale: theme.radius

    // Right-to-left languages mirror the window, its menus and tooltips
    // included: they live in the window's overlay, outside its other items.
    // The Translator sets the application's layout direction.
    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    // Hyprland sizes a new window only once it's on screen: the first frames
    // are drawn at the size asked for above (or the compositor's first
    // guess), then the real size arrives and everything moves. The contents
    // stay hidden until that size is in, or until it's clear none is coming,
    // so they first appear where they'll stay. Until then they take no
    // clicks or keys either, so nothing acts on files no one can see yet.
    property bool settled: false
    onSettledChanged: if (activePane) activePane.focusView()
    property bool drawn: false
    onFrameSwapped: if (!drawn) { drawn = true; settleTimer.start() }
    onWidthChanged: if (drawn) settled = true
    onHeightChanged: if (drawn) settled = true
    Timer { id: settleTimer; interval: 150; onTriggered: win.settled = true }

    property bool helpVisible: false
    // The shortcuts take the keyboard while they're shown, and give it back
    // to the files.
    onHelpVisibleChanged: {
        if (helpVisible) {
            if (help.item)
                help.item.forceActiveFocus()
        } else {
            if (activePane) activePane.focusView()
        }
    }
    // Columns on a first launch; after that, whichever view was used last.
    property string viewMode: "columns"
    property real zoom: 1

    property var navigation: ({ tabs: [], left: null, right: null, active: null })
    readonly property var leftPane: navigation.left
    readonly property var rightPane: navigation.right
    property var activePane: null
    property var displayedPrimary: null
    property bool syncingNavigation: false
    readonly property bool split: !!rightPane
    readonly property bool tabsEnabled: !chooser
    readonly property bool navigationBlocked: helpVisible || drags.inProgress
        || !!(leftPane && leftPane.asking) || !!(rightPane && rightPane.asking)

    function ownsVisiblePane(pane) {
        return !!pane && (pane === navigation.left || pane === navigation.right)
    }

    function attachPane(pane, container, primary) {
        if (!pane || pane.parent === container)
            return
        pane.parent = container
        pane.anchors.fill = container
        pane.tabShown = Qt.binding(() => win.ownsVisiblePane(pane))
        pane.tabPrimary = primary ? pane : leftPane
        if (primary)
            pane.barLeft = Qt.binding(() => sidebar.width + 1)
        else
            pane.closeRequested.connect(win.closeSplit)
    }

    function syncNavigation() {
        if (!leftHost || !splitHost)
            return
        syncingNavigation = true
        const previous = activePane
        const main = navigation.left
        const secondary = navigation.right
        if (displayedPrimary && displayedPrimary !== main)
            displayedPrimary.retainAppearance()
        displayedPrimary = main
        if (main)
            main.tabMate = secondary
        attachPane(main, leftHost, true)
        attachPane(secondary, splitHost, false)
        if (!ownsVisiblePane(previous))
            activePane = navigation.active
        syncingNavigation = false
        if (previous !== activePane && settled && activePane) {
            const pending = activePane.asking ? activePane : main && main.asking ? main
                : secondary && secondary.asking ? secondary : null
            if (pending) {
                paneFocused(pending)
                pending.focusInteraction()
            } else {
                activePane.focusView()
            }
        }
    }

    onNavigationChanged: syncNavigation()
    Component.onCompleted: syncNavigation()

    function paneFocused(pane) {
        if (syncingNavigation || !ownsVisiblePane(pane))
            return
        activePane = pane
        windows.focusPane(win, pane)
    }

    function activateOwner(pane) {
        if (!ownsVisiblePane(pane) && !navigationBlocked)
            windows.selectTab(win, pane.tabPrimary)
        if (ownsVisiblePane(pane)) {
            raise()
            requestActivate()
            if (pane.asking)
                pane.focusInteraction()
            else
                pane.focusView()
        }
    }

    function openTabFor(origin, path) {
        if (tabsEnabled && origin && !navigationBlocked)
            windows.openTab(win, origin, path)
    }
    // Exposed separately from `typing` so FolderPane can read chooser state
    // without a circular binding back through `activePane.typing`.
    readonly property bool chooserTyping: !!chooserBar.item && chooserBar.item.typing
    readonly property bool chooserAsking: !!chooserBar.item && chooserBar.item.asking
    // Whether keys are going into a text field. The right pane can go before
    // the window does when it closes, leaving activePane null.
    readonly property bool typing: (!!activePane && activePane.typing) || chooserTyping

    // The process works in the folder the window used last shows, in the
    // pane used last, for Omarchy's terminal key to open there.
    onActiveChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()
    onActivePaneChanged: if (active && activePane) activePane.paneBackend.keepWorkingDirectory()

    // Remembers the view between launches (~/.config/folio/folio.conf).
    Settings {
        property alias viewMode: win.viewMode
        property alias zoom: win.zoom
    }

    // Ctrl+Alt+N: a second pane on the right, starting where the active
    // one is. Pressed again, it moves the keyboard there.
    function openSplit() {
        if (!activePane || (!chooser && navigationBlocked))
            return
        const pane = rightPane || windows.openSplit(win, activePane.paneBackend.localStartPath())
        if (pane) {
            paneFocused(pane)
            pane.focusView()
        }
    }

    function closeSplit() {
        if (!rightPane)
            return
        if (chooser && (rightPane.modalOpen || (activePane && activePane.modalOpen)))
            return
        windows.closeSplit(win)
        if (leftPane && !rightPane)
            leftPane.focusView()
    }

    function selectTab(primary) {
        windows.selectTab(win, primary)
        if (primary === leftPane && activePane && !activePane.asking) {
            if (tabStrip.activeFocus)
                tabStrip.focusTabs()
            else
                activePane.focusView()
        }
    }

    function closeTab(primary) {
        if (!windows.closeTab(win, primary) && !navigationBlocked && primary !== leftPane)
            selectTab(primary)
    }

    Shortcut { sequence: "?"; enabled: !win.typing || win.helpVisible; onActivated: win.helpVisible = !win.helpVisible }
    Shortcut { sequence: "Escape"; enabled: win.helpVisible; onActivated: win.helpVisible = false }
    Shortcut { sequence: "Ctrl+Alt+N"; enabled: !win.typing; onActivated: win.openSplit() }
    Shortcut {
        sequence: "Ctrl+T"
        enabled: win.tabsEnabled && !win.typing && !win.navigationBlocked
        autoRepeat: false
        onActivated: win.openTabFor(win.activePane, "")
    }
    Shortcut {
        sequence: "Ctrl+W"
        enabled: chooser ? win.split && !win.rightPane.modalOpen && !(win.activePane && win.activePane.modalOpen)
                         : !!win.leftPane && !win.navigationBlocked && !win.typing
        autoRepeat: false
        onActivated: chooser ? win.closeSplit() : win.closeTab(win.leftPane)
    }
    Shortcut {
        sequence: "Ctrl+Shift+W"
        enabled: win.tabsEnabled && win.split && !win.navigationBlocked
        autoRepeat: false
        onActivated: win.closeSplit()
    }
    // Tab moves the keyboard: sidebar, left pane and its details column
    // (while there's an app to pick there), right pane and its details, and
    // around. Shift+Tab goes back.
    Shortcut { sequence: "Tab"; enabled: !win.typing; onActivated: win.moveKeyboard(1) }
    Shortcut { sequence: "Shift+Backtab"; enabled: !win.typing; onActivated: win.moveKeyboard(-1) }
    function moveKeyboard(step) {
        // A file chooser's bar is the last stop: its name, or its answer.
        const bar = chooserBar.item
        // Each pane, then its details, the same way round whichever has the
        // keyboard.
        if (!leftPane)
            return
        // The strip joins the keyboard cycle when there is a choice of tabs
        const useTabStop = tabsEnabled && navigation.tabs.length > 1
        const stops = useTabStop ? [tabStrip, sidebar] : [sidebar]
        const details = []
        for (const pane of split ? [leftPane, rightPane] : [leftPane]) {
            stops.push(pane)
            if (pane.details && pane.details.takesKeyboard) {
                stops.push(pane.details)
                details.push(pane.details)
            }
        }
        if (bar)
            stops.push(bar)
        const here = useTabStop && tabStrip.activeFocus ? tabStrip : sidebar.activeFocus ? sidebar : details.find(d => d.hasKeyboard)
                     ?? (bar && bar.hasKeyboard ? bar : activePane)
        const next = stops[(stops.indexOf(here) + step + stops.length) % stops.length]
        if (next === tabStrip)
            tabStrip.focusTabs()
        else if (next === sidebar)
            sidebar.focusSidebar()
        else if (details.includes(next))
            next.focusKeyboard()
        else if (next === bar)
            bar.focusKeyboard()
        else
            next.focusView()
    }

    Item {
        anchors.fill: parent
        enabled: win.settled
        opacity: win.settled ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 100 } }
        // A file chooser cancels on Escape that nothing inside wanted.
        Keys.enabled: !!chooser
        Keys.onEscapePressed: chooser.cancel()

        // The bar across the top; the panes' path bars draw over it.
        readonly property real barHeight: win.leftPane ? win.leftPane.pathBarHeight : 0
        readonly property real titleBarHeight: chooser ? windowControls.implicitHeight : tabStrip.height
        NavigationTabs {
            id: tabStrip
            anchors.left: parent.left
            anchors.right: windowControls.left
            anchors.rightMargin: windowDragArea.minimumWidth
            visible: win.tabsEnabled
            height: win.tabsEnabled ? implicitHeight : 0
            enabled: !win.navigationBlocked
            panes: win.navigation.tabs
            current: win.leftPane
            onActivateRequested: pane => {
                const keepStripFocus = tabStrip.activeFocus
                win.selectTab(pane)
                if (keepStripFocus && win.activePane && !win.activePane.asking)
                    tabStrip.focusTabs()
            }
            onCloseRequested: pane => win.closeTab(pane)
            onMoveRequested: (pane, index) => windows.moveTab(win, pane, index)
        }
        Item {
            id: windowDragArea
            readonly property real minimumWidth: Math.round(36 * theme.textScale)
            anchors.right: windowControls.left
            height: parent.titleBarHeight
            width: chooser ? parent.width - windowControls.width
                           : minimumWidth + Math.max(0, tabStrip.width - tabStrip.tabsWidth)
            FolioText {
                visible: !!chooser
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 8
                verticalAlignment: Text.AlignVCenter
                horizontalAlignment: Text.AlignLeft
                elide: Text.ElideRight
                text: win.title
                color: theme.brightForeground
            }
            DragHandler {
                target: null
                onActiveChanged: if (active) win.startSystemMove()
            }
            TapHandler {
                onDoubleTapped: win.toggleMaximized()
            }
        }
        Row {
            id: windowControls
            anchors.right: parent.right
            WindowButton {
                objectName: "minimizeWindow"
                glyph: "minimize"
                text: qsTr("Minimize")
                onClicked: win.showMinimized()
            }
            WindowButton {
                objectName: "maximizeWindow"
                glyph: win.maximized ? "restore-window" : "maximize"
                text: win.maximized ? qsTr("Restore window") : qsTr("Maximize")
                onClicked: win.toggleMaximized()
            }
            WindowButton {
                objectName: "closeWindow"
                glyph: "close"
                text: qsTr("Close")
                onClicked: win.close()
            }
        }
        Rectangle {
            y: parent.titleBarHeight
            width: parent.width
            height: parent.barHeight
            color: theme.background
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Qt.alpha(theme.foreground, 0.12) }
        }

        RowLayout {
            anchors.fill: parent
            anchors.topMargin: parent.titleBarHeight
            anchors.bottomMargin: chooserBar.item ? chooserBar.item.barHeight : 0
            spacing: 0

            Sidebar {
                id: sidebar
                pane: win.activePane
                hideViews: !!chooser && (chooser.mode === "save" || chooser.mode === "saveFiles")
                Layout.topMargin: parent.parent.barHeight
                Layout.preferredWidth: Math.round(190 * theme.textScale)
                Layout.fillHeight: true
            }
            Rectangle { Layout.topMargin: parent.parent.barHeight; Layout.fillHeight: true; implicitWidth: 1; color: Qt.alpha(theme.foreground, 0.12) }

            Item {
                id: leftHost
                Layout.fillWidth: true
                Layout.fillHeight: true
            }

            // openSplit() puts the right pane of a split here. Between the
            // panes the divider runs up through the top bar, so each path
            // reads as belonging to the files below it.
            Rectangle { visible: win.split; Layout.fillHeight: true; implicitWidth: 1; color: Qt.alpha(theme.foreground, 0.12) }
            Item {
                id: splitHost
                visible: win.split
                Layout.fillWidth: true
                Layout.fillHeight: true
            }
        }

        Loader {
            id: chooserBar
            anchors.fill: parent
            active: !!chooser
            sourceComponent: ChooserBar { pane: win.activePane }
        }

        Loader {
            id: help
            anchors.fill: parent
            active: win.helpVisible
            visible: active
            source: "HelpOverlay.qml"
            onLoaded: {
                item.choosing = !!chooser
                item.forceActiveFocus()
            }
        }
        Connections {
            target: help.item
            function onDismissed() { win.helpVisible = false }
        }
    }

    WindowResizeEdges { targetWindow: win }
}
