#include "foldermodel.h"

#include <QFile>
#include <algorithm>
#include <utility>

using FolderSizes::Jobs;
using FolderSizes::State;

namespace {
constexpr int overscan = 4;
constexpr int paneAdmissions = 8;
constexpr int rowsPerScan = 1024;
constexpr int longestRefreshIntervalMs = 300'000;
}

bool FolderModel::folderSizesEligible() const {
    return m_sizeListingCommitted && m_path.startsWith('/') && m_query.isEmpty()
        && !isTrash(m_path);
}

QVariant FolderModel::folderSizeData(const Entry &entry, int role) const {
    if (!entry.isDir || !folderSizesEligible())
        return role == FolderSizeStateRole ? QVariant(QString()) : QVariant(qint64(0));
    const auto it = m_folderSizes.constFind(entry.path);
    const bool waiting = it == m_folderSizes.cend() || it->stale;
    if (role == FolderTotalBytesRole)
        return waiting ? qint64(0) : it->result.bytes;
    const State state = waiting ? State::Pending : it->result.state;
    switch (state) {
    case State::Known: return QStringLiteral("known");
    case State::Partial: return QStringLiteral("partial");
    case State::Unavailable: return QStringLiteral("unavailable");
    case State::Pending: return QStringLiteral("pending");
    }
    return {};
}

void FolderModel::refresh() {
    invalidateFolderSizes(m_path);
    reload();
}

void FolderModel::invalidateFolderSizes(const QString &path, bool descendants) {
    if (path.startsWith('/'))
        Jobs::instance().invalidate(path, descendants);
}

void FolderModel::setFolderSizeRange(int first, int last) {
    m_sizeFirst = first;
    m_sizeLast = last;
    if (first < 0 || last < first || !folderSizesEligible()) {
        m_sizeVisiblePaths.clear();
        releaseFolderSizeRequests();
        return;
    }

    auto &jobs = Jobs::instance();
    connect(&jobs, &Jobs::invalidated, this, &FolderModel::invalidateAppliedFolderSizes, Qt::UniqueConnection);
    connect(&jobs, &Jobs::capacityAvailable, this, &FolderModel::onFolderSizeCapacityAvailable, Qt::UniqueConnection);

    QSet<QString> paths;
    const int end = qMin(count() - 1, last + overscan);
    for (int row = qMax(0, first - overscan); row <= end; ++row) {
        const Entry &entry = m_entries.at(row);
        if (!entry.isDir)
            continue;
        paths.insert(entry.path);
    }
    m_sizeVisiblePaths = std::move(paths);
    if (m_sort != "size") {
        for (const QString &path : m_folderSizeRequests.keys()) {
            if (!m_sizeVisiblePaths.contains(path)) {
                m_folderSizeRequests.remove(path);
                jobs.release(this, path);
            }
        }
    }
    expireFolderSizes();
}

void FolderModel::stopFolderSizes() {
    setFolderSizeRange(-1, -1);
    m_sizeReorderDeferred = false;
    m_sizeScanRow = 0;
    if (std::exchange(m_sizeOrderShown, false) && m_sort == "size")
        reload();
}

void FolderModel::setFolderSizeReorderDeferred(bool deferred) {
    m_sizeReorderDeferred = deferred;
    if (!deferred)
        scheduleFolderSizes();
}

void FolderModel::onFolderSizeCapacityAvailable() {
    scheduleFolderSizes();
}

void FolderModel::releaseFolderSizeRequests() {
    m_sizePump.stop();
    m_sizeOrderTimer.stop();
    m_sizeExpiry.stop();
    m_sizeScanRow = 0;
    if (m_folderSizeRequests.isEmpty())
        return;
    const auto requests = std::exchange(m_folderSizeRequests, {});
    for (auto it = requests.cbegin(); it != requests.cend(); ++it)
        Jobs::instance().release(this, it.key());
}

void FolderModel::syncFolderSizeRows() {
    m_sizeScanRow = 0;
    m_sizeOrderDirty = true;
    for (auto it = m_folderSizes.begin(); it != m_folderSizes.end();) {
        const int row = indexOfPath(it.key());
        const Entry *entry = row < 0 ? nullptr : &m_entries.at(row);
        if (!entry || entry->folderInode != it->inode || entry->folderDevice != it->device || entry->folderMount != it->mount
            || entry->folderChangedSeconds != it->changedSeconds || entry->folderChangedNanos != it->changedNanos)
            it = m_folderSizes.erase(it);
        else
            ++it;
    }
    for (const QString &path : m_folderSizeRequests.keys()) {
        if (indexOfPath(path) < 0) {
            m_folderSizeRequests.remove(path);
            Jobs::instance().release(this, path);
        }
    }
    setFolderSizeRange(m_sizeFirst, m_sizeLast);
}

