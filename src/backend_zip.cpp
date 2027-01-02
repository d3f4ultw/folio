#include "backend.h"

#include "fileops.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <QFutureWatcher>
#include <QPointer>
#include <QScopeGuard>
#include <QSet>
#include <QThreadPool>
#include <QtConcurrent>
#include <algorithm>
#include <limits>
#include <utility>

namespace {
using Catalog = std::shared_ptr<const ZipCatalog>;
using Callback = std::function<void(const ZipCatalog::LoadResult &)>;

struct ArchiveLookup {
    QString path;
    std::shared_ptr<std::atomic_bool> cancelled;
    QHash<quint64, Callback> readers;
};

struct ArchiveLoads {
    QThreadPool pool;
    QList<std::shared_ptr<ArchiveLookup>> jobs;
    QList<std::weak_ptr<const ZipCatalog>> live;
    QList<Catalog> recent;
    QSet<Backend *> panes;
    quint64 nextReader = 0;

    ArchiveLoads() { pool.setMaxThreadCount(2); }

    void start(const std::shared_ptr<ArchiveLookup> &job) {
        const auto cancelled = std::make_shared<std::atomic_bool>(false);
        job->cancelled = cancelled;
        auto *watcher = new QFutureWatcher<ZipCatalog::LoadResult>(QCoreApplication::instance());
        QObject::connect(watcher, &QFutureWatcherBase::finished, watcher, [this, watcher, job, cancelled] {
            watcher->deleteLater();
            auto result = watcher->future().takeResult();
            if (cancelled->load() && !job->readers.isEmpty()
                && (result.cancelled || (result.catalog && !result.catalog->matchesCurrentFile()))) {
                result.catalog.reset();
                // Keep the path and its slot until the previous worker has released the archive
                start(job);
                return;
            }
            jobs.removeOne(job);
            if (result.catalog && !job->readers.isEmpty()) {
                live.append(result.catalog);
                recent.prepend(result.catalog);
                while (recent.size() > 2)
                    recent.removeLast();
            }
            const auto readers = std::move(job->readers);
            for (const auto &reader : readers)
                reader(result);
        });
        watcher->setFuture(QtConcurrent::run(&pool, [path = job->path, cancelled] {
            return ZipCatalog::load(path, cancelled);
        }));
    }

    std::function<void()> request(const QString &path, Callback done) {
        constexpr int maxWork = 4;
        constexpr int maxReaders = 16;
        std::shared_ptr<ArchiveLookup> job;
        for (const auto &existing : jobs)
            if (existing->path == path) {
                job = existing;
                break;
            }
        if (job && job->readers.size() >= maxReaders)
            return {};
        if (!job) {
            const auto dropExpired = [this] {
                live.removeIf([](const auto &entry) { return entry.expired(); });
            };
            dropExpired();
            while (jobs.size() + live.size() >= maxWork && !recent.isEmpty()) {
                recent.removeLast();
                dropExpired();
            }
            if (jobs.size() + live.size() >= maxWork)
                return {};
            job = std::make_shared<ArchiveLookup>();
            job->path = path;
            jobs.append(job);
        }
        const quint64 id = ++nextReader;
        job->readers.insert(id, std::move(done));
        if (!job->cancelled)
            start(job);
        return [job, id] {
            job->readers.remove(id);
            if (job->readers.isEmpty())
                job->cancelled->store(true);
        };
    }

    Catalog retained(const QString &path) const {
        for (const auto &weak : live)
            if (auto catalog = weak.lock(); catalog && catalog->outerPath() == path && catalog->matchesCurrentFile())
                return catalog;
        return {};
    }
};

ArchiveLoads &archiveLoads() {
    static ArchiveLoads loads;
    return loads;
}
}

bool Backend::canExploreZip(const QString &path) const {
    return !m_zip && !m_choosing && m_fileOps && QDir::isAbsolutePath(path)
        && path.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive)
        && !path.startsWith(gvfsRoot() + '/') && !m_fileOps->inTrash(path)
        && m_fileOps->canExtract({path}) && !QFileInfo(path).isSymLink();
}

