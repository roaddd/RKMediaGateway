/**
 * @file recordStorage.c
 * @brief 管理录像卷、临时文件恢复、文件发布及循环回收。
 * @details 由录像线程独占操作。目录描述符用于限制录像文件的访问范围。
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "recordStorage.h"
#include "recordLog.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mntent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/** @brief 清理目录或临时文件的描述符，保留触发清理的 errno。 */
static void close_for_cleanup(int fd, const char *name)
{
    int error = errno;
    if (close(fd) != 0)
        RECORD_LOG_ERRNO("close descriptor during cleanup", name);
    errno = error;
}

/** @brief 检查路径是否是当前进程挂载命名空间里的实际挂载点。 */
static int mounted(const char *path)
{
    /* 只有配置了专用挂载点才要求它出现在当前进程的挂载表里。 */
    if (!path || !*path)
        return 1;
    FILE *mounts = setmntent("/proc/self/mounts", "r");
    if (!mounts)
    {
        RECORD_LOG_ERRNO("open mount table", "/proc/self/mounts");
        return 0;
    }
    char buffer[4096];
    struct mntent entry;
    int found = 0;
    while (getmntent_r(mounts, &entry, buffer, sizeof(buffer)))
    {
        if (strcmp(path, entry.mnt_dir) == 0)
        {
            found = 1;
            break;
        }
    }
    if (ferror(mounts))
        RECORD_LOG_ERRNO("read mount table", "/proc/self/mounts");
    endmntent(mounts);
    return found;
}

/** @brief 相对已打开的父目录访问子目录，避免跟随符号链接。 */
static int open_directory(int parent, const char *name, int create)
{
    /* 新建目录后同步父目录，保留掉电恢复时查找子目录所需的目录项。 */
    if (create && mkdirat(parent, name, 0750) == 0)
    {
        if (fsync(parent) != 0)
        {
            RECORD_LOG_ERRNO("sync parent after mkdirat", name);
            return -1;
        }
    }
    else if (create && errno != EEXIST)
    {
        RECORD_LOG_ERRNO("mkdirat", name);
        return -1;
    }
    int fd = openat(parent, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        RECORD_LOG_ERRNO("open subdirectory", name);
    return fd;
}

/**
 * @brief 先验证挂载点，再逐级打开录像目录并取得单写者锁。
 * @param storage 已校验路径关系的存储配置。
 * @return 成功时返回持锁的目录描述符，失败时返回 -1。
 */
static int open_root(const RecordStorage *storage)
{
    const char *mount = storage->mount_point;
    int require_mount = mount && *mount;
    const char *base = require_mount ? mount : "/";
    size_t base_length = require_mount ? strlen(mount) : 1;
    if (require_mount && (strncmp(storage->directory, mount, base_length) ||
                          storage->directory[base_length] != '/'))
    {
        LOG_ERROR("record: directory %s is outside mount point %s", storage->directory, mount);
        errno = EINVAL;
        return -1;
    }
    const char *relative = storage->directory + base_length;
    if (!mounted(mount))
    {
        errno = ENODEV;
        RECORD_LOG_ERRNO("find recording mount point", mount);
        return -1;
    }
    int fd = open(base, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
    {
        RECORD_LOG_ERRNO("open recording base directory", base);
        return -1;
    }
    /* 打开基目录后再检查一次，缩小挂载点在检查与打开之间消失的窗口。 */
    if (require_mount && !mounted(mount))
    {
        close_for_cleanup(fd, base);
        errno = ENODEV;
        RECORD_LOG_ERRNO("recheck recording mount point", mount);
        return -1;
    }
    char *path = strdup(relative);
    if (!path)
    {
        RECORD_LOG_ERRNO("copy recording directory path", storage->directory);
        close_for_cleanup(fd, base);
        return -1;
    }
    /* 逐级以父目录 fd 打开子目录，并拒绝路径回退和符号链接。 */
    char *state;
    for (char *part = strtok_r(path, "/", &state); part && fd >= 0; part = strtok_r(NULL, "/", &state))
    {
        int next = -1;
        if (strcmp(part, ".") && strcmp(part, ".."))
            next = open_directory(fd, part, 1);
        else
        {
            errno = EINVAL;
            RECORD_LOG_ERRNO("validate recording directory component", part);
        }
        close_for_cleanup(fd, storage->directory);
        fd = next;
    }
    free(path);
    /* 恢复、发布和循环删除共享同一把目录锁，只允许一个写者。 */
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0)
    {
        RECORD_LOG_ERRNO("lock recording directory", storage->directory);
        close_for_cleanup(fd, storage->directory);
        return -1;
    }
    return fd;
}

/** @brief 验证文件名固定长度的数字字段。 */
static int digits(const char *s, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (!isdigit((unsigned char)s[i]))
            return 0;
    }
    return 1;
}