void FolderModel::invalidateAppliedFolderSizes(const QString &path, bool descendants, bool includeSelf) {
    const auto affected = [&](const QString &folder) {
        return (includeSelf || folder != path)
            && (FolderSizes::contains(folder, path) || (descendants && FolderSizes::contains(path, folder)));
    };
    QVector<int> changed;
    for (auto it = m_folderSizes.begin(); it != m_folderSizes.end();) {
        if (affected(it.key())) {
            const int row = indexOfPath(it.key());
            if (row >= 0)
                changed.push_back(row);
            it = m_folderSizes.erase(it);
        } else {
            ++it;
        }
    }
    bool removedRequest = false;
    for (const QString &request : m_folderSizeRequests.keys())
        if (affected(request)) {
            m_folderSizeRequests.remove(request);
            removedRequest = true;
        }
    if (changed.isEmpty() && !removedRequest)
        return;
    for (int row : std::as_const(changed))
        notifyFolderSize(row);
    m_sizeScanRow = 0;
    m_sizeOrderDirty = true;
    if (m_sizeFirst >= 0)
        m_sizePump.start(120);
    scheduleFolderSizeExpiry();
}

void FolderModel::notifyFolderSize(int row) {
    emit dataChanged(index(row), index(row), {FolderSizeStateRole, FolderTotalBytesRole});
}

void FolderModel::scheduleFolderSizes(int delay) {
    if (m_sizeFirst >= 0 && folderSizesEligible() && !m_sizePump.isActive())
        m_sizePump.start(delay);
}

void FolderModel::scheduleFolderSizeExpiry() {
    qint64 next = longestRefreshIntervalMs + 1;
    for (const QString &path : m_sizeVisiblePaths) {
        const auto size = m_folderSizes.constFind(path);
        if (size != m_folderSizes.cend() && !size->stale)
            next = qMin(next, size->result.freshUntil.remainingTime());
    }
    if (m_sizeFirst >= 0 && next <= longestRefreshIntervalMs)
        m_sizeExpiry.start(qMax(1, int(next)));
    else
        m_sizeExpiry.stop();
}

void FolderModel::expireFolderSizes() {
    for (const QString &path : m_sizeVisiblePaths) {
        auto size = m_folderSizes.find(path);
        if (size == m_folderSizes.end() || size->stale || !size->result.freshUntil.hasExpired())
            continue;
        size->stale = true;
        const int row = indexOfPath(path);
        if (row >= 0)
            notifyFolderSize(row);
    }
    scheduleFolderSizeExpiry();
    scheduleFolderSizes();
}

bool FolderModel::requestFolderSize(const Entry &entry) {
    const auto existing = m_folderSizes.constFind(entry.path);
    if (!entry.isDir || (existing != m_folderSizes.cend() && !existing->stale)
        || m_folderSizeRequests.contains(entry.path))
        return true;
    if (m_folderSizeRequests.size() >= paneAdmissions)
        return false;

    const QString path = entry.path;
    const quint64 ticket = ++m_sizeRequestNumber;
    AppliedFolderSize expected{{}, entry.folderInode, entry.folderDevice,
                               entry.folderChangedSeconds, entry.folderChangedNanos, entry.folderMount};
    FolderSizes::Request request{m_path, path, m_sizeAnchor, expected.inode, expected.device,
                                  expected.changedSeconds, expected.changedNanos};
    request.mount = expected.mount;
    const auto open = m_open.constFind(path);
    if (open != m_open.cend())
        for (const Entry &child : *open) {
            const auto subtotal = m_folderSizes.constFind(child.path);
            if (subtotal == m_folderSizes.cend() || subtotal->stale || subtotal->result.state != State::Known
                || subtotal->result.freshUntil.hasExpired())
                continue;
            request.children.insert(QFile::encodeName(child.name), {
                subtotal->inode, subtotal->device, subtotal->changedSeconds, subtotal->changedNanos,
                subtotal->result.bytes, subtotal->result.freshUntil
            });
            if (request.children.size() == paneAdmissions)
                break;
        }
    m_folderSizeRequests.insert(path, ticket);
    const bool admitted = Jobs::instance().request(request, this,
        [this, path, ticket, expected](FolderSizes::Result result) mutable {
            if (m_folderSizeRequests.value(path) != ticket)
                return;
            m_folderSizeRequests.remove(path);
            const int row = indexOfPath(path);
            if (row >= 0 && m_sizeFirst >= 0 && folderSizesEligible()) {
                const Entry &current = m_entries.at(row);
                if (current.folderInode == expected.inode && current.folderDevice == expected.device
                    && current.folderMount == expected.mount
                    && current.folderChangedSeconds == expected.changedSeconds
                    && current.folderChangedNanos == expected.changedNanos) {
                    const auto previous = m_folderSizes.constFind(path);
                    const bool hadSize = previous != m_folderSizes.cend();
                    const bool unchanged = hadSize && previous->result.state == result.state
                                        && previous->result.bytes == result.bytes;
                    const bool changedOnRefresh = hadSize && previous->stale && !unchanged;
                    if (unchanged && previous->stale) {
                        // Revalidate missed writes only while demanded, with
                        // backoff when successive measurements agree
                        expected.refreshInterval = qMin(longestRefreshIntervalMs, previous->refreshInterval * 2);
                        result.freshUntil = QDeadlineTimer(expected.refreshInterval);
                    }
                    m_sizeOrderDirty |= !unchanged && (result.state == State::Known
                        || (hadSize && previous->result.state == State::Known));
                    expected.result = result;
                    m_folderSizes.insert(path, expected);
                    notifyFolderSize(row);
                    if (changedOnRefresh)
                        Jobs::instance().invalidate(path, false, false);
                    if (m_sizeVisiblePaths.contains(path))
                        scheduleFolderSizeExpiry();
                } else {
                    m_sizeScanRow = 0;
                }
            }
            scheduleFolderSizes();
        });
    if (!admitted)
        m_folderSizeRequests.remove(path);
    return admitted;
}

