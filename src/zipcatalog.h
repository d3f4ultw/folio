#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QUuid>
#include <QVector>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class QIODevice;

class ZipCatalog {
public:
    struct Fingerprint {
        quint64 device = 0;
        quint64 inode = 0;
        qint64 size = 0;
        qint64 modifiedSeconds = 0;
        qint64 modifiedNanoseconds = 0;
        qint64 changedSeconds = 0;
        qint64 changedNanoseconds = 0;
        bool operator==(const Fingerprint &other) const;
        QString token() const;
    };
    struct Node {
        QString name;
        QString path;
        int parent = -1;
        QVector<int> children;
        bool directory = false;
        bool inferred = false;
        bool link = false;
        std::optional<quint64> ordinal;
        std::optional<quint64> size;
        std::optional<QDateTime> modified;
    };
    struct LoadResult {
        std::shared_ptr<const ZipCatalog> catalog;
        QString error;
        bool cancelled = false;
    };

    struct CopyEntry {
        QString path;
        quint64 ordinal;
        quint64 size;
    };
    struct CopySelection {
        QString archivePath;
        Fingerprint fingerprint;
        QVector<CopyEntry> entries;
        qint64 totalBytes = 0;
    };
    using CopyWriter = std::function<bool(QIODevice &)>;
    // The consumer must call the writer synchronously before publishing a member
    using CopyConsumer = std::function<bool(const CopyEntry &, const CopyWriter &)>;
    static bool copyMembers(const CopySelection &selection, const std::atomic_bool &cancelled,
                            std::atomic<qint64> &progress, const CopyConsumer &consume);

    struct Edit {
        QStringList imports;
        QString directory;
        QVector<int> removals;
    };
    enum class EditError { None, Invalid, Conflict, Changed, Limit, Cancelled };
    struct EditResult {
        std::shared_ptr<const ZipCatalog> catalog;
        EditError error = EditError::Invalid;
    };
    static constexpr qsizetype MaxImports = 128;
    EditResult edit(const Edit &change, std::atomic_bool &cancelled,
                    std::atomic<qint64> &processed, std::atomic<qint64> &total) const;

    static LoadResult load(const QString &outerPath, const std::shared_ptr<std::atomic_bool> &cancel);
    enum class MemberRead { Ready, Invalid, TooLarge };
    // Eligible video streams bypass the staging destination and its byte limit
    static MemberRead readPreviewMember(const QString &outerPath, const QString &fingerprint,
                                        quint64 ordinal, const QString &logicalName, quint64 maxBytes,
                                        QIODevice &destination, const std::shared_ptr<std::atomic<quint64>> &active,
                                        std::shared_ptr<QIODevice> *videoStream = nullptr);
    bool matchesCurrentFile() const;
    const QString &outerPath() const { return m_outerPath; }
    const Fingerprint &fingerprint() const { return m_fingerprint; }
    const QUuid &generation() const { return m_generation; }
    const QVector<Node> &nodes() const { return m_nodes; }

private:
    static LoadResult loadChecked(const QString &outerPath, const std::atomic_bool *cancel);
    QString m_outerPath;
    Fingerprint m_fingerprint;
    QUuid m_generation;
    QVector<Node> m_nodes;
};