/** @brief 识别写线程管理的文件，返回 1 为 MP4，2 为临时文件。 */
static int kind(const char *day, const char *name)
{
    size_t len = strlen(name);
    if (len < 25 || len >= 256 || strncmp(day, name, 8) || name[8] != '_' ||
        !digits(name + 9, 6) || name[15] != '_' || name[len - 9] != '_' ||
        !digits(name + len - 8, 4))
        return 0;
    for (size_t i = 16; i < len - 9; ++i)
    {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return 0;
    }
    if (!strcmp(name + len - 4, ".mp4"))
        return 1;
    return !strcmp(name + len - 4, ".tmp") ? 2 : 0;
}

/** @brief 从 MP4 box 中读取大端 32 位字段。 */
static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/**
 * @brief 验证当前封装器写出的 fragment 结构及样本负载范围。
 * @details 按 fmp4Muxer.c 写出的 box 固定顺序解析。moof 头占 8B，
 * mfhd 占 16B，因此首个 traf 位于 moof +24。traf 头、tfhd 和 tfdt
 * 分别占 8B、16B 和 20B。以下左侧数字是相对于 traf 起点的字节偏移。
 *
 * @verbatim
 *      0               1               2               3
 *      0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  44 |                           trun Size                           |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  48 |                          Type = trun                          |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  52 |  Version = 0  |               Flags = 0x000701                |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  56 |                         Sample Count                          |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  60 |                          Data Offset                          |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  64 |                     First Sample Duration                     |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  68 |                       First Sample Size                       |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 *  72 |                      First Sample Flags                       |
 *     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * @endverbatim
 *
 * 每个样本占 12B。第 i 个 Sample Size 位于 traf +68 +12*i。
 * 累加 Sample Size 后，下一轨应从该位置开始，最后一轨应正好结束于 mdat 末尾。
 * @param moof 完整的 moof box，包含头部。
 * @param size moof 的字节数。
 * @param mdat 相邻 mdat 的字节数，包含头部。
 * @return 1 表示结构及负载连续性校验通过，0 表示校验失败。
 */
static int valid_fragment(const uint8_t *moof, uint32_t size, uint32_t mdat)
{
    /* trun 的数据偏移相对 moof 起点，首轨应紧接 8 字节 mdat 头。 */
    uint64_t end = size + 8U;
    unsigned tracks = 0;
    if (size < 24 || read32(moof + 8) != 16 || memcmp(moof + 12, "mfhd", 4))
        return 0;
    size_t pos = 24;
    while (pos + 64 <= size)
    {
        const uint8_t *traf = moof + pos;
        uint32_t length = read32(traf);
        if (length < 64 || length > size - pos || memcmp(traf + 4, "traf", 4) ||
            read32(traf + 8) != 16 || memcmp(traf + 12, "tfhd", 4) ||
            read32(traf + 24) != 20 || memcmp(traf + 28, "tfdt", 4) ||
            read32(traf + 44) != length - 44 || memcmp(traf + 48, "trun", 4) ||
            read32(traf + 52) != 0x701 || read32(traf + 60) != end)
            return 0;
        /* 每项依次为时长、大小和标记，共 12 字节。累加大小定位下一轨。 */
        uint32_t count = read32(traf + 56);
        if (!count || count != (length - 64) / 12 || (length - 64) % 12)
            return 0;
        for (uint32_t i = 0; i < count; ++i)
            end += read32(traf + 68 + 12 * i);
        ++tracks;
        pos += length;
    }
    return tracks && pos == size && end == (uint64_t)size + mdat;
}