void FolderModel::pumpFolderSizes() {
    if (m_sizeFirst < 0 || !folderSizesEligible())
        return;

    const int end = qMin(count() - 1, m_sizeLast + overscan);
    for (int row = qMax(0, m_sizeFirst - overscan); row <= end; ++row)
        if (!requestFolderSize(m_entries.at(row)))
            return;

    if (m_sort != "size")
        return;

    const int limit = qMin(count(), m_sizeScanRow + rowsPerScan);
    while (m_sizeScanRow < limit) {
        if (!requestFolderSize(m_entries.at(m_sizeScanRow)))
            return;
        ++m_sizeScanRow;
    }
    if (m_sizeScanRow < count()) {
        scheduleFolderSizes();
    } else if (m_folderSizeRequests.isEmpty() && m_sizeOrderDirty && !m_sizeReorderDeferred
               && !m_sizeOrderTimer.isActive()) {
        m_sizeOrderTimer.start();
    }
}

void FolderModel::commitFolderSizeOrder() {
    if (m_sort != "size" || m_loading || m_sizeFirst < 0 || m_sizeReorderDeferred || m_sizeScanRow < count()
        || !m_folderSizeRequests.isEmpty() || !std::exchange(m_sizeOrderDirty, false))
        return;

    const auto nameBefore = before("name");
    const auto compareFolders = [&](int a, int b) {
        const auto &left = m_entries.at(a);
        const auto &right = m_entries.at(b);
        if (left.isDir != right.isDir)
            return m_foldersFirst ? left.isDir : !left.isDir;
        if (!left.isDir)
            return false; // File order already comes from the ordinary listing
        const auto l = m_folderSizes.constFind(left.path);
        const auto r = m_folderSizes.constFind(right.path);
        const bool lKnown = l != m_folderSizes.cend() && l->result.state == State::Known;
        const bool rKnown = r != m_folderSizes.cend() && r->result.state == State::Known;
        if (lKnown != rKnown)
            return lKnown;
        if (lKnown && l->result.bytes != r->result.bytes)
            return l->result.bytes > r->result.bytes;
        if (nameBefore(left, right))
            return true;
        if (nameBefore(right, left))
            return false;
        return left.path < right.path;
    };

    // Build the permutation by sibling groups so a moved folder keeps its
    // entire expanded subtree and stable file ordering
    QVector<QVector<int>> children(count() + 1);
    QVector<int> parents{count()};
    for (int row = 0; row < count(); ++row) {
        const int depth = m_entries.at(row).depth;
        parents.resize(depth + 1);
        children[parents.constLast()].append(row);
        parents.append(row);
    }
    QVector<int> order;
    order.reserve(count());
    const auto append = [&](auto &self, int parent) -> void {
        auto &siblings = children[parent];
        std::stable_sort(siblings.begin(), siblings.end(), compareFolders);
        for (int child : std::as_const(siblings)) {
            order.append(child);
            if (!children.at(child).isEmpty())
                self(self, child);
        }
    };
    append(append, count());
    bool changed = false;
    for (int row = 0; row < order.size(); ++row)
        changed |= order.at(row) != row;
    if (!changed)
        return;

    emit folderSizeOrderAboutToChange();
    emit layoutAboutToBeChanged({}, VerticalSortHint);
    const auto oldIndexes = persistentIndexList();
    QModelIndexList newIndexes;
    QVector<int> newRows(count());
    QVector<Entry> sorted;
    sorted.reserve(count());
    for (int oldRow : std::as_const(order)) {
        newRows[oldRow] = sorted.size();
        sorted.append(std::move(m_entries[oldRow]));
    }
    for (const QModelIndex &old : oldIndexes)
        newIndexes.append(index(newRows.at(old.row())));
    m_entries = std::move(sorted);
    m_pathIndexDirty = true;
    m_sizeOrderShown = true;
    changePersistentIndexList(oldIndexes, newIndexes);
    emit layoutChanged({}, VerticalSortHint);
    emit folderSizeOrderChanged();
}