void Backend::exploreZip(const QString &path) {
    if (canExploreZip(path))
        loadArchive(QDir::cleanPath(path));
}

QString Backend::localStartPath() const {
    return m_zip ? QFileInfo(m_zip->outerPath()).absolutePath() : path();
}

void Backend::leaveArchive() {
    if (!m_zip)
        return;
    closeZipPreview();
    archiveLoads().panes.remove(this);
    m_zip.reset();
    m_zipDirectory = 0;
}

void Backend::cancelArchiveLoad() {
    ++m_zipRequest;
    if (!m_cancelZip)
        return;
    auto cancel = std::move(m_cancelZip);
    m_cancelZip = {};
    cancel();
    emit archiveLoadingChanged();
}

void Backend::archiveChanged() {
    setMessage(tr("The ZIP archive has changed or is no longer available."));
}

void Backend::loadArchive(const QString &path, int historyIndex) {
    cancelArchiveLoad();
    const Location wanted = historyIndex >= 0 ? m_history.at(historyIndex) : Location{path, {}, {}};
    const auto finish = [self = QPointer<Backend>(this), request = m_zipRequest, wanted, historyIndex](const ZipCatalog::LoadResult &result) {
        if (!self || request != self->m_zipRequest)
            return;
        if (self->m_cancelZip) {
            self->m_cancelZip = {};
            emit self->archiveLoadingChanged();
        }
        if (!self || request != self->m_zipRequest || result.cancelled)
            return;
        const auto &catalog = result.catalog;
        if (!catalog) {
            self->setMessage(result.error);
            return;
        }
        if (!catalog->matchesCurrentFile() || (wanted.archive && !(catalog->fingerprint() == *wanted.archive))) {
            self->archiveChanged();
            return;
        }
        const int node = wanted.memberIndex;
        const auto &nodes = catalog->nodes();
        if (node < 0 || node >= nodes.size() || !nodes.at(node).directory || nodes.at(node).path != wanted.member) {
            self->archiveChanged();
            return;
        }
        QString selection;
        if (historyIndex >= 0 && self->m_zip == catalog
            && catalog->nodes().at(self->m_zipDirectory).parent == node)
            selection = FolderModel::archiveId(*catalog, self->m_zipDirectory);
        self->commitArchive(catalog, node, historyIndex, selection);
    };
    if (auto cached = archiveLoads().retained(path)) {
        finish({std::move(cached), {}, false});
        return;
    }
    m_cancelZip = archiveLoads().request(path, finish);
    if (m_cancelZip)
        emit archiveLoadingChanged();
    else
        setMessage(tr("Too many ZIP archives are open or loading."));
}

void Backend::openArchiveItem(const QString &id) {
    if (!m_zip)
        return;
    const int node = FolderModel::archiveIndex(*m_zip, id);
    if (node < 0)
        return;
    const auto &item = m_zip->nodes().at(node);
    if (item.directory)
        cancelArchiveLoad();
    if (!m_zip->matchesCurrentFile()) {
        closeZipPreview();
        archiveChanged();
        return;
    }
    if (item.directory) {
        if (node != m_zipDirectory)
            commitArchive(m_zip, node);
    } else if (item.link || !item.ordinal) {
        setMessage(tr("This ZIP entry can't be previewed."));
    } else {
        m_pendingZipPreview = QStringList{"preview", "--zip-member",
            QString::fromLatin1(m_zip->outerPath().toUtf8().toBase64()), m_zip->fingerprint().token(),
            QString::number(*item.ordinal), QString::fromLatin1(item.path.toUtf8().toBase64())};
        m_previewed = FolderModel::archiveLabel(item.name);
        if (previewing()) {
            m_closingPreview = true;
            m_preview.kill();
        } else {
            startZipPreview();
        }
    }
}

