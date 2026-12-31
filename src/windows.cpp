#include "windows.h"

#include <QDir>
#include <QFileInfo>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QVariantList>
#include <QUrl>
#include <utility>

#include "backend.h"
#include "fileops.h"
#include "foreignparent.h"

static void initQmlCache() {
    Q_INIT_RESOURCE(qmlcache_folio_core);
}

QString Windows::startPath(const QString &arg, QString *select) {
    if (arg.isEmpty())
        return QDir::homePath();
    const QUrl url(arg);
    const QString path = url.isLocalFile() ? url.toLocalFile() : QFileInfo(arg).absoluteFilePath();
    const QFileInfo info(path);
    if (info.isDir())
        return info.absoluteFilePath();
    if (info.exists() || info.isSymLink()) {
        if (select)
            *select = info.fileName();
        return info.absolutePath();
    }
    return QDir::homePath();
}

Windows::Windows(QQmlEngine *engine, Plugins *plugins, Places *places, QObject *parent)
    : QObject(parent), m_engine(engine), m_plugins(plugins), m_places(places),
      m_component((initQmlCache(), engine), QUrl("qrc:/FolioUI/Main.qml")),
      m_pane(engine, QUrl("qrc:/FolioUI/FolderPane.qml")) {
    // Main.qml calls windows.openSplit() and windows.closeSplit().
    engine->rootContext()->setContextProperty("windows", this);
    // Only a file chooser's windows have one.
    engine->rootContext()->setContextProperty("chooser", static_cast<QObject *>(nullptr));
}

Windows::~Windows() {
    const auto releasing = std::exchange(m_releasing, {});
    for (const auto &item : releasing)
        delete item.data();
    const auto open = std::exchange(m_windows, {});
    for (const Window &w : open) {
        if (w.item)
            w.item->disconnect(this);
        for (const Tab &tab : w.tabs) {
            delete tab.split.item.data();
            delete tab.main.item.data();
        }
        delete w.item.data();
    }
}

Windows::Pane Windows::makePane(QQmlContext *parent, bool choosing, const QVariantMap &initial) {
    Pane pane;
    pane.context = new QQmlContext(parent, this);
    pane.backend = new Backend({}, this);
    pane.backend->setPlugins(m_plugins);
    if (m_places)
        pane.backend->setPlaces(m_places);
    pane.fileOps = new FileOps(this);
    pane.backend->setFileOps(pane.fileOps);
    pane.backend->setChoosing(choosing);
    pane.context->setContextProperty("backend", pane.backend);
    pane.context->setContextProperty("fileOps", pane.fileOps);
    pane.item = m_pane.createWithInitialProperties(initial, pane.context);
    if (!pane.item) {
        qWarning().noquote() << m_pane.errorString();
        release(pane);
        return {};
    }
    QQmlEngine::setObjectOwnership(pane.item, QQmlEngine::CppOwnership);
    connect(pane.backend, &Backend::newWindowRequested, this, [this](const QString &path) { open(path); });
    return pane;
}

Backend *Windows::open(const QString &folder, const QString &select, QObject *chooser, const QString &parentWindow) {
    Window entry;
    entry.context = new QQmlContext(m_engine->rootContext(), this);
    entry.choosing = chooser != nullptr;
    if (chooser)
        entry.context->setContextProperty("chooser", chooser);
    Pane primary = makePane(entry.context, entry.choosing);
    if (!primary.item) {
        entry.context->deleteLater();
        return nullptr;
    }
    entry.tabs.append(Tab{primary, {}, false});
    entry.item = m_component.createWithInitialProperties({{"navigation", navigation(entry)}}, entry.context);
    auto *window = qobject_cast<QQuickWindow *>(entry.item);
    if (!window) {
        qWarning().noquote() << m_component.errorString();
        release(primary);
        releaseItem(entry.item);
        entry.context->deleteLater();
        return nullptr;
    }
    if (!parentWindow.isEmpty())
        ForeignParent::attach(window, parentWindow);
    m_windows.prepend(entry);
    connect(window, &QQuickWindow::closing, this, [this, window] { close(window); });

    if (select.isEmpty()) {
        primary.backend->navigate(folder);
    } else {
        if (select.startsWith('.'))
            primary.backend->folder()->setShowHidden(true);
        primary.backend->showItem(folder + "/" + select);
    }
    return primary.backend;
}

Backend *Windows::latest() const {
    return m_windows.isEmpty() ? nullptr : m_windows.first().tabs.at(m_windows.first().current).main.backend;
}

void Windows::close(QObject *window) {
    for (int i = 0; i < m_windows.size(); ++i) {
        if (m_windows[i].item != window)
            continue;
        Window entry = m_windows.takeAt(i);
        for (Tab &tab : entry.tabs) {
            release(tab.split);
            release(tab.main);
        }
        releaseItem(entry.item);
        entry.context->deleteLater();
        return;
    }
}

Windows::Window *Windows::find(QObject *window) {
    for (Window &w : m_windows)
        if (w.item == window)
            return &w;
    return nullptr;
}

int Windows::indexOf(const Window &window, const QObject *primary) {
    for (int i = 0; i < window.tabs.size(); ++i)
        if (window.tabs.at(i).main.item == primary)
            return i;
    return -1;
}

QVariantMap Windows::navigation(const Window &window) {
    QVariantList tabs;
    for (const Tab &tab : window.tabs)
        tabs.append(QVariant::fromValue(tab.main.item.data()));
    const Tab &tab = window.tabs.at(window.current);
    return {{"tabs", tabs}, {"left", QVariant::fromValue(tab.main.item.data())},
            {"right", QVariant::fromValue(tab.split.item.data())},
            {"active", QVariant::fromValue((tab.splitActive ? tab.split : tab.main).item.data())}};
}

