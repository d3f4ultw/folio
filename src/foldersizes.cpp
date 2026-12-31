#include "foldersizes.h"

#include <QCoreApplication>
#include <QFile>
#include <QFutureWatcher>
#include <QScopeGuard>
#include <QtConcurrent>
#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace FolderSizes {
namespace {

constexpr int watchLimit = 64;
constexpr int depthLimit = 64;
constexpr unsigned identityMask = STATX_INO | STATX_MNT_ID;

Identity idOf(const struct statx &info) {
    if ((info.stx_mask & identityMask) != identityMask)
        return {};
    return {info.stx_ino, quint64(makedev(info.stx_dev_major, info.stx_dev_minor)), info.stx_mnt_id};
}

struct CloseDirectory {
    void operator()(DIR *dir) const { ::closedir(dir); }
};

using Directory = std::unique_ptr<DIR, CloseDirectory>;

Directory stream(int fd) {
    DIR *dir = fd < 0 ? nullptr : ::fdopendir(fd);
    if (fd >= 0 && !dir)
        ::close(fd);
    return Directory(dir);
}

int openRow(const Request &request) {
    // Only the explicitly navigated anchor can follow a link
    int fd = ::open(QFile::encodeName(request.anchor).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (identity(fd) != request.anchorIdentity) {
        ::close(fd);
        return -1;
    }
    const auto parts = request.path.mid(request.anchor == "/" ? 1 : request.anchor.size() + 1).split('/');
    for (const QString &part : parts) {
        if (part.isEmpty() || part == "." || part == "..") {
            ::close(fd);
            return -1;
        }
        const int child = ::openat(fd, QFile::encodeName(part).constData(),
                                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (child < 0)
            return -1;
        fd = child;
        if (identity(fd).mount != request.anchorIdentity.mount) {
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

struct Walk {
    quint64 mount;
    const std::function<bool()> &stop;
    const QHash<QByteArray, Subtotal> &children;
    QList<Identity> ancestry;
    QDeadlineTimer freshUntil{resultFreshnessMs};
    qint64 bytes = 0;
    bool partial = false;
    bool measured = false;
    bool overflow = false;
    bool changed = false;

    bool stopped() const { return overflow || (stop && stop()); }

    void add(quint64 amount) {
        if (amount > quint64(std::numeric_limits<qint64>::max() - bytes)) {
            overflow = true;
            return;
        }
        bytes += qint64(amount);
        measured = true;
    }

    bool reuseChild(const char *name, int fd, const Identity &candidate) {
        if (ancestry.size() != 1 || children.isEmpty())
            return false;
        const auto child = children.constFind(QByteArray(name));
        if (child == children.cend() || child->freshUntil.hasExpired()
            || child->inode != candidate.inode || child->device != candidate.device)
            return false;
        struct statx info{};
        if (::statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_CTIME, &info) != 0
            || !(info.stx_mask & STATX_CTIME)
            || child->changedSeconds != info.stx_ctime.tv_sec || child->changedNanos != qint32(info.stx_ctime.tv_nsec))
            return false;
        add(quint64(child->bytes));
        if (child->freshUntil < freshUntil)
            freshUntil = child->freshUntil;
        return true;
    }

    bool visit(Directory dir, const Identity &current) {
        const int fd = ::dirfd(dir.get());
        struct stat before{};
        if (::fstat(fd, &before) != 0)
            return false;
        ancestry.append(current);
        const auto pop = qScopeGuard([this] { ancestry.removeLast(); });

        bool cleanEnd = false;
        while (!stopped()) {
            errno = 0;
            const dirent *entry = ::readdir(dir.get());
            if (!entry) {
                cleanEnd = errno == 0;
                break;
            }
            const char *name = entry->d_name;
            if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])))
                continue;
            struct statx info{};
            constexpr unsigned mask = identityMask | STATX_TYPE | STATX_SIZE;
            if (::statx(fd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, mask, &info) != 0
                || !(info.stx_mask & STATX_TYPE)) {
                partial = true;
                continue;
            }
            if (!(S_ISREG(info.stx_mode) || S_ISDIR(info.stx_mode)))
                continue;
            const Identity candidate = idOf(info);
            if (!candidate.mount || candidate.mount != mount) {
                partial = true;
                continue;
            }
            if (S_ISREG(info.stx_mode)) {
                if (!(info.stx_mask & STATX_SIZE)) {
                    partial = true;
                    continue;
                }
                add(info.stx_size);
                continue;
            }
            if (ancestry.size() >= depthLimit || ancestry.contains(candidate)) {
                partial = true;
                continue;
            }
            auto child = stream(::openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!child || identity(::dirfd(child.get())) != candidate
                || (!reuseChild(name, ::dirfd(child.get()), candidate) && !visit(std::move(child), candidate)))
                partial = true;
        }

        struct stat after{};
        const bool unchanged = ::fstat(fd, &after) == 0
            && before.st_mtim.tv_sec == after.st_mtim.tv_sec && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec
            && before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
        changed |= !unchanged;
        return cleanEnd;
    }
};

QString cacheKey(const Request &request) {
    const auto &anchor = request.anchorIdentity;
    return request.path + QChar::Null + request.anchor + QChar::Null + QString::number(anchor.mount)
         + '/' + QString::number(anchor.device) + '/' + QString::number(anchor.inode)
         + '/' + QString::number(request.device) + '/' + QString::number(request.inode)
         + '/' + QString::number(request.changedSeconds) + '/' + QString::number(request.changedNanos)
         + '/' + QString::number(request.mount);
}

bool affected(const QString &target, const QString &change, bool descendants, bool includeSelf) {
    return (includeSelf || target != change)
        && (contains(target, change) || (descendants && contains(change, target)));
}

}