ZipCatalog::CopySelection Backend::zipSelection(const QString &id, bool selected) {
    if (!m_zip || !m_fileOps || m_choosing)
        return {};
    QStringList ids = selected ? m_folder.selectedArchiveIds() : QStringList{};
    if (ids.isEmpty() && !id.isEmpty())
        ids << id;
    if (ids.isEmpty())
        return {};
    if (!m_zip->matchesCurrentFile()) {
        archiveChanged();
        return {};
    }
    ZipCatalog::CopySelection selection{m_zip->outerPath(), m_zip->fingerprint(), {}, 0};
    selection.entries.reserve(ids.size());
    for (const QString &itemId : ids) {
        const int index = FolderModel::archiveIndex(*m_zip, itemId);
        if (index < 0)
            return {};
        const auto &item = m_zip->nodes().at(index);
        if (item.directory || item.link || !item.ordinal || !item.size) {
            setMessage(tr("Select only regular files to copy from a ZIP."));
            return {};
        }
        if (*item.size > quint64(std::numeric_limits<qint64>::max() - selection.totalBytes)) {
            setMessage(tr("The ZIP selection is too large to copy."));
            return {};
        }
        selection.entries.append({item.path, *item.ordinal, *item.size});
        selection.totalBytes += qint64(*item.size);
    }
    return selection;
}

int Backend::zipEditDirectory(const QString &id) const {
    if (!m_zip || !m_fileOps || m_choosing || m_cancelZip)
        return -1;
    const int node = id.isEmpty() ? m_zipDirectory : FolderModel::archiveIndex(*m_zip, id);
    return node >= 0 && m_zip->nodes().at(node).directory ? node : -1;
}

bool Backend::canDropIntoZip(const QList<QUrl> &urls, const QString &targetId) const {
    return zipEditDirectory(targetId) >= 0 && !urls.isEmpty() && urls.size() <= ZipCatalog::MaxImports
        && std::all_of(urls.cbegin(), urls.cend(), [](const QUrl &url) {
            const QFileInfo source(url.toLocalFile());
            return url.isLocalFile() && source.isAbsolute() && !source.isSymLink() && source.isFile();
        });
}

bool Backend::dropIntoZip(const QList<QUrl> &urls, const QString &targetId) {
    return canDropIntoZip(urls, targetId) && importIntoZip(m_fileOps->localPaths(urls), targetId);
}

void Backend::pasteIntoZip() {
    if (zipEditDirectory({}) >= 0)
        importIntoZip(m_fileOps->zipImportClipboardPaths(), {});
}

bool Backend::importIntoZip(const QStringList &paths, const QString &id) {
    const int directory = zipEditDirectory(id);
    if (directory < 0)
        return false;
    if (paths.isEmpty()) {
        setMessage(tr("Copy regular files to add them to this ZIP."));
        return false;
    }
    const auto previous = m_zip;
    return m_fileOps->editZip(previous, {paths, previous->nodes().at(directory).path, {}},
        [self = QPointer<Backend>(this), previous](const Catalog &updated) {
            editedZip(self.data(), previous, updated);
        });
}

QStringList Backend::zipDeleteIds(const QString &id) const {
    if (zipEditDirectory({}) < 0)
        return {};
    QStringList ids = m_folder.selectedArchiveIds();
    if (ids.isEmpty() && !id.isEmpty())
        ids << id;
    return ids;
}

void Backend::deleteZipEntries(const QStringList &ids) {
    if (ids.isEmpty() || zipEditDirectory({}) < 0)
        return;
    const auto previous = m_zip;
    QVector<int> indices;
    indices.reserve(ids.size());
    for (const QString &id : ids) {
        const int index = FolderModel::archiveIndex(*previous, id);
        if (index <= 0) {
            emit m_fileOps->failed(tr("The ZIP archive has changed or is no longer available."));
            return;
        }
        indices << index;
    }
    m_fileOps->editZip(previous, {{}, {}, indices}, [self = QPointer<Backend>(this), previous](const Catalog &updated) {
        editedZip(self.data(), previous, updated);
    });
}

