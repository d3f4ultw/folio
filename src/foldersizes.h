#pragma once

#include <QCache>
#include <QDeadlineTimer>
#include <QFileSystemWatcher>
#include <QHash>
#include <QPointer>
#include <QThreadPool>
#include <atomic>
#include <functional>
#include <memory>

namespace FolderSizes {

struct Identity {
    quint64 inode = 0;
    quint64 device = 0;
    quint64 mount = 0;

    bool operator==(const Identity &other) const {
        return inode == other.inode && device == other.device && mount == other.mount;
    }
    bool operator!=(const Identity &other) const { return !(*this == other); }
};

struct Subtotal {
    quint64 inode;
    quint64 device;
    qint64 changedSeconds;
    qint32 changedNanos;
    qint64 bytes;
    QDeadlineTimer freshUntil;
};

struct Request {
    QString anchor;
    QString path;
    Identity anchorIdentity;
    quint64 inode;
    quint64 device;
    qint64 changedSeconds;
    qint32 changedNanos;
    QHash<QByteArray, Subtotal> children = {};
    quint64 mount = 0;
};

enum class State { Pending, Known, Partial, Unavailable };

inline constexpr int resultFreshnessMs = 30'000;

struct Result {
    State state = State::Unavailable;
    qint64 bytes = 0;
    QDeadlineTimer freshUntil{0};
};

Identity identity(int directory);
Identity childIdentity(int directory, const char *name);
Result measure(const Request &request, const std::function<bool()> &stop = {});
bool contains(const QString &root, const QString &path);

// Lives on the model thread. Workers take values and their own cancellation flag
class Jobs final : public QObject {
    Q_OBJECT

public:
    static Jobs &instance();

    using Receiver = std::function<void(Result)>;
    static constexpr int workerLimit = 2;
    static constexpr int admissionLimit = 32;
    static constexpr int cacheLimit = 256;

    bool request(const Request &request, QObject *owner, Receiver receive);
    void release(QObject *owner, const QString &path);
    void invalidate(const QString &path, bool descendants, bool includeSelf = true);

    int activeCount() const { return m_active; }
    int admittedCount() const { return m_waiting.size() + m_active; }
    int cachedCount() const { return m_cache.size(); }
    quint64 startedCount() const { return m_started; }

signals:
    void capacityAvailable();
    void invalidated(const QString &path, bool descendants, bool includeSelf);

private:
    Jobs();
    struct Subscriber {
        QPointer<QObject> owner;
        Receiver receive;
    };
    struct Job {
        Request request;
        QList<Subscriber> subscribers;
        std::atomic<bool> canceled{false};
    };
    void start();
    void watch(const QString &path);

    QThreadPool *m_pool;
    QFileSystemWatcher m_watcher;
    QHash<QString, std::shared_ptr<Job>> m_jobs;
    QList<QString> m_waiting;
    QCache<QString, Result> m_cache{cacheLimit};
    QList<QString> m_watched;
    int m_active = 0;
    quint64 m_started = 0;
};

}