Identity identity(int directory) {
    struct statx info{};
    if (::statx(directory, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, identityMask, &info) != 0)
        return {};
    return idOf(info);
}

Identity childIdentity(int directory, const char *name) {
    struct statx info{};
    if (::statx(directory, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_DONT_SYNC, identityMask, &info) != 0)
        return {};
    return idOf(info);
}

bool contains(const QString &root, const QString &path) {
    return !root.isEmpty() && (root == path || path.startsWith(root == "/" ? root : root + '/'));
}

Result measure(const Request &request, const std::function<bool()> &stop) {
    if (!request.anchorIdentity.mount || request.path == request.anchor || !contains(request.anchor, request.path)
        || (stop && stop()))
        return {};
    auto dir = stream(openRow(request));
    if (!dir)
        return {};
    const Identity root = identity(::dirfd(dir.get()));
    if (!root.mount || root.inode != request.inode || root.device != request.device
        || (request.mount && root.mount != request.mount))
        return {};

    Walk walk{root.mount, stop, request.children, {}};
    const bool finished = walk.visit(std::move(dir), root);
    if (!finished || walk.stopped() || walk.changed || (walk.partial && !walk.measured))
        return {};

    // Recheck the committed anchor and row after walking the pinned descriptors
    auto current = stream(openRow(request));
    if (!current || identity(::dirfd(current.get())) != root)
        return {};
    return {walk.partial ? State::Partial : State::Known, walk.bytes, walk.freshUntil};
}

Jobs &Jobs::instance() {
    static auto *jobs = new Jobs;
    return *jobs;
}

Jobs::Jobs()
    : m_pool(new QThreadPool) {
    m_pool->setMaxThreadCount(workerLimit);
    // Like the listing pool, a stalled filesystem call cannot hold window teardown
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
        for (const auto &job : std::as_const(m_jobs))
            job->canceled = true;
        m_waiting.clear();
        m_jobs.clear();
    });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &path) {
        const bool removed = !m_watcher.directories().contains(path);
        if (removed)
            m_watched.removeAll(path);
        invalidate(path, removed);
    });
}

bool Jobs::request(const Request &request, QObject *owner, Receiver receive) {
    const QString key = cacheKey(request);
    if (const Result *cached = m_cache.object(key); cached && !cached->freshUntil.hasExpired()) {
        const Result result = *cached;
        receive(result);
        return true;
    }
    if (const auto job = m_jobs.value(key); job && !job->canceled) {
        job->subscribers.append({owner, std::move(receive)});
        return true;
    }
    if (admittedCount() >= admissionLimit)
        return false;
    auto job = std::make_shared<Job>();
    job->request = request;
    job->subscribers.append({owner, std::move(receive)});
    m_jobs.insert(key, job);
    m_waiting.append(key);
    start();
    return true;
}

void Jobs::release(QObject *owner, const QString &path) {
    bool freed = false;
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
        auto &job = *it.value();
        if (job.request.path == path) {
            job.subscribers.removeIf([owner](const Subscriber &sub) { return sub.owner.isNull() || sub.owner == owner; });
            if (job.subscribers.isEmpty()) {
                job.canceled = true;
                m_waiting.removeAll(it.key());
                it = m_jobs.erase(it);
                freed = true;
                continue;
            }
        }
        ++it;
    }
    if (freed)
        emit capacityAvailable();
}

void Jobs::invalidate(const QString &path, bool descendants, bool includeSelf) {
    if (!path.startsWith('/'))
        return;
    for (const QString &key : m_cache.keys())
        if (affected(key.section(QChar::Null, 0, 0), path, descendants, includeSelf))
            m_cache.remove(key);
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
        auto &job = *it.value();
        if (affected(job.request.path, path, descendants, includeSelf)) {
            job.canceled = true;
            m_waiting.removeAll(it.key());
            it = m_jobs.erase(it);
        } else {
            ++it;
        }
    }
    emit invalidated(path, descendants, includeSelf);
    emit capacityAvailable();
}

void Jobs::watch(const QString &path) {
    if (m_watched.removeOne(path)) {
        m_watched.append(path);
        return;
    }
    if (m_watched.size() == watchLimit)
        m_watcher.removePath(m_watched.takeFirst());
    if (m_watcher.addPath(path))
        m_watched.append(path);
}

void Jobs::start() {
    while (m_active < workerLimit && !m_waiting.isEmpty()) {
        const QString key = m_waiting.takeFirst();
        const auto job = m_jobs.value(key);
        ++m_active;
        ++m_started;
        auto *watcher = new QFutureWatcher<Result>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, job, key] {
            --m_active;
            Result result = watcher->result();
            watcher->deleteLater();
            if (m_jobs.value(key) == job)
                m_jobs.remove(key);
            if (!job->canceled) {
                if (result.state == State::Unavailable)
                    result.freshUntil = QDeadlineTimer(resultFreshnessMs);
                else
                    watch(job->request.path);
                m_cache.insert(key, new Result(result));
                for (const auto &subscriber : std::as_const(job->subscribers))
                    if (subscriber.owner)
                        subscriber.receive(result);
            }
            start();
            emit capacityAvailable();
        });
        watcher->setFuture(QtConcurrent::run(m_pool, [job] {
            return measure(job->request, [job] { return job->canceled.load(std::memory_order_relaxed); });
        }));
    }
}

}
