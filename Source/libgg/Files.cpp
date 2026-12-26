#include "libgg/Files.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h> // WIN32_LEAN_AND_MEAN and NOMINMAX come from the build
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace gg {

namespace fs = std::filesystem;

std::error_code replaceFile(const fs::path& tmp, const fs::path& target, int attempts)
{
    std::error_code ec;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (attempt > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ec.clear();
        fs::rename(tmp, target, ec);
        if (!ec)
            return ec;
    }
    return ec;
}

bool readFile(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string data;
    char buf[65536];
    while (in.read(buf, sizeof buf) || in.gcount() > 0)
        data.append(buf, static_cast<size_t>(in.gcount()));
    if (in.bad() || !in.eof()) // a directory opens, then fails at the first read
        return false;
    out = std::move(data);
    return true;
}

std::optional<std::string> readFile(const fs::path& path)
{
    std::string out;
    if (!readFile(path, out))
        return std::nullopt;
    return out;
}

namespace {

// Creates a new file (it fails when the name exists), writes all data, flushes it to disk. A private file
// gets its final mode later, so it is never readable by others before that.
std::error_code writeTempFile(const fs::path& tmp, std::string_view text, [[maybe_unused]] bool privateFile)
{
#ifdef _WIN32
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::error_code(static_cast<int>(GetLastError()), std::system_category());
    std::error_code ec;
    size_t done = 0;
    while (!ec && done < text.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(text.size() - done, 1u << 30));
        if (!WriteFile(h, text.data() + done, want, &n, nullptr) || n == 0) {
            const DWORD err = GetLastError(); // 0 after a write of no bytes: still an error, else no progress
            ec = err ? std::error_code(static_cast<int>(err), std::system_category())
                     : std::make_error_code(std::errc::io_error);
        }
        done += n;
    }
    if (!ec && !FlushFileBuffers(h))
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    CloseHandle(h);
    return ec;
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, privateFile ? 0600 : 0666);
    if (fd < 0)
        return std::error_code(errno, std::generic_category());
    std::error_code ec;
    size_t done = 0;
    while (!ec && done < text.size()) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ec = std::error_code(n < 0 ? errno : EIO, std::generic_category());
        else
            done += static_cast<size_t>(n);
    }
    if (!ec && ::fsync(fd) != 0)
        ec = std::error_code(errno, std::generic_category());
    if (::close(fd) != 0 && !ec)
        ec = std::error_code(errno, std::generic_category());
    return ec;
#endif
}

} // namespace

bool makeDirsUnder(const fs::path& gitDir, const fs::path& dir, std::error_code& ec)
{
    if (!fs::is_directory(gitDir)) {
        ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return false;
    }
    fs::create_directories(dir, ec);
    return !ec;
}

std::error_code writeFileAtomic(const fs::path& path, std::string_view text, std::optional<fs::perms> mode, int attempts)
{
    // A unique name: the pid tells two processes apart, the counter two writes of one process.
    static std::atomic<unsigned> counter{0};
#ifdef _WIN32
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    fs::path tmp = path;
    tmp += "." + std::to_string(pid) + "-" + std::to_string(counter.fetch_add(1)) + ".tmp";
    std::error_code noTarget;
    const fs::perms perms = mode ? *mode : fs::status(path, noTarget).permissions();
    const bool setMode = mode || !noTarget;
    // This live process owns the name, so a file with it is a stale leftover of a crashed process with a reused pid.
    std::error_code stale;
    fs::remove(tmp, stale);
    std::error_code ec = writeTempFile(tmp, text, setMode);
    if (!ec && setMode)
        fs::permissions(tmp, perms, ec);
    if (!ec)
        ec = replaceFile(tmp, path, attempts);
    if (ec) {
        std::error_code ignore;
        fs::remove(tmp, ignore);
        return ec;
    }
#ifndef _WIN32
    // Makes the rename durable. A failure here is ignored: the file is already in place.
    const fs::path dir = path.has_parent_path() ? path.parent_path() : fs::path(".");
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)::fsync(dfd);
        ::close(dfd);
    }
#endif
    return ec;
}

void removeTree(const fs::path& path, std::error_code& ec)
{
#ifdef __MINGW32__
    // fs::remove_all of libstdc++ tries a file for ever when it disappears between the listing and the delete
    // (a virus scanner closes the last handle of a deleted file).
    ec.clear();
    std::vector<fs::path> entries{path};
    std::error_code walk;
    if (fs::is_directory(fs::symlink_status(path, walk)))
        for (fs::recursive_directory_iterator it(path, walk), end; !walk && it != end; it.increment(walk))
            entries.push_back(it->path());
    // The entries of a directory come after it, so the reverse order empties it first.
    for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
        std::error_code failed;
        fs::remove(*entry, failed);
        if (failed && !ec)
            ec = failed;
    }
#else
    fs::remove_all(path, ec);
#endif
}

} // namespace gg
