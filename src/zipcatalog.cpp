#include "zipcatalog.h"

#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QIODevice>
#include <QTimeZone>
#include <QTemporaryDir>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <cstdio>
#include <cerrno>
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/xattr.h>
#include <array>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <zip.h>
#include <zlib.h>

namespace {
constexpr qint64 MaxArchiveBytes = 2LL * 1024 * 1024 * 1024;
constexpr zip_int64_t MaxRecords = 65536;
constexpr qsizetype MaxPathBytes = 4096;
constexpr qsizetype MaxSegmentBytes = 255;
constexpr int MaxDepth = 128;
constexpr quint64 MaxCatalogBytes = 32ULL * 1024 * 1024;
constexpr qint64 MaxElapsedMs = 5000;
constexpr qint64 PreviewBlockBytes = 64 * 1024;

ZipCatalog::Fingerprint statFingerprint(const struct stat &s)
{
    return {quint64(s.st_dev), quint64(s.st_ino), qint64(s.st_size),
            qint64(s.st_mtim.tv_sec), qint64(s.st_mtim.tv_nsec),
            qint64(s.st_ctim.tv_sec), qint64(s.st_ctim.tv_nsec)};
}

struct Descriptor {
    int fd = -1;
    ~Descriptor() { if (fd >= 0) ::close(fd); }
};
struct Archive {
    zip_t *value = nullptr;
    ~Archive() { if (value) zip_discard(value); }
};

bool namedFingerprint(const QString &path, ZipCatalog::Fingerprint *result)
{
    struct stat s {};
    const QByteArray encoded = QFile::encodeName(path);
    if (::lstat(encoded.constData(), &s) != 0 || !S_ISREG(s.st_mode)) return false;
    *result = statFingerprint(s);
    return true;
}

bool matchesPreviewSource(int descriptor, const QByteArray &path, const ZipCatalog::Fingerprint &expected)
{
    struct stat opened {}, named {};
    return ::fstat(descriptor, &opened) == 0 && statFingerprint(opened) == expected
        && ::lstat(path.constData(), &named) == 0 && S_ISREG(named.st_mode) && statFingerprint(named) == expected;
}

class DeflatePreviewReader {
    struct Decoder {
        z_stream state {};
        ~Decoder() { if (state.state) inflateEnd(&state); }
    };
    struct Checkpoint {
        std::unique_ptr<Decoder> decoder;
        qint64 compressedOffset;
        uLong crc;
    };

public:
    DeflatePreviewReader(zip_file_t *input, const zip_stat_t &info,
                         std::shared_ptr<std::atomic<quint64>> active)
        : m_input(input), m_size(info.size), m_compressedSize(info.comp_size), m_zipCrc(info.crc),
          m_active(std::move(active)), m_interval(qMax<qint64>(1024 * 1024, (m_size + MaxCheckpoints - 1) / MaxCheckpoints))
    {
        m_failed = !restore(0, nullptr);
    }

    bool seek(qint64 target)
    {
        if (m_failed || !*m_active)
            return false;
        const QDeadlineTimer deadline(MaxElapsedMs);
        auto candidate = m_checkpoints.upper_bound(target);
        if (candidate != m_checkpoints.begin())
            --candidate;
        const bool found = candidate != m_checkpoints.end() && candidate->first <= target;
        if (m_position > target || (found && candidate->first > m_position)) {
            if (!restore(found ? candidate->first : 0, found ? &candidate->second : nullptr))
                return fail();
        }
        std::array<Bytef, PreviewBlockBytes> discard;
        while (m_position < target) {
            const auto amount = qMin<qint64>(discard.size(), target - m_position);
            if (read(discard.data(), amount, deadline) <= 0)
                return fail();
        }
        return true;
    }

    qint64 read(char *destination, qint64 bytes)
    {
        return read(reinterpret_cast<Bytef *>(destination), bytes, QDeadlineTimer(MaxElapsedMs));
    }

private:
    static constexpr qint64 MaxCheckpoints = 32;

    bool fail()
    {
        m_failed = true;
        return false;
    }

    bool restore(qint64 offset, const Checkpoint *point)
    {
        auto decoder = std::make_unique<Decoder>();
        const int copied = point ? inflateCopy(&decoder->state, &point->decoder->state)
                                 : inflateInit2(&decoder->state, -MAX_WBITS);
        const qint64 compressedOffset = point ? point->compressedOffset : 0;
        if (copied != Z_OK || zip_fseek(m_input, compressedOffset, SEEK_SET) != 0)
            return false;
        m_decoder = std::move(decoder);
        m_position = offset;
        m_rawRead = compressedOffset;
        m_crc = point ? point->crc : crc32(0, Z_NULL, 0);
        m_finished = false;
        return true;
    }