/**
 * @brief 将已同步的临时文件发布为 MP4，并同步目录项。
 * @param fd 文件所在日期目录的描述符。
 * @param temporary 临时文件名。
 * @return 0 表示已发布并同步目录，-1 表示检查、重命名或目录同步失败。
 */
static int publish_file(int fd, const char *temporary)
{
    char final[256];
    size_t len = strlen(temporary);
    if (len >= sizeof(final) || len < 4)
    {
        LOG_ERROR("record: invalid temporary recording name '%s' (bytes=%zu)", temporary, len);
        errno = len < 4 ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    memcpy(final, temporary, len - 4);
    strcpy(final + len - 4, ".mp4");
    struct stat existing;
    if (fstatat(fd, final, &existing, AT_SYMLINK_NOFOLLOW) == 0)
    {
        errno = EEXIST;
        RECORD_LOG_ERRNO("publish recording", final);
        return -1;
    }
    /* 同目录重命名后同步目录项，其他读者只从 .mp4 入口发现已发布文件。 */
    if (errno != ENOENT)
    {
        RECORD_LOG_ERRNO("check recording destination", final);
        return -1;
    }
    if (renameat(fd, temporary, fd, final) != 0)
    {
        RECORD_LOG_ERRNO("rename temporary recording", temporary);
        return -1;
    }
    if (fsync(fd) != 0)
    {
        RECORD_LOG_ERRNO("sync directory after publishing recording", final);
        return -1;
    }
    return 0;
}

/**
 * @brief 用 pread 检查指定偏移处的 box 是否完整落在文件范围内。
 * @param fd 源文件描述符。
 * @param offset box 起始偏移，单位字节。
 * @param limit 文件末尾偏移，单位字节。
 * @param type 期望的四字节 box 类型。
 * @param[out] size 读出的 box 长度，包含头部。
 * @return 1 表示类型和长度有效，0 表示缺失、截断或不匹配，-1 表示读取失败。
 */
static int read_header(int fd, const char *name, off_t offset, off_t limit, const char *type, uint32_t *size)
{
    uint8_t header[8];
    if (offset > limit - 8)
        return 0;
    ssize_t n = pread(fd, header, sizeof(header), offset);
    if (n != sizeof(header))
    {
        int error = n < 0 ? errno : EIO;
        LOG_ERROR("record: read %.4s header from %s at offset %jd failed "
                  "(read=%zd, expected=%zu, errno=%d, %s)",
                  type, name, (intmax_t)offset, n, sizeof(header), error, strerror(error));
        errno = error;
        return -1;
    }
    *size = read32(header);
    if (memcmp(header + 4, type, 4) || *size < sizeof(header))
    {
        LOG_ERROR("record: invalid MP4 box in %s (offset=%jd, expected=%.4s, actual=%.4s, bytes=%" PRIu32 ")",
                  name, (intmax_t)offset, type, (const char *)header + 4, *size);
        return 0;
    }
    return *size <= (uint64_t)(limit - offset);
}

/**
 * @brief 校验临时文件，截到最后一个完整 fragment 后发布录像。
 * @param directory 临时文件所在目录的描述符。
 * @param name 临时文件名。
 * @param file_size 扫描时取得的文件字节数。
 * @return 1 表示已恢复，0 表示没有完整片段且已清理，-1 表示恢复或清理失败。
 */
static int recover_file(int directory, const char *name, off_t file_size)
{
    int fd = openat(directory, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
    {
        RECORD_LOG_ERRNO("open temporary recording for recovery", name);
        return -1;
    }
    uint32_t size = 0;
    off_t pos = 0;
    off_t good = 0; /* 最近一个通过结构验证的 mdat 结束位置。 */
    int status = read_header(fd, name, 0, file_size, "ftyp", &size);
    if (status > 0)
    {
        pos = size;
        status = read_header(fd, name, pos, file_size, "moov", &size);
    }
    if (status > 0)
    {
        pos += size;
        uint8_t moof[32768];
        uint32_t mdat;
        /* 只接受从初始化段起连续完整的 moof/mdat，首个坏片段终止扫描。 */
        while ((status = read_header(fd, name, pos, file_size, "moof", &size)) > 0)
        {
            if (size > sizeof(moof))
            {
                LOG_ERROR("record: moof exceeds recovery buffer in %s (offset=%jd, bytes=%u, limit=%zu)",
                          name, (intmax_t)pos, size, sizeof(moof));
                break;
            }
            ssize_t n = pread(fd, moof, size, pos);
            if (n != size)
            {
                if (n >= 0)
                    errno = EIO;
                RECORD_LOG_ERRNO("read moof for recovery", name);
                status = -1;
                break;
            }
            status = read_header(fd, name, pos + size, file_size, "mdat", &mdat);
            if (status <= 0)
                break;
            if (!valid_fragment(moof, size, mdat))
            {
                LOG_ERROR("record: invalid fragment metadata in %s (offset=%jd, moof=%u bytes, mdat=%u bytes)",
                          name, (intmax_t)pos, size, mdat);
                break;
            }
            pos += (off_t)size + mdat;
            good = pos;
        }
    }
    /* I/O 错误时保留原文件，下次存储恢复后还可重试。 */
    if (status < 0)
    {
        close_for_cleanup(fd, name);
        return -1;
    }
    /* 只有初始化段或不完整首片的文件无法作为录像发布。 */
    if (!good)
    {
        close_for_cleanup(fd, name);
        if (unlinkat(directory, name, 0) != 0)
        {
            RECORD_LOG_ERRNO("remove recording without a complete fragment", name);
            return -1;
        }
        LOG_WARN("record: discarded temporary recording without a complete fragment: %s", name);
        return 0;
    }
    int result = ftruncate(fd, good);
    if (result)
        RECORD_LOG_ERRNO("truncate recording to last complete fragment", name);
    else if ((result = fdatasync(fd)) != 0)
        RECORD_LOG_ERRNO("sync recovered recording", name);
    int error = result ? errno : 0;
    if (close(fd) != 0)
    {
        RECORD_LOG_ERRNO("close recovered recording", name);
        if (!error)
            error = errno;
    }
    if (error)
    {
        errno = error;
        return -1;
    }
    if (publish_file(directory, name) != 0)
        return -1;
    if (good < file_size)
        LOG_WARN("record: recovered %s at offset %jd, dropped %jd trailing bytes",
                 name, (intmax_t)good, (intmax_t)(file_size - good));
    return 1;
}

typedef struct {
    char day[9];           /* 录像日期目录，空串表示没有回收候选。 */
    char name[256];        /* 候选文件在日期目录中的名称。 */
    uint64_t bytes;       /* 候选文件的计账字节数。 */
    struct timespec time;  /* 用于比较文件新旧的修改时间。 */
} OldestFile;

/** @brief 区分目录扫描结束与 readdir 失败。 */
static struct dirent *read_entry(DIR *dir, const char *name)
{
    errno = 0;
    struct dirent *entry = readdir(dir);
    if (!entry && errno)
        RECORD_LOG_ERRNO("read recording directory", name);
    return entry;
}

/**
 * @brief 扫描自有录像及临时文件，刷新目录的计账用量。
 * @param storage 已打开目录的存储实例。
 * @param recover 非零时尝试恢复或清理临时文件。
 * @param[in,out] oldest 可选的最旧录像候选，传入空候选或 NULL。
 * @return 0 表示完成，-1 表示根目录打开失败或目录流读取、关闭失败。
 */
static int scan(RecordStorage *storage, int recover, OldestFile *oldest)
{
    int dup_fd = open_directory(storage->root_fd, ".", 0);
    if (dup_fd < 0)
        return -1;
    DIR *root = fdopendir(dup_fd);
    if (!root)
    {
        RECORD_LOG_ERRNO("start recording directory scan", storage->directory);
        close_for_cleanup(dup_fd, storage->directory);
        return -1;
    }
    uint64_t total = 0;
    int error = 0;
    /* 只处理日期目录下命名符合规则的普通文件，避免回收用户文件。 */
    for (struct dirent *day; (day = read_entry(root, storage->directory));)
    {
        if (strlen(day->d_name) != 8 || !digits(day->d_name, 8))
            continue;
        int fd = open_directory(storage->root_fd, day->d_name, 0);
        if (fd < 0)
            continue;
        DIR *files = fdopendir(fd);
        if (!files)
        {
            RECORD_LOG_ERRNO("start date directory scan", day->d_name);
            close_for_cleanup(fd, day->d_name);
            continue;
        }
        for (struct dirent *file; (file = read_entry(files, day->d_name));)
        {
            int type = kind(day->d_name, file->d_name);
            struct stat st;
            if (!type)
                continue;
            if (fstatat(fd, file->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            {
                RECORD_LOG_ERRNO("stat recording during scan", file->d_name);
                continue;
            }
            if (!S_ISREG(st.st_mode))
                continue;
            if (type == 2 && recover)
            {
                int result = recover_file(fd, file->d_name, st.st_size);
                if (result >= 0)
                {
                    storage->recovered += result;
                    continue;
                }
            }
            /* 临时文件也占空间，但循环删除只选择已经发布的 MP4。 */
            total += (uint64_t)st.st_size;
            if (oldest && type == 1 &&
                (!oldest->day[0] || st.st_mtim.tv_sec < oldest->time.tv_sec ||
                 (st.st_mtim.tv_sec == oldest->time.tv_sec &&
                  (st.st_mtim.tv_nsec < oldest->time.tv_nsec ||
                   (st.st_mtim.tv_nsec == oldest->time.tv_nsec &&
                    strcmp(file->d_name, oldest->name) < 0)))))
            {
                memcpy(oldest->day, day->d_name, 9);
                strcpy(oldest->name, file->d_name);
                oldest->time = st.st_mtim;
                oldest->bytes = (uint64_t)st.st_size;
            }
        }
        if (!error)
            error = errno; /* read_entry 以 errno=0 表示正常读到末尾。 */
        if (closedir(files) != 0)
        {
            RECORD_LOG_ERRNO("close date directory scan", day->d_name);
            if (!error)
                error = errno;
        }
    }
    if (!error)
        error = errno;
    if (closedir(root) != 0)
    {
        RECORD_LOG_ERRNO("close recording directory scan", storage->directory);
        if (!error)
            error = errno;
    }
    if (error)
    {
        errno = error;
        return -1;
    }
    storage->bytes = total;
    return 0;
}

int record_storage_start(RecordStorage *storage)
{
    if (!storage || !storage->directory || storage->directory[0] != '/')
    {
        LOG_ERROR("record: cannot open storage without an absolute recording directory");
        errno = EINVAL;
        return -1;
    }
    storage->root_fd = open_root(storage);
    if (storage->root_fd < 0)
        return -1;
    /* 恢复会截断、改名或删除文件，第二遍用恢复后的目录重新计账。 */
    if (scan(storage, 1, NULL) != 0 || scan(storage, 0, NULL) != 0)
    {
        int error = errno;
        record_storage_stop(storage);
        errno = error;
        return -1;
    }
    return 0;
}

void record_storage_stop(RecordStorage *storage)
{
    if (!storage)
    {
        LOG_ERROR("record: cannot stop storage without a storage instance");
        return;
    }
    if (storage->root_fd >= 0 && close(storage->root_fd) != 0)
        RECORD_LOG_ERRNO("close recording root directory", storage->directory);
    storage->root_fd = -1;
}

int record_storage_reserve(RecordStorage *storage, uint64_t next)
{
    if (!storage || !storage->directory)
    {
        LOG_ERROR("record: cannot reserve %" PRIu64 " bytes without a recording directory", next);
        errno = EINVAL;
        return -1;
    }
    if (!mounted(storage->mount_point) || storage->root_fd < 0)
    {
        errno = ENODEV;
        RECORD_LOG_ERRNO("check recording volume before write", storage->directory);
        return -1;
    }
    if (storage->mount_point && storage->mount_point[0])
    {
        struct stat opened, current;
        /* 热插拔后旧目录 fd 可能仍然有效，写之前确认路径还指向同一目录。 */
        if (fstat(storage->root_fd, &opened) != 0)
        {
            RECORD_LOG_ERRNO("stat open recording directory", storage->directory);
            return -1;
        }
        if (stat(storage->directory, &current) != 0)
        {
            RECORD_LOG_ERRNO("stat current recording directory", storage->directory);
            return -1;
        }
        if (opened.st_dev != current.st_dev || opened.st_ino != current.st_ino)
        {
            errno = ENODEV;
            RECORD_LOG_ERRNO("verify recording directory identity", storage->directory);
            return -1;
        }
    }
    /* 单次提交超过整个配额时，回收旧文件也无法满足申请。 */
    if (storage->quota && next > storage->quota)
    {
        LOG_ERROR("record: write of %" PRIu64 " bytes exceeds quota of %" PRIu64 " bytes for %s",
                  next, storage->quota, storage->directory);
        errno = ENOSPC;
        return -1;
    }
    for (;;)
    {
        struct statvfs space;
        if (fstatvfs(storage->root_fd, &space) != 0)
        {
            RECORD_LOG_ERRNO("query recording volume space", storage->directory);
            return -1;
        }
        uint64_t available = (uint64_t)space.f_bavail * space.f_frsize;
        /* 同时满足录像目录配额和介质可用空间预留才允许写入。 */
        if ((!storage->quota || storage->bytes <= storage->quota - next) &&
            available >= storage->reserve + next)
            return 0;
        /* 空间不足时刷新目录用量并找出最旧的已发布文件。 */
        OldestFile oldest = {0};
        if (scan(storage, 0, &oldest) != 0)
            return -1;
        if ((!storage->quota || storage->bytes <= storage->quota - next) &&
            available >= storage->reserve + next)
            return 0;
        if (!oldest.day[0])
        {
            LOG_ERROR("record: no recording can be recycled in %s "
                      "(next=%" PRIu64 ", stored=%" PRIu64 ", quota=%" PRIu64
                      ", available=%" PRIu64 ", reserve=%" PRIu64 " bytes)",
                      storage->directory, next, storage->bytes, storage->quota, available, storage->reserve);
            errno = ENOSPC;
            return -1;
        }
        int fd = open_directory(storage->root_fd, oldest.day, 0);
        if (fd < 0)
            return -1;
        int result = unlinkat(fd, oldest.name, 0);
        if (result)
            RECORD_LOG_ERRNO("delete oldest recording", oldest.name);
        else if ((result = fsync(fd)) != 0)
            RECORD_LOG_ERRNO("sync directory after deleting oldest recording", oldest.day);
        int error = errno;
        if (close(fd) != 0)
            RECORD_LOG_ERRNO("close recycling directory", oldest.day);
        if (result)
        {
            errno = error;
            return -1;
        }
        /* 删除并同步目录后更新计账，下一轮重新读取文件系统可用空间。 */
        storage->bytes -= oldest.bytes;
        ++storage->deleted;
    }
}

FILE *record_storage_open(RecordStorage *storage, const char *stream)
{
    if (!storage || !storage->directory || !stream || !*stream)
    {
        LOG_ERROR("record: cannot open a segment without a recording directory and stream name");
        errno = EINVAL;
        return NULL;
    }
    time_t now = time(NULL);
    struct tm local;
    char day[9], stamp[16];
    if (now == (time_t)-1 || !localtime_r(&now, &local))
    {
        RECORD_LOG_ERRNO("read local time for recording name", storage->directory);
        return NULL;
    }
    if (!strftime(day, sizeof(day), "%Y%m%d", &local) ||
        !strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &local))
    {
        errno = EOVERFLOW;
        RECORD_LOG_ERRNO("format recording timestamp", storage->directory);
        return NULL;
    }
    int fd = open_directory(storage->root_fd, day, 1);
    if (fd < 0)
        return NULL;
    /* 同秒切片或回拨时间时，编号避开已发布文件和断点遗留的临时文件。 */
    int i;
    for (i = 1; i <= 9999; ++i)
    {
        struct stat st;
        int len = snprintf(storage->current, sizeof(storage->current), "%s_%s_%04d.mp4", stamp, stream, i);
        if (len < 0 || len >= (int)sizeof(storage->current))
        {
            errno = ENAMETOOLONG;
            RECORD_LOG_ERRNO("format recording name", stream);
            break;
        }
        if (fstatat(fd, storage->current, &st, AT_SYMLINK_NOFOLLOW) == 0)
            continue;
        if (errno != ENOENT)
        {
            RECORD_LOG_ERRNO("check recording filename", storage->current);
            break;
        }
        memcpy(storage->current + len - 4, ".tmp", 4);
        int out = openat(fd, storage->current, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0640);
        if (out < 0)
        {
            if (errno == EEXIST)
                continue;
            RECORD_LOG_ERRNO("create temporary recording", storage->current);
            break;
        }
        FILE *file = fdopen(out, "wb");
        if (file)
        {
            storage->day_fd = fd;
            return file;
        }
        int error = errno;
        RECORD_LOG_ERRNO("open temporary recording stream", storage->current);
        if (close(out) != 0)
            RECORD_LOG_ERRNO("close unused recording descriptor", storage->current);
        if (unlinkat(fd, storage->current, 0) != 0)
            RECORD_LOG_ERRNO("remove unused temporary recording", storage->current);
        errno = error;
        break;
    }
    if (i > 9999)
    {
        errno = EEXIST;
        RECORD_LOG_ERRNO("allocate unique recording filename", stamp);
    }
    int error = errno;
    if (close(fd) != 0)
        RECORD_LOG_ERRNO("close unused recording date directory", day);
    errno = error;
    return NULL;
}

int record_storage_close(RecordStorage *storage, FILE *file, int publish)
{
    if (!storage || !file)
    {
        LOG_ERROR("record: cannot close a segment without a storage instance and file");
        errno = EINVAL;
        return -1;
    }

    int result = 0;
    int error = 0;
    /* 发布顺序是刷新缓冲、同步文件、关闭，再重命名并同步目录。 */
    if (publish && fflush(file) != 0)
    {
        error = errno;
        RECORD_LOG_ERRNO("flush recording before publishing", storage->current);
        result = -1;
    }
    else if (publish && fdatasync(fileno(file)) != 0)
    {
        error = errno;
        RECORD_LOG_ERRNO("sync recording before publishing", storage->current);
        result = -1;
    }
    if (fclose(file) != 0)
    {
        if (!error)
            error = errno;
        RECORD_LOG_ERRNO("close recording file", storage->current);
        result = -1;
    }
    if (publish && !result)
    {
        result = publish_file(storage->day_fd, storage->current);
        if (result != 0)
            error = errno;
    }
    if (close(storage->day_fd) != 0)
    {
        RECORD_LOG_ERRNO("close recording date directory", storage->current);
        if (!result)
        {
            error = errno;
            result = -1;
        }
    }
    storage->day_fd = -1;
    storage->current[0] = '\0';
    if (result != 0)
        errno = error;
    return result;
}
