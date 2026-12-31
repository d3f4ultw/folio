#include "foldermodel.h"

#include <algorithm>
#include <limits>

QStringList FolderModel::selectedArchiveIds() const {
    QStringList ids;
    if (m_archive && !m_selected.isEmpty())
        for (const Entry &entry : m_entries)
            if (m_selected.contains(entry.key()))
                ids << entry.key();
    return ids;
}

QString FolderModel::archiveId(const ZipCatalog &catalog, int node) {
    return catalog.generation().toString(QUuid::WithoutBraces) + ':' + QString::number(node);
}

int FolderModel::archiveIndex(const ZipCatalog &catalog, const QString &id) {
    if (id.size() < 38 || id.at(36) != ':' || id.first(36) != catalog.generation().toString(QUuid::WithoutBraces))
        return -1;
    bool ok;
    const int node = id.sliced(37).toInt(&ok);
    return ok && node >= 0 && node < catalog.nodes().size() && archiveId(catalog, node) == id ? node : -1;
}

QString FolderModel::archiveLabel(const QString &name) {
    const auto escaped = [](QChar c) {
        return c == '\\' || c.category() == QChar::Other_Control || c.category() == QChar::Other_Format
               || c == QChar::LineSeparator || c == QChar::ParagraphSeparator;
    };
    if (std::none_of(name.cbegin(), name.cend(), escaped))
        return name;
    QString label;
    label.reserve(name.size());
    for (QChar c : name) {
        if (c == '\\')
            label += QStringLiteral("\\\\");
        else if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format
                 || c == QChar::LineSeparator || c == QChar::ParagraphSeparator)
            label += QStringLiteral("\\u%1").arg(uint(c.unicode()), 4, 16, QLatin1Char('0'));
        else
            label += c;
    }
    return label;
}

QString FolderModel::locationKey() const {
    return m_archive ? archiveId(*m_archive, m_archiveDirectory) : m_path;
}

void FolderModel::setArchive(std::shared_ptr<const ZipCatalog> catalog, int directory, const QString &sort, bool foldersFirst) {
    if (!m_archive)
        setPath(QString());
    if (m_archive != catalog) {
        m_archiveRootRows.clear();
        m_archiveRootSort.clear();
    }
    m_archive = std::move(catalog);
    m_archiveDirectory = directory;
    forgetExpanded();
    m_narrow.clear();
    m_listed.clear();
    setSelected({});
    if (m_sort != sort) {
        m_sort = sort;
        emit sortModeChanged();
    }
    if (m_foldersFirst != foldersFirst) {
        m_foldersFirst = foldersFirst;
        emit foldersFirstChanged();
    }
    emit pathChanged();
    emit narrowChanged();
    reloadArchive();
}

QVector<FolderModel::Entry> FolderModel::archiveEntries(int directory) const {
    QVector<Entry> rows;
    const auto &nodes = m_archive->nodes();
    if (directory < 0 || directory >= nodes.size())
        return rows;
    const auto &children = nodes.at(directory).children;
    rows.reserve(children.size());
    for (int index : children) {
        const auto &node = nodes.at(index);
        if (!m_showHidden && node.name.startsWith('.'))
            continue;
        Entry entry;
        entry.name = archiveLabel(node.name);
        entry.archiveId = archiveId(*m_archive, index);
        entry.isDir = node.directory;
        entry.kind = node.directory ? QStringLiteral("folder") : (node.link ? QStringLiteral("link") : QStringLiteral("other"));
        entry.size = node.size && *node.size <= quint64(std::numeric_limits<qint64>::max()) ? qint64(*node.size) : -1;
        entry.modified = node.modified.value_or(QDateTime{});
        if (node.directory)
            entry.itemCount = node.children.size();
        rows.push_back(std::move(entry));
    }
    sortEntries(rows, m_sort, QLocale(), m_foldersFirst);
    return rows;
}

void FolderModel::reloadArchive() {
    for (auto it = m_open.begin(); it != m_open.end(); ++it)
        it.value() = archiveEntries(archiveIndex(*m_archive, it.key()));
    // Keep the root's projection while moving among its children, avoiding
    // another allocation and sort when returning to a large ZIP root
    if (m_archiveRootSort != m_sort || m_archiveRootHidden != m_showHidden
        || m_archiveRootFoldersFirst != m_foldersFirst) {
        m_archiveRootRows.clear();
        m_archiveRootSort.clear();
    }
    if (m_archiveDirectory == 0 && m_archiveRootSort.isEmpty()) {
        m_archiveRootRows = archiveEntries(0);
        m_archiveRootSort = m_sort;
        m_archiveRootHidden = m_showHidden;
        m_archiveRootFoldersFirst = m_foldersFirst;
    }
    const auto rows = m_archiveDirectory == 0 ? m_archiveRootRows : archiveEntries(m_archiveDirectory);
    setEntries(m_open.isEmpty() ? rows : flatten(rows, m_open));
    pruneSelection();
    emit loaded();
}