    void checkpoint()
    {
        if (m_checkpoints.size() >= MaxCheckpoints || m_checkpoints.count(m_position))
            return;
        auto copy = std::make_unique<Decoder>();
        const z_stream &live = m_decoder->state;
        if (inflateCopy(&copy->state, &m_decoder->state) != Z_OK)
            return;
        const qint64 consumed = m_rawRead - live.avail_in;
        // The decoder owns the DEFLATE bit history. Reload unread input on restore
        copy->state.next_in = nullptr;
        copy->state.avail_in = 0;
        copy->state.next_out = nullptr;
        copy->state.avail_out = 0;
        m_checkpoints.emplace(m_position, Checkpoint{std::move(copy), consumed, m_crc});
    }

    bool pump(Bytef *destination, uInt capacity, const QDeadlineTimer &deadline, uInt &produced)
    {
        auto &state = m_decoder->state;
        state.next_out = destination;
        state.avail_out = capacity;
        while (*m_active && !deadline.hasExpired()) {
            if (state.avail_in == 0 && m_rawRead < m_compressedSize) {
                const auto amount = qMin<qint64>(m_buffer.size(), m_compressedSize - m_rawRead);
                const auto received = zip_fread(m_input, m_buffer.data(), amount);
                if (received <= 0 || received > amount)
                    return false;
                m_rawRead += received;
                state.next_in = m_buffer.data();
                state.avail_in = uInt(received);
            }
            const auto available = state.avail_in;
            const int result = inflate(&state, Z_NO_FLUSH);
            produced = capacity - state.avail_out;
            if (result == Z_STREAM_END) {
                m_finished = true;
                return true;
            }
            if (result != Z_OK)
                return false;
            if (produced)
                return true;
            if (state.avail_in == available)
                return false;
        }
        return false;
    }

    bool finish(const QDeadlineTimer &deadline)
    {
        if (!m_finished) {
            Bytef extra;
            uInt produced = 0;
            if (!pump(&extra, 1, deadline, produced) || produced || !m_finished)
                return false;
        }
        return m_crc == m_zipCrc && m_rawRead - m_decoder->state.avail_in == m_compressedSize;
    }

    qint64 read(Bytef *destination, qint64 bytes, const QDeadlineTimer &deadline)
    {
        if (m_failed || !*m_active)
            return -1;
        if (m_position == m_size || bytes == 0)
            return 0;
        const auto limit = qMin(qMin(bytes, PreviewBlockBytes),
                                qMin(m_size - m_position, m_interval - m_position % m_interval));
        uInt produced = 0;
        if (!pump(destination, uInt(limit), deadline, produced) || !produced) {
            fail();
            return -1;
        }
        m_position += produced;
        m_crc = crc32(m_crc, destination, produced);
        if (m_position == m_size ? !finish(deadline) : m_finished) {
            fail();
            return -1;
        }
        if (m_position < m_size && m_position % m_interval == 0)
            checkpoint();
        return produced;
    }

    zip_file_t *m_input;
    const qint64 m_size;
    const qint64 m_compressedSize;
    const zip_uint32_t m_zipCrc;
    const std::shared_ptr<std::atomic<quint64>> m_active;
    const qint64 m_interval;
    std::unique_ptr<Decoder> m_decoder;
    std::map<qint64, Checkpoint> m_checkpoints;
    std::array<Bytef, PreviewBlockBytes> m_buffer;
    qint64 m_position = 0;
    qint64 m_rawRead = 0;
    uLong m_crc = 0;
    bool m_finished = false;
    bool m_failed = false;
};

class ZipVideoStream final : public QIODevice {
public:
    ZipVideoStream(int originalFd, zip_t *archive, zip_file_t *member, const zip_stat_t &info,
                   QByteArray path, ZipCatalog::Fingerprint fingerprint,
                   const std::shared_ptr<std::atomic<quint64>> &active)
        : m_original{originalFd}, m_archive{archive}, m_member(member, zip_fclose), m_size(info.size),
          m_path(std::move(path)), m_fingerprint(fingerprint)
    {
        if (info.comp_method == ZIP_CM_DEFLATE)
            m_deflate = std::make_unique<DeflatePreviewReader>(member, info, active);
        QIODevice::open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }

    qint64 size() const override { return m_size; }