void Backend::editedZip(Backend *origin, const Catalog &previous, const Catalog &updated) {
    auto &loads = archiveLoads();
    loads.live.removeIf([&](const auto &entry) {
        const auto catalog = entry.lock();
        return !catalog || catalog == previous;
    });
    loads.live.append(updated);
    loads.recent.removeAll(previous);
    loads.recent.prepend(updated);
    while (loads.recent.size() > 2)
        loads.recent.removeLast();

    QHash<QString, int> directories;
    for (int i = 0; i < updated->nodes().size(); ++i)
        if (updated->nodes().at(i).directory)
            directories.insert(updated->nodes().at(i).path, i);
    QList<QPointer<Backend>> panes{origin};
    for (Backend *pane : loads.panes)
        if (pane != origin)
            panes.append(pane);
    for (const auto &pane : std::as_const(panes))
        if (pane)
            pane->refreshEditedZip(*previous, updated, directories);
}

void Backend::refreshEditedZip(const ZipCatalog &previous, const Catalog &updated,
                               const QHash<QString, int> &directories) {
    for (Location &location : m_history) {
        if (!location.archive || location.path != previous.outerPath() || !(*location.archive == previous.fingerprint()))
            continue;
        while (!directories.contains(location.member))
            location.member = location.member.section(QLatin1Char('/'), 0, -2);
        location.memberIndex = directories.value(location.member);
        location.archive = updated->fingerprint();
    }
    if (m_zip && m_zip->outerPath() == previous.outerPath() && m_zip->fingerprint() == previous.fingerprint()
        && m_index >= 0)
        commitArchive(updated, m_history.at(m_index).memberIndex, m_index);
}

void Backend::copyZipFiles(const QString &id) {
    auto selection = zipSelection(id, true);
    if (!selection.entries.isEmpty())
        m_fileOps->copyZip(std::move(selection));
}

QString Backend::zipDragToken(const QString &id, bool selected) {
    auto selection = zipSelection(id, selected);
    return selection.entries.isEmpty() ? QString{} : m_fileOps->startZipDrag(std::move(selection));
}

void Backend::startZipPreview() {
    if (m_pendingZipPreview.isEmpty())
        return;
    const auto args = std::exchange(m_pendingZipPreview, {});
    m_zipPreview = true;
    m_closingPreview = false;
    m_preview.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    m_preview.start(QCoreApplication::applicationFilePath(), args);
    m_preview.closeWriteChannel();
}

void Backend::closeZipPreview() {
    m_pendingZipPreview.clear();
    if (m_zipPreview && previewing()) {
        m_closingPreview = true;
        m_preview.kill();
    }
}

void Backend::commitArchive(Catalog catalog, int node, int historyIndex, const QString &selection) {
    constexpr int maxArchivePanes = 4;
    auto &panes = archiveLoads().panes;
    if (!panes.contains(this) && panes.size() >= maxArchivePanes) {
        setMessage(tr("Too many ZIP archives are open or loading."));
        return;
    }
    closeZipPreview();
    panes.insert(this);
    const bool wasNavigating = m_navigating;
    if (!wasNavigating) {
        m_navigating = true;
        emit navigatingChanged();
    }
    const auto finish = qScopeGuard([&] {
        if (!wasNavigating) {
            m_navigating = false;
            emit navigatingChanged();
        }
    });
    if (historyIndex >= 0) {
        m_index = historyIndex;
    } else {
        m_history = m_history.mid(0, m_index + 1);
        m_history.append(Location{catalog->outerPath(), catalog->nodes().at(node).path, catalog->fingerprint(), node});
        m_index = m_history.size() - 1;
    }
    m_pendingSelection = selection;
    m_arrival = selection.isEmpty() ? Arrival::First : Arrival::LeftBehind;
    setMessage({});
    const bool changedFolder = !m_zip || m_zip->outerPath() != catalog->outerPath()
        || m_zip->nodes().at(m_zipDirectory).path != catalog->nodes().at(node).path;
    if (changedFolder) {
        m_temporarySort = false;
        m_zipSort = defaultSort();
    }
    m_zip = std::move(catalog);
    m_zipDirectory = node;
    m_folder.setArchive(m_zip, node, m_zipSort, foldersFirstDefault());
    emit pathChanged();
    emit placeChanged();
    emit historyChanged();
}
