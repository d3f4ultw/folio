#include "previewer.h"
#include "zipcatalog.h"

#include <QCoreApplication>
#include <QFile>
#include <QFutureWatcher>
#include <QImageReader>
#include <QMimeDatabase>
#include <QUrl>
#include <QtConcurrent>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

struct ZipPreviewFile {
    int fd = ::memfd_create("folio-zip-preview", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ~ZipPreviewFile() { if (fd >= 0) ::close(fd); }
    QString path() const { return QStringLiteral("/proc/self/fd/%1").arg(fd); }
};

namespace {
constexpr quint64 MiB = 1024 * 1024;
enum class PreviewKind { Text, Image, Video };

struct PreviewResult {
    QString viewer;
    QString text;
    QString mime;
    QString error;
    qint64 bytes = 0;
    std::shared_ptr<ZipPreviewFile> file;
    std::shared_ptr<QIODevice> stream;
};

PreviewResult previewError(const QString &message)
{
    PreviewResult result;
    result.error = message;
    return result;
}

PreviewResult readPreview(const QString &path, const QString &fingerprint, quint64 ordinal,
                          const QString &member, PreviewKind kind,
                          const std::shared_ptr<std::atomic<quint64>> &active)
{
    const quint64 maxBytes = kind == PreviewKind::Text ? MiB : kind == PreviewKind::Image ? 16 * MiB : 64 * MiB;
    auto file = std::make_shared<ZipPreviewFile>();
    QFile contents;
    const auto invalid = [] { return previewError(Previewer::tr("Couldn't read this ZIP entry.")); };
    if (file->fd < 0 || !contents.open(file->fd, QIODevice::ReadWrite))
        return invalid();
    PreviewResult result;
    const auto read = ZipCatalog::readPreviewMember(path, fingerprint, ordinal, member, maxBytes,
        contents, active, kind == PreviewKind::Video ? &result.stream : nullptr);
    if (read == ZipCatalog::MemberRead::TooLarge)
        return previewError(Previewer::tr("This ZIP entry exceeds the %1 MiB preview limit.").arg(maxBytes / MiB));
    if (read != ZipCatalog::MemberRead::Ready)
        return invalid();
    if (!result.stream && (!contents.flush()
        || ::fcntl(file->fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0
        || !contents.seek(0)))
        return invalid();

    result.bytes = result.stream ? result.stream->size() : contents.size();
    if (kind == PreviewKind::Text) {
        if (contents.peek(8192).contains('\0'))
            return invalid();
        result.viewer = "text";
        result.text = Previewer::readText(file->path());
    } else if (kind == PreviewKind::Image) {
        QImageReader image(&contents);
        image.setDecideFormatFromContent(true);
        const QByteArray format = image.format();
        if (format != "png" && format != "jpeg" && format != "gif" && format != "webp"
            && format != "bmp" && format != "tiff")
            return previewError(Previewer::tr("This ZIP image format can't be previewed."));
        const QSize dimensions = image.size();
        // Account for up to eight decoded bytes per pixel before QML opens the image
        if (dimensions.isEmpty() || qint64(dimensions.width()) * dimensions.height() > 8 * qint64(MiB))
            return previewError(Previewer::tr("This ZIP image is too large or unreadable."));
        result.viewer = "image";
        result.mime = QStringLiteral("image/") + QString::fromLatin1(format);
        result.file = std::move(file);
    } else {
        // Keep playlist formats out of the local MP4-only media viewer
        const QByteArray header = result.stream ? result.stream->read(16) : contents.peek(16);
        if (header.size() < 16 || header.mid(4, 4) != "ftyp")
            return previewError(Previewer::tr("This ZIP entry isn't an MP4 video."));
        result.viewer = "video";
        result.mime = "video/mp4";
        if (result.stream) {
            if (!result.stream->seek(0))
                return invalid();
            result.stream->moveToThread(nullptr);
            if (result.stream->thread())
                return invalid();
        } else {
            result.file = std::move(file);
        }
    }
    return result;
}
} // namespace

void Previewer::startArchiveMember(const QString &path, const QString &fingerprint, quint64 ordinal, const QString &member)
{
    m_archiveMember = true;
    FolderModel::Entry entry;
    entry.name = member.section(QLatin1Char('/'), -1);
    const qsizetype dot = entry.name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0)
        entry.extension = entry.name.mid(dot + 1);
    entry.mime = QMimeDatabase().mimeTypeForFile(entry.name, QMimeDatabase::MatchExtension).name();
    entry.kind = FolderModel::kindForMime(entry.mime, entry.extension);
    entry.name = FolderModel::archiveLabel(entry.name);
    m_entries = {entry};
    m_index = 0;
    const auto viewer = viewerFor(entry.mime, false, entry.extension);
    PreviewKind kind;
    if (viewer == "image" || viewer == "animated" || viewer == "thumbnail") {
        kind = PreviewKind::Image;
    } else if (viewer == "text" || viewer == "markdown" || entry.mime.startsWith("text/")) {
        kind = PreviewKind::Text;
    } else if (entry.mime == "video/mp4") {
        kind = PreviewKind::Video;
    } else {
        m_archivePreviewMessage = tr("No preview is available for this type inside a ZIP.");
        emit changed();
        return;
    }
    m_archivePreviewMessage = tr("Reading ZIP preview…");
    emit changed();
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this,
            [active = m_reading] { active->store(0); });
    auto *watcher = new QFutureWatcher<PreviewResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        watcher->deleteLater();
        auto result = watcher->result();
        m_archivePreviewMessage = result.error;
        m_entries[0].size = result.bytes;
        if (!result.mime.isEmpty())
            m_entries[0].mime = result.mime;
        m_viewer = result.viewer;
        m_text = std::move(result.text);
        m_archiveFile = std::move(result.file);
        m_archiveVideo = std::move(result.stream);
        if (m_archiveVideo)
            m_archiveVideo->moveToThread(thread());
        if (m_archiveFile)
            m_archiveUrl = QUrl::fromLocalFile(m_archiveFile->path()).toString();
        emit changed();
    });
    *m_reading = 1;
    watcher->setFuture(QtConcurrent::run([path, fingerprint, ordinal, member, kind, active = m_reading] {
        return readPreview(path, fingerprint, ordinal, member, kind, active);
    }));
}