    bool seek(qint64 offset) override
    {
        if (offset < 0 || offset > m_size || !unchanged())
            return false;
        const bool moved = m_deflate ? m_deflate->seek(offset)
                                     : (offset == pos() || zip_fseek(m_member.get(), offset, SEEK_SET) == 0);
        return moved && unchanged() && QIODevice::seek(offset);
    }

protected:
    qint64 readData(char *destination, qint64 bytes) override
    {
        if (!unchanged())
            return -1;
        const auto count = m_deflate ? m_deflate->read(destination, bytes)
                                     : zip_fread(m_member.get(), destination, qMin(bytes, PreviewBlockBytes));
        return unchanged() ? count : -1;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    bool unchanged() const { return matchesPreviewSource(m_original.fd, m_path, m_fingerprint); }

    Descriptor m_original;
    Archive m_archive;
    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> m_member;
    const qint64 m_size;
    const QByteArray m_path;
    const ZipCatalog::Fingerprint m_fingerprint;
    std::unique_ptr<DeflatePreviewReader> m_deflate;
};
}

bool ZipCatalog::Fingerprint::operator==(const Fingerprint &other) const
{
    return device == other.device && inode == other.inode && size == other.size &&
           modifiedSeconds == other.modifiedSeconds && modifiedNanoseconds == other.modifiedNanoseconds &&
           changedSeconds == other.changedSeconds && changedNanoseconds == other.changedNanoseconds;
}

QString ZipCatalog::Fingerprint::token() const
{
    return QStringLiteral("%1:%2:%3:%4:%5:%6:%7").arg(device).arg(inode).arg(size)
        .arg(modifiedSeconds).arg(modifiedNanoseconds).arg(changedSeconds).arg(changedNanoseconds);
}

bool ZipCatalog::matchesCurrentFile() const
{
    Fingerprint current;
    return namedFingerprint(m_outerPath, &current) && current == m_fingerprint;
}

ZipCatalog::MemberRead ZipCatalog::readPreviewMember(const QString &outerPath, const QString &fingerprint,
                                                     quint64 ordinal, const QString &logicalName, quint64 maxBytes,
                                                     QIODevice &destination, const std::shared_ptr<std::atomic<quint64>> &active,
                                                     std::shared_ptr<QIODevice> *videoStream)
{
    if (!*active || std::strcmp(zip_libzip_version(), "1.12.1") != 0 || ordinal >= quint64(MaxRecords))
        return MemberRead::Invalid;
    const QByteArray encoded = QFile::encodeName(outerPath);
    if (encoded.contains('\0') || logicalName.isEmpty() || logicalName.endsWith(QLatin1Char('/')))
        return MemberRead::Invalid;
    Descriptor original{::open(encoded.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat opened {};
    if (original.fd < 0 || ::fstat(original.fd, &opened) != 0 || !S_ISREG(opened.st_mode)
        || opened.st_size < 22 || opened.st_size > MaxArchiveBytes)
        return MemberRead::Invalid;
    const Fingerprint initial = statFingerprint(opened);
    if (initial.token() != fingerprint)
        return MemberRead::Invalid;
    Descriptor reader{::fcntl(original.fd, F_DUPFD_CLOEXEC, 0)};
    if (reader.fd < 0)
        return MemberRead::Invalid;
    QElapsedTimer timer;
    timer.start();
    // The catalog already validated this exact version with ZIP_CHECKCONS
    Archive archive{zip_fdopen(reader.fd, 0, nullptr)};
    if (!archive.value)
        return MemberRead::Invalid;
    reader.fd = -1;
    const char *name = zip_get_name(archive.value, ordinal, ZIP_FL_UNCHANGED | ZIP_FL_ENC_STRICT);
    zip_stat_t info;
    zip_stat_init(&info);
    zip_uint8_t system = 0;
    zip_uint32_t attributes = 0;
    if (!*active || !name || QByteArray(name) != logicalName.toUtf8()
        || zip_stat_index(archive.value, ordinal, ZIP_FL_UNCHANGED, &info) != 0
        || !(info.valid & ZIP_STAT_SIZE)
        || ((info.valid & ZIP_STAT_ENCRYPTION_METHOD) && info.encryption_method != ZIP_EM_NONE)
        || zip_file_get_external_attributes(archive.value, ordinal, ZIP_FL_UNCHANGED, &system, &attributes) != 0)
        return MemberRead::Invalid;
    const mode_t type = system == ZIP_OPSYS_UNIX ? mode_t(attributes >> 16) & S_IFMT : 0;
    if ((type != 0 && type != S_IFREG) || (system == ZIP_OPSYS_DOS && (attributes & 0x10)))
        return MemberRead::Invalid;
    constexpr zip_uint64_t streamFields = ZIP_STAT_COMP_METHOD | ZIP_STAT_COMP_SIZE | ZIP_STAT_ENCRYPTION_METHOD | ZIP_STAT_CRC;
    const bool stream = videoStream && (info.valid & streamFields) == streamFields
        && info.encryption_method == ZIP_EM_NONE && info.comp_size <= quint64(opened.st_size)
        && ((info.comp_method == ZIP_CM_STORE && info.comp_size == info.size)
            || (info.comp_method == ZIP_CM_DEFLATE && info.size <= quint64(MaxArchiveBytes)));
    if (!stream && info.size > maxBytes)
        return MemberRead::TooLarge;

    const zip_flags_t flags = stream && info.comp_method == ZIP_CM_DEFLATE
        ? ZIP_FL_UNCHANGED | ZIP_FL_COMPRESSED : ZIP_FL_UNCHANGED;
    zip_file_t *member = zip_fopen_index(archive.value, ordinal, flags);
    if (!member)
        return MemberRead::Invalid;
    if (stream) {
        if (!*active || timer.elapsed() > MaxElapsedMs || zip_file_is_seekable(member) != 1
            || !matchesPreviewSource(original.fd, encoded, initial)) {
            zip_fclose(member);
            return MemberRead::Invalid;
        }
        *videoStream = std::make_shared<ZipVideoStream>(std::exchange(original.fd, -1),
            std::exchange(archive.value, nullptr), member, info, encoded, initial, active);
        return MemberRead::Ready;
    }
    char buffer[64 * 1024];
    quint64 remaining = info.size;
    bool valid = false;
    while (*active && timer.elapsed() <= MaxElapsedMs) {
        const auto bytes = zip_fread(member, buffer, qMin<quint64>(sizeof(buffer), remaining + 1));
        if (bytes <= 0) {
            valid = bytes == 0 && remaining == 0;
            break;
        }
        if (quint64(bytes) > remaining || destination.write(buffer, bytes) != bytes)
            break;
        remaining -= quint64(bytes);
    }
    const int closed = zip_fclose(member);
    if (!*active || !valid || closed != 0 || timer.elapsed() > MaxElapsedMs
        || !matchesPreviewSource(original.fd, encoded, initial))
        return MemberRead::Invalid;
    return MemberRead::Ready;
}

bool ZipCatalog::copyMembers(const CopySelection &selection, const std::atomic_bool &cancelled,
                             std::atomic<qint64> &progress, const CopyConsumer &consume)
{
    if (cancelled || selection.entries.isEmpty() || std::strcmp(zip_libzip_version(), "1.12.1") != 0)
        return false;
    const QByteArray path = QFile::encodeName(selection.archivePath);
    if (path.contains('\0'))
        return false;
    const auto unchanged = [&](int fd) { return matchesPreviewSource(fd, path, selection.fingerprint); };
    Descriptor original{::open(path.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (original.fd < 0 || !unchanged(original.fd))
        return false;
    Descriptor reader{::fcntl(original.fd, F_DUPFD_CLOEXEC, 0)};
    if (reader.fd < 0)
        return false;
    // The catalog already validated this exact ZIP with ZIP_CHECKCONS
    Archive archive{zip_fdopen(reader.fd, 0, nullptr)};
    if (!archive.value)
        return false;
    reader.fd = -1;

    for (const CopyEntry &entry : selection.entries) {
        if (cancelled || !unchanged(original.fd) || entry.ordinal >= quint64(MaxRecords)
            || entry.path.isEmpty() || entry.path.endsWith(QLatin1Char('/')))
            return false;
        zip_stat_t info;
        zip_stat_init(&info);
        const char *name = zip_get_name(archive.value, entry.ordinal, ZIP_FL_UNCHANGED | ZIP_FL_ENC_STRICT);
        zip_uint8_t system = 0;
        zip_uint32_t attributes = 0;
        constexpr zip_uint64_t fields = ZIP_STAT_SIZE | ZIP_STAT_CRC | ZIP_STAT_ENCRYPTION_METHOD;
        if (!name || QByteArray(name) != entry.path.toUtf8()
            || zip_stat_index(archive.value, entry.ordinal, ZIP_FL_UNCHANGED, &info) != 0
            || (info.valid & fields) != fields || info.size != entry.size || info.encryption_method != ZIP_EM_NONE
            || zip_file_get_external_attributes(archive.value, entry.ordinal, ZIP_FL_UNCHANGED, &system, &attributes) != 0)
            return false;
        const mode_t type = system == ZIP_OPSYS_UNIX ? mode_t(attributes >> 16) & S_IFMT : 0;
        if ((type != 0 && type != S_IFREG) || (system == ZIP_OPSYS_DOS && (attributes & 0x10)))
            return false;

        if (!consume(entry, [&](QIODevice &destination) {
            zip_file_t *member = zip_fopen_index(archive.value, entry.ordinal, ZIP_FL_UNCHANGED);
            if (!member)
                return false;
            std::array<unsigned char, 64 * 1024> buffer;
            quint64 remaining = info.size;
            auto crc = crc32(0, nullptr, 0);
            bool complete = false;
            while (!cancelled) {
                const auto size = zip_fread(member, buffer.data(), remaining ? qMin<quint64>(buffer.size(), remaining) : 1);
                if (size <= 0) {
                    complete = size == 0 && remaining == 0 && crc == info.crc;
                    break;
                }
                if (quint64(size) > remaining || destination.write(reinterpret_cast<const char *>(buffer.data()), size) != size)
                    break;
                crc = crc32(crc, buffer.data(), uInt(size));
                remaining -= quint64(size);
                progress.fetch_add(size, std::memory_order_relaxed);
            }
            const int closed = zip_fclose(member);
            return !cancelled && complete && closed == 0 && unchanged(original.fd);
        }))
            return false;
    }
    return true;
}

namespace {
bool copyArchiveMetadata(int original, int staged, const struct stat &info)
{
    struct stat output {};
    if (::fstat(staged, &output) != 0
        || (info.st_gid != output.st_gid && ::fchown(staged, -1, info.st_gid) != 0)
        || ::fchmod(staged, info.st_mode & 0777) != 0)
        return false;
    const auto bytes = ::flistxattr(original, nullptr, 0);
    if (bytes < 0)
        return errno == ENOTSUP;
    QByteArray names(bytes, '\0');
    if (::flistxattr(original, names.data(), names.size()) != bytes)
        return false;
    const auto attributes = names.split('\0');
    const auto stagedBytes = ::flistxattr(staged, nullptr, 0);
    if (stagedBytes < 0)
        return false;
    QByteArray stagedNames(stagedBytes, '\0');
    if (::flistxattr(staged, stagedNames.data(), stagedNames.size()) != stagedBytes)
        return false;
    for (const auto &name : stagedNames.split('\0'))
        if (!name.isEmpty() && !attributes.contains(name) && ::fremovexattr(staged, name.constData()) != 0)
            return false;
    for (const auto &name : attributes) {
        if (name.isEmpty())
            continue;
        const auto size = ::fgetxattr(original, name.constData(), nullptr, 0);
        if (size < 0 || size > 65536)
            return false;
        QByteArray value(size, '\0');
        if (::fgetxattr(original, name.constData(), value.data(), value.size()) != size
            || ::fsetxattr(staged, name.constData(), value.constData(), value.size(), 0) != 0)
            return false;
    }
    return true;
}

struct ImportProgress {
    std::atomic<qint64> &processed;
    qint64 size;
    qint64 position = 0;
    qint64 furthest = 0;
};

zip_int64_t countImport(zip_source_t *source, void *state, void *buffer,
                        zip_uint64_t length, zip_source_cmd_t command)
{
    auto *progress = static_cast<ImportProgress *>(state);
    if (command == ZIP_SOURCE_FREE) {
        delete progress;
        return 0;
    }
    const auto result = zip_source_pass_to_lower_layer(source, buffer, length, command);
    if (result < 0)
        return result;
    if (command == ZIP_SOURCE_OPEN) {
        progress->position = 0;
    } else if (command == ZIP_SOURCE_SEEK) {
        const auto offset = zip_source_tell(source);
        if (offset >= 0)
            progress->position = offset;
    } else if (command == ZIP_SOURCE_READ) {
        progress->position += result;
        const qint64 end = qMin(progress->size, progress->position);
        // Libzip may reopen an input, so count each byte only once
        if (end > progress->furthest) {
            progress->processed.fetch_add(end - progress->furthest, std::memory_order_relaxed);
            progress->furthest = end;
        }
    }
    return result;
}

bool stageZip(int fd, const QString &path, const std::atomic_bool &cancelled)
{
    QFile staged(path);
    if (!staged.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return false;
    if (::ioctl(staged.handle(), FICLONE, fd) == 0)
        return !cancelled;
    if (!staged.resize(0))
        return false;
    std::array<char, 64 * 1024> buffer;
    while (!cancelled) {
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count == 0)
            return staged.flush();
        if (count < 0 || staged.write(buffer.data(), count) != count)
            return false;
    }
    return false;
}
}

ZipCatalog::EditResult ZipCatalog::edit(const Edit &change, std::atomic_bool &cancelled,
                                        std::atomic<qint64> &processed, std::atomic<qint64> &total) const
{
    using Error = EditError;
    const auto fail = [&](Error error = Error::Invalid) {
        return EditResult{nullptr, cancelled ? Error::Cancelled : error};
    };
    if (cancelled || (change.imports.isEmpty() && change.removals.isEmpty())
        || std::strcmp(zip_libzip_version(), "1.12.1") != 0)
        return fail();
    if (change.imports.size() > MaxImports)
        return fail(Error::Limit);

    const QFileInfo target(m_outerPath);
    const QByteArray named = QFile::encodeName(m_outerPath);
    Descriptor parent{::open(QFile::encodeName(target.absolutePath()).constData(), O_RDONLY | O_CLOEXEC | O_DIRECTORY)};
    if (parent.fd < 0)
        return fail();
    const QByteArray basename = QFile::encodeName(target.fileName());
    Descriptor original{::openat(parent.fd, basename.constData(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat opened {};
    if (original.fd < 0 || ::fstat(original.fd, &opened) != 0 || !S_ISREG(opened.st_mode)
        || opened.st_uid != ::geteuid() || opened.st_nlink != 1 || (opened.st_mode & 07000)
        || ::flock(original.fd, LOCK_EX | LOCK_NB) != 0)
        return fail();
    if (!matchesPreviewSource(original.fd, named, m_fingerprint))
        return fail(Error::Changed);

    QTemporaryDir temporary(QStringLiteral("/proc/self/fd/%1/.folio-zip-edit-XXXXXX").arg(parent.fd));
    if (!temporary.isValid())
        return fail();
    const QString staged = temporary.filePath(QStringLiteral("archive.zip"));
    const QByteArray encodedStage = QFile::encodeName(staged);
    if (!stageZip(original.fd, staged, cancelled))
        return fail();
    if (!matchesPreviewSource(original.fd, named, m_fingerprint))
        return fail(Error::Changed);

    Archive archive{zip_open(encodedStage.constData(), ZIP_CHECKCONS, nullptr)};
    if (!archive.value
        || zip_set_archive_flag(archive.value, ZIP_AFL_CREATE_OR_KEEP_FILE_FOR_EMPTY_ARCHIVE, 1) != 0
        || zip_register_cancel_callback_with_state(archive.value, [](zip_t *, void *state) {
            return static_cast<std::atomic_bool *>(state)->load(std::memory_order_relaxed) ? 1 : 0;
        }, nullptr, &cancelled) != 0)
        return fail();

    QSet<QString> occupied;
    if (!change.imports.isEmpty())
        for (const Node &node : m_nodes)
            if (node.parent >= 0 && m_nodes.at(node.parent).path == change.directory)
                occupied.insert(node.name);

    QVector<QPair<QByteArray, Fingerprint>> inputFiles;
    qint64 inputBytes = 0;
    for (const QString &path : change.imports) {
        if (cancelled)
            return fail();
        const QByteArray encoded = QFile::encodeName(path);
        if (!QDir::isAbsolutePath(path) || encoded.contains('\0'))
            return fail();
        Descriptor input{::open(encoded.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        struct stat info {};
        if (input.fd < 0 || ::fstat(input.fd, &info) != 0 || !S_ISREG(info.st_mode)
            || (info.st_dev == opened.st_dev && info.st_ino == opened.st_ino))
            return fail();
        if (info.st_size < 0 || info.st_size > MaxArchiveBytes - inputBytes)
            return fail(Error::Limit);
        inputBytes += info.st_size;
        const QString filename = QFileInfo(path).fileName();
        if (filename.isEmpty() || filename.toUtf8().size() > MaxSegmentBytes || QFile::encodeName(QFile::decodeName(encoded)) != encoded)
            return fail();
        if (occupied.contains(filename))
            return fail(Error::Conflict);
        occupied.insert(filename);
        const QByteArray member = (change.directory.isEmpty() ? filename
            : change.directory + QLatin1Char('/') + filename).toUtf8();
        if (member.size() > MaxPathBytes)
            return fail(Error::Limit);

        FILE *stream = ::fdopen(input.fd, "rb");
        if (!stream)
            return fail();
        input.fd = -1;
        zip_source_t *source = zip_source_filep(archive.value, stream, 0, info.st_size);
        if (!source) {
            ::fclose(stream);
            return fail();
        }
        auto progress = std::make_unique<ImportProgress>(ImportProgress{processed, info.st_size});
        auto *tracked = zip_source_layered(archive.value, source, countImport, progress.get());
        if (!tracked) {
            zip_source_free(source);
            return fail();
        }
        progress.release();
        const auto index = zip_file_add(archive.value, member.constData(), tracked, ZIP_FL_ENC_UTF_8);
        if (index < 0) {
            zip_source_free(tracked);
            return fail();
        }
        const auto attributes = zip_uint32_t(S_IFREG | (info.st_mode & 0777)) << 16;
        if (zip_file_set_external_attributes(archive.value, index, 0, ZIP_OPSYS_UNIX, attributes) != 0)
            return fail();
        inputFiles.append({encoded, statFingerprint(info)});
    }

    QSet<int> removed;
    QVector<int> pending = change.removals;
    while (!pending.isEmpty()) {
        const int index = pending.takeLast();
        if (cancelled || index <= 0 || index >= m_nodes.size())
            return fail();
        if (removed.contains(index))
            continue;
        removed.insert(index);
        const Node &node = m_nodes.at(index);
        pending.append(node.children);
        if (node.ordinal && zip_delete(archive.value, *node.ordinal) != 0)
            return fail();
    }
    total.store(inputBytes, std::memory_order_relaxed);
    if (cancelled || zip_close(archive.value) != 0)
        return fail();
    archive.value = nullptr;

    const auto checked = loadChecked(staged, &cancelled);
    if (!checked.catalog)
        return fail(Error::Limit);
    for (const auto &[path, expected] : std::as_const(inputFiles)) {
        struct stat current {};
        if (::lstat(path.constData(), &current) != 0 || !S_ISREG(current.st_mode)
            || !(statFingerprint(current) == expected))
            return fail(Error::Changed);
    }
    Descriptor output{::open(encodedStage.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
    if (output.fd < 0 || !copyArchiveMetadata(original.fd, output.fd, opened) || ::fsync(output.fd) != 0)
        return fail();
    auto updated = std::make_shared<ZipCatalog>(*checked.catalog);
    updated->m_outerPath = m_outerPath;
    struct stat pinned {};
    if (cancelled || ::fstatat(parent.fd, basename.constData(), &pinned, AT_SYMLINK_NOFOLLOW) != 0
        || !(statFingerprint(pinned) == m_fingerprint) || !matchesPreviewSource(original.fd, named, m_fingerprint))
        return fail(Error::Changed);
    if (cancelled || ::renameat(AT_FDCWD, encodedStage.constData(), parent.fd, basename.constData()) != 0)
        return fail();
    // A rename changes ctime, so publish the fingerprint of the committed inode
    struct stat published {};
    if (::fstat(output.fd, &published) == 0)
        updated->m_fingerprint = statFingerprint(published);
    (void)::fsync(parent.fd);
    return {std::move(updated), Error::None};
}

ZipCatalog::LoadResult ZipCatalog::load(const QString &outerPath, const std::shared_ptr<std::atomic_bool> &cancel)
{
    return loadChecked(outerPath, cancel.get());
}

ZipCatalog::LoadResult ZipCatalog::loadChecked(const QString &outerPath, const std::atomic_bool *cancel)
{
    auto fail = [](const QString &message) { return LoadResult{nullptr, message, false}; };
    auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    if (cancelled()) return {nullptr, {}, true};
    if (std::strcmp(zip_libzip_version(), "1.12.1") != 0)
        return fail(QStringLiteral("Unsupported libzip runtime version"));
    QElapsedTimer timer;
    timer.start();
    const QByteArray encoded = QFile::encodeName(outerPath);
    if (encoded.contains('\0')) return fail(QStringLiteral("Invalid archive path"));
    Descriptor original{::open(encoded.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat before {};
    if (original.fd < 0 || ::fstat(original.fd, &before) != 0 || !S_ISREG(before.st_mode) ||
        before.st_size < 22 || before.st_size > MaxArchiveBytes)
        return fail(QStringLiteral("Archive is unavailable or exceeds the size limit"));
    Fingerprint named;
    const Fingerprint initial = statFingerprint(before);
    if (!namedFingerprint(outerPath, &named) || !(named == initial))
        return fail(QStringLiteral("Archive changed while opening"));
    Descriptor reader{::fcntl(original.fd, F_DUPFD_CLOEXEC, 0)};
    if (reader.fd < 0) return fail(QStringLiteral("Cannot open archive"));
    int error = 0;
    Archive archive{zip_fdopen(reader.fd, ZIP_CHECKCONS, &error)};
    if (!archive.value) {
        if (error == ZIP_ER_EXISTS)
            return fail(QStringLiteral("Duplicate ZIP member path"));
        return fail(QStringLiteral("Invalid or unsupported ZIP archive"));
    }
    reader.fd = -1;
    if (cancelled()) return {nullptr, {}, true};
    if (timer.elapsed() > MaxElapsedMs) return fail(QStringLiteral("Archive scan exceeded the time limit"));
    const zip_int64_t count = zip_get_num_entries(archive.value, ZIP_FL_UNCHANGED);
    if (count < 0 || count > MaxRecords) return fail(QStringLiteral("Archive exceeds the entry limit"));

    auto catalog = std::shared_ptr<ZipCatalog>(new ZipCatalog);
    catalog->m_outerPath = outerPath;
    catalog->m_fingerprint = initial;
    catalog->m_generation = QUuid::createUuid();
    catalog->m_nodes.reserve(count + 1);
    Node root;
    root.directory = true;
    root.inferred = true;
    catalog->m_nodes.append(root);
    QHash<QString, int> paths;
    paths.reserve(count);
    quint64 accounted = sizeof(Node) + 256;
    for (zip_uint64_t ordinal = 0; ordinal < zip_uint64_t(count); ++ordinal) {
        if (cancelled()) return {nullptr, {}, true};
        if (timer.elapsed() > MaxElapsedMs) return fail(QStringLiteral("Archive scan exceeded the time limit"));
        const char *raw = zip_get_name(archive.value, ordinal, ZIP_FL_UNCHANGED | ZIP_FL_ENC_STRICT);
        if (!raw) return fail(QStringLiteral("Invalid ZIP member name"));
        const QByteArray bytes(raw);
        if (bytes.isEmpty() || bytes.size() > MaxPathBytes || bytes.startsWith('/'))
            return fail(QStringLiteral("Invalid ZIP member path"));
        const QString full = QString::fromUtf8(bytes);
        if (full.toUtf8() != bytes)
            return fail(QStringLiteral("Invalid ZIP member name"));
        const bool trailingSlash = full.endsWith(QLatin1Char('/'));
        const QString logical = trailingSlash ? full.left(full.size() - 1) : full;
        const QStringList segments = logical.split(QLatin1Char('/'));
        if (segments.size() > MaxDepth || logical.isEmpty()) return fail(QStringLiteral("Invalid ZIP member path"));
        for (int i = 0; i < segments.size(); ++i) {
            const QString &segment = segments.at(i);
            if (segment.isEmpty() || segment == QLatin1String(".") || segment == QLatin1String("..") ||
                segment.toUtf8().size() > MaxSegmentBytes ||
                (i == 0 && segment.size() >= 2 && ((segment.at(0) >= QLatin1Char('A') && segment.at(0) <= QLatin1Char('Z')) ||
                            (segment.at(0) >= QLatin1Char('a') && segment.at(0) <= QLatin1Char('z'))) &&
                 segment.at(1) == QLatin1Char(':')))
                return fail(QStringLiteral("Invalid ZIP member path"));
        }
        zip_stat_t info;
        zip_stat_init(&info);
        if (zip_stat_index(archive.value, ordinal, ZIP_FL_UNCHANGED, &info) != 0)
            return fail(QStringLiteral("Cannot read ZIP member metadata"));
        if (((info.valid & ZIP_STAT_ENCRYPTION_METHOD) && info.encryption_method != ZIP_EM_NONE) ||
            ((info.valid & ZIP_STAT_COMP_METHOD) && !zip_compression_method_supported(info.comp_method, 0)))
            return fail(QStringLiteral("Encrypted or unsupported ZIP member"));
        zip_uint8_t system = 0;
        zip_uint32_t attributes = 0;
        if (zip_file_get_external_attributes(archive.value, ordinal, ZIP_FL_UNCHANGED, &system, &attributes) != 0)
            return fail(QStringLiteral("Cannot read ZIP member attributes"));
        const mode_t mode = system == ZIP_OPSYS_UNIX ? mode_t(attributes >> 16) : 0;
        const mode_t type = mode & S_IFMT;
        const bool link = type == S_IFLNK;
        const bool attrDirectory = type == S_IFDIR || (system == ZIP_OPSYS_DOS && (attributes & 0x10));
        if ((trailingSlash && type != 0 && type != S_IFDIR) || (!trailingSlash && attrDirectory) ||
            (type != 0 && type != S_IFDIR && type != S_IFREG && type != S_IFLNK))
            return fail(QStringLiteral("Incompatible ZIP member type"));
        int parent = 0;
        QString prefix;
        for (int i = 0; i < segments.size(); ++i) {
            if (!prefix.isEmpty()) prefix += QLatin1Char('/');
            prefix += segments.at(i);
            const bool last = i == segments.size() - 1;
            const bool directory = !last || trailingSlash;
            auto found = paths.constFind(prefix);
            int index;
            if (found == paths.cend()) {
                accounted += sizeof(Node) + 256 + quint64(prefix.size() + segments.at(i).size()) * 4;
                if (accounted > MaxCatalogBytes) return fail(QStringLiteral("Archive catalog exceeds the memory limit"));
                Node node;
                node.name = segments.at(i);
                node.path = prefix;
                node.parent = parent;
                node.directory = directory;
                node.inferred = !last;
                index = catalog->m_nodes.size();
                catalog->m_nodes.append(std::move(node));
                catalog->m_nodes[parent].children.append(index);
                paths.insert(prefix, index);
            } else {
                index = found.value();
                Node &node = catalog->m_nodes[index];
                // A separator at the end only marks a directory. Use the same index
                // for exact explicit-path duplicates and file/directory conflicts
                if (last && !node.inferred && node.directory == directory)
                    return fail(QStringLiteral("Duplicate ZIP member path"));
                if (!node.directory || !directory)
                    return fail(QStringLiteral("Incompatible ZIP member topology"));
            }
            if (last) {
                Node &node = catalog->m_nodes[index];
                node.inferred = false;
                node.link = link;
                node.ordinal = ordinal;
                if (info.valid & ZIP_STAT_SIZE) node.size = info.size;
                if (info.valid & ZIP_STAT_MTIME) node.modified = QDateTime::fromSecsSinceEpoch(info.mtime, QTimeZone::UTC);
            }
            parent = index;
        }
    }
    struct stat after {};
    if (::fstat(original.fd, &after) != 0 || !(statFingerprint(after) == initial) ||
        !namedFingerprint(outerPath, &named) || !(named == initial))
        return fail(QStringLiteral("Archive changed while scanning"));
    if (cancelled()) return {nullptr, {}, true};
    if (timer.elapsed() > MaxElapsedMs) return fail(QStringLiteral("Archive scan exceeded the time limit"));
    return {std::move(catalog), {}, false};
}