void Windows::publish(const Window &window) {
    const QVariantMap state = navigation(window);
    if (auto *item = window.item.data())
        item->setProperty("navigation", state);
}

bool Windows::needsPane(const Pane &pane) {
    if (!pane.item)
        return false;
    if (pane.item->property("asking").toBool())
        return true;
    if (!pane.fileOps->needsPane() && !pane.backend->mounter()->busy() && pane.backend->busy().isEmpty())
        return false;
    pane.backend->showMessage(tr("Wait for the operation to finish before closing."));
    return true;
}

bool Windows::openTab(QObject *window, QObject *origin, const QString &folder) {
    Window *w = find(window);
    if (!w || w->choosing || window->property("navigationBlocked").toBool())
        return false;
    const Tab &current = w->tabs.at(w->current);
    const Pane &source = current.splitActive ? current.split : current.main;
    if (source.item != origin)
        return false;
    const QPointer<Backend> originBackend = source.backend;
    const QString path = folder.isEmpty() ? source.backend->localStartPath() : folder;
    const bool useHome = folder.isEmpty() && !QFileInfo(path).isDir();
    if (!folder.isEmpty() && !QDir::isAbsolutePath(path))
        return false;
    Pane primary = makePane(w->context, false, {{"viewMode", window->property("viewMode")}, {"zoom", window->property("zoom")}});
    if (!primary.item)
        return false;
    primary.backend->navigate(useHome ? QDir::homePath() : path);
    if (primary.backend->path().isEmpty() || !primary.backend->message().isEmpty()) {
        if (originBackend)
            originBackend->showMessage(primary.backend->message());
        release(primary);
        return false;
    }
    w = find(window);
    if (!w || !originBackend || window->property("navigationBlocked").toBool()
        || window->property("activePane").value<QObject *>() != origin) {
        release(primary);
        return false;
    }
    ++w->current;
    w->tabs.insert(w->current, Tab{primary, {}, false});
    publish(*w);
    return true;
}

bool Windows::selectTab(QObject *window, QObject *primary) {
    Window *w = find(window);
    if (!w || w->choosing)
        return false;
    const int index = indexOf(*w, primary);
    if (index < 0)
        return false;
    if (index == w->current)
        return true;
    if (window->property("navigationBlocked").toBool())
        return false;
    w->current = index;
    publish(*w);
    return true;
}

bool Windows::closeTab(QObject *window, QObject *primary) {
    Window *w = find(window);
    if (!w || w->choosing || window->property("navigationBlocked").toBool())
        return false;
    const int index = indexOf(*w, primary);
    if (index < 0 || needsPane(w->tabs.at(index).main) || needsPane(w->tabs.at(index).split))
        return false;
    if (w->tabs.size() == 1) {
        if (auto *quickWindow = qobject_cast<QQuickWindow *>(window))
            return quickWindow->close();
        return false;
    }
    Tab removed = w->tabs.takeAt(index);
    if (index < w->current || w->current == w->tabs.size())
        --w->current;
    publish(*w);
    release(removed.split);
    release(removed.main);
    return true;
}

bool Windows::moveTab(QObject *window, QObject *primary, int index) {
    Window *w = find(window);
    if (!w || w->choosing || index < 0 || index >= w->tabs.size()
        || window->property("navigationBlocked").toBool())
        return false;
    const int from = indexOf(*w, primary);
    if (from < 0)
        return false;
    const auto active = w->tabs.at(w->current).main.item;
    w->tabs.move(from, index);
    w->current = indexOf(*w, active);
    publish(*w);
    return true;
}

void Windows::focusPane(QObject *window, QObject *pane) {
    if (Window *w = find(window)) {
        Tab &tab = w->tabs[w->current];
        if (tab.main.item == pane || tab.split.item == pane)
            tab.splitActive = tab.split.item == pane;
    }
}

QObject *Windows::openSplit(QObject *window, const QString &folder) {
    Window *w = find(window);
    if (!w)
        return nullptr;
    const auto &current = w->tabs.at(w->current);
    if (current.split.item)
        return current.split.item;
    const auto origin = current.main.item;
    const auto viewMode = origin->property("viewMode");
    const auto zoom = origin->property("zoom");
    Pane pane = makePane(w->context, w->choosing, {{"closable", true}, {"viewMode", viewMode}, {"zoom", zoom}});
    if (!pane.item)
        return nullptr;
    pane.backend->navigate(folder);
    w = find(window);
    if (!w || !origin || w->tabs.at(w->current).main.item != origin) {
        release(pane);
        return nullptr;
    }
    w->tabs[w->current].split = pane;
    publish(*w);
    return pane.item;
}

void Windows::closeSplit(QObject *window) {
    Window *w = find(window);
    if (!w)
        return;
    Tab &tab = w->tabs[w->current];
    if (!tab.split.item || (!w->choosing && (needsPane(tab.split) || window->property("navigationBlocked").toBool())))
        return;
    Pane removed = std::exchange(tab.split, {});
    tab.splitActive = false;
    publish(*w);
    release(removed);
}

void Windows::releaseItem(QObject *item) {
    if (!item)
        return;
    m_releasing.removeIf([](const QPointer<QObject> &entry) { return entry.isNull(); });
    m_releasing.append(item);
    item->deleteLater();
}

void Windows::release(Pane &pane) {
    // File work keeps its existing drain and quit-lock lifetime after its pane
    releaseItem(pane.item);
    if (pane.backend)
        pane.backend->deleteLater();
    if (pane.fileOps)
        pane.fileOps->deleteWhenDone();
    if (pane.context)
        pane.context->deleteLater();
    pane = {};
}
