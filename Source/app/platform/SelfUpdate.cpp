#include "platform/SelfUpdate.hpp"
#include "platform/Fetch.hpp"

#include <libgg/Files.hpp>
#include "libgg/GitRunner.hpp"
#include "util/Sha256.hpp"

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace ggui::update {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kUrlPrefix = "https://github.com/rokups/GoodGit/releases/download/";
constexpr std::string_view kDigestPrefix = "sha256:";

std::string stringField(const nlohmann::json& object, const char* key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

bool isHex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isCommitId(std::string_view text)
{
    return text.size() == 40 && std::all_of(text.begin(), text.end(), isHex);
}

bool isLowerHexDigest(std::string_view text)
{
    return text.size() == 64 &&
           std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

char lower(char c)
{
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

} // namespace

bool parseRelease(std::string_view json, Release& out, std::string& error)
{
    error.clear();
    out = Release{};
    const nlohmann::json root = nlohmann::json::parse(json.begin(), json.end(), nullptr, false);
    if (root.is_discarded()) {
        error = "The release data is not valid JSON";
        return false;
    }
    if (!root.is_object()) {
        error = "The release data is not a JSON object";
        return false;
    }
    out.commit = stringField(root, "target_commitish");
    out.publishedAt = parseTimestamp(stringField(root, "published_at"));
    const auto assets = root.find("assets");
    if (assets == root.end() || !assets->is_array()) {
        return true;
    }
    for (const nlohmann::json& item : *assets) {
        if (!item.is_object() || stringField(item, "state") != "uploaded") {
            continue;
        }
        Asset asset;
        asset.name = stringField(item, "name");
        asset.url = stringField(item, "browser_download_url");
        const std::string digest = stringField(item, "digest");
        if (digest.starts_with(kDigestPrefix)) {
            asset.sha256 = digest.substr(kDigestPrefix.size());
        }
        const auto size = item.find("size");
        if (size != item.end() && size->is_number_unsigned()) {
            asset.size = size->get<std::uint64_t>();
        }
        out.assets.push_back(std::move(asset));
    }
    return true;
}

const Asset* selectAsset(const Release& release, std::string_view packageSystem)
{
    if (packageSystem.empty()) {
        return nullptr;
    }
    const std::string suffix = "-" + std::string(packageSystem) + ".zip";
    for (const Asset& asset : release.assets) {
        if (!asset.name.starts_with("ggui-") || !asset.name.ends_with(suffix)) {
            continue;
        }
        if (!asset.url.starts_with(kUrlPrefix) || !isLowerHexDigest(asset.sha256) || asset.size == 0) {
            return nullptr;
        }
        return &asset;
    }
    return nullptr;
}

std::int64_t parseTimestamp(std::string_view text)
{
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
        text[16] != ':' || text[19] != 'Z') {
        return 0;
    }
    int v[6] = {};
    constexpr int pos[6] = {0, 5, 8, 11, 14, 17};
    for (int i = 0; i < 6; ++i) {
        for (int k = 0; k < 2 + (i == 0 ? 2 : 0); ++k) {
            const char ch = text[static_cast<std::size_t>(pos[i] + k)];
            if (ch < '0' || ch > '9') {
                return 0;
            }
            v[i] = v[i] * 10 + (ch - '0');
        }
    }
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 60) {
        return 0;
    }
    // Days since 1970-01-01 (civil-from-days algorithm by H. Hinnant).
    const std::int64_t y = v[1] <= 2 ? v[0] - 1 : v[0];
    const std::int64_t era = y / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t doy = (153 * (v[1] + (v[1] > 2 ? -3 : 9)) + 2) / 5 + v[2] - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
}

Freshness compare(std::string_view local, std::string_view release, std::int64_t buildTime,
                  std::int64_t publishedAt)
{
    if (!isCommitId(local) || !isCommitId(release)) {
        return Freshness::Unknown;
    }
    const bool same = std::equal(local.begin(), local.end(), release.begin(),
                                 [](char a, char b) { return lower(a) == lower(b); });
    if (same) {
        return Freshness::UpToDate;
    }
    if (buildTime <= 0 || publishedAt <= 0) {
        return Freshness::Unknown;
    }
    return publishedAt > buildTime ? Freshness::Newer : Freshness::Older;
}

namespace {

#ifdef _WIN32
constexpr const char* kGguiName = "ggui.exe";
constexpr const char* kGitGgName = "git-gg.exe";
#else
constexpr const char* kGguiName = "ggui";
constexpr const char* kGitGgName = "git-gg";
#endif

// The scripts are plain text with LF here; windowsUpdateScript converts the Windows one to CRLF.
constexpr const char* kUnixScript = R"SH(#!/bin/sh
# ggui self-update. Arg 1: pid of ggui. Arg 2: "nostart" skips the restart.
PID=$1
NOSTART=$2
STAGE=$(cd -- "$(dirname -- "$0")" && pwd -P) || exit 1
DEST=$(dirname -- "$STAGE")
NEW=$STAGE/new
RESULT=$STAGE/result.txt
LIST=$STAGE/files.txt
DONE=$STAGE/done.txt
p=0

finish() {
    if [ "$NOSTART" != "nostart" ]; then
        exec "$DEST/ggui"
    fi
    exit 0
}

undo() {
    if [ -f "$DONE" ]; then
        while IFS= read -r rel; do
            if [ -e "$DEST/$rel.old" ]; then
                mv -f "$DEST/$rel.old" "$DEST/$rel" || U=1
            else
                rm -f "$DEST/$rel"
            fi
        done < "$DONE"
    fi
    if [ "$p" -ge 2 ]; then
        mv -f "$DEST/git-gg.old" "$DEST/git-gg" || U=1
    fi
    if [ "$p" -ge 1 ]; then
        mv -f "$DEST/ggui.old" "$DEST/ggui" || U=1
    fi
}

# Prints the regular files below $1 (never a link) as paths relative to $NEW. Plain sh: no find.
walk() {
    for f in "$1"/* "$1"/.[!.]*; do
        if [ -L "$f" ]; then
            continue
        elif [ -d "$f" ]; then
            walk "$f"
        elif [ -f "$f" ]; then
            echo "${f#"$NEW"/}"
        fi
    done
}

bad() {
    U=0
    undo
    echo "failed: $1" > "$RESULT"
    if [ "$U" = 1 ]; then
        echo "failed: undo" >> "$RESULT"
    fi
    finish
}

n=0
while kill -0 "$PID" 2>/dev/null; do
    n=$((n + 1))
    if [ "$n" -gt 120 ]; then
        echo "failed: ggui did not exit" > "$RESULT"
        finish
    fi
    sleep 1
done

rm -f "$DEST/ggui.old" "$DEST/git-gg.old"
[ ! -e "$DEST/ggui.old" ] && [ ! -e "$DEST/git-gg.old" ] || bad "delete old files"
mv -f "$DEST/ggui" "$DEST/ggui.old" || bad "backup ggui"
p=1
mv -f "$DEST/git-gg" "$DEST/git-gg.old" || bad "backup git-gg"
p=2
mv -f "$NEW/ggui" "$DEST/ggui" || bad "install ggui"
p=3
mv -f "$NEW/git-gg" "$DEST/git-gg" || bad "install git-gg"
p=4
# Every other file of new/ (a data file, a sub folder). Its name goes to $DONE once the old file
# is safe, so the undo restores or removes exactly the files that were touched.
printf '' > "$DONE" || bad "list files"
walk "$NEW" > "$LIST" || bad "list files"
while IFS= read -r rel; do
    rel=${rel#./}
    case "$rel" in ggui|git-gg) continue ;; esac
    mkdir -p "$(dirname -- "$DEST/$rel")" || bad "create folder for $rel"
    if [ -e "$DEST/$rel" ]; then
        rm -f "$DEST/$rel.old"
        mv -f "$DEST/$rel" "$DEST/$rel.old" || bad "backup $rel"
    fi
    echo "$rel" >> "$DONE"
    mv -f "$NEW/$rel" "$DEST/$rel" || bad "install $rel"
done < "$LIST"
echo "ok" > "$RESULT"
rm -f "$DEST/ggui.old" "$DEST/git-gg.old"
while IFS= read -r rel; do
    rm -f "$DEST/$rel.old"
done < "$DONE"
finish
)SH";

constexpr const char* kWindowsScript = R"CMD(@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem ggui self-update. Arg 1: pid of ggui. Arg 2: "nostart" skips the restart.
set "STAGE=%~dp0"
for %%I in ("%~dp0..") do set "DEST=%%~fI"
set "NEW=%STAGE%new"
set "RESULT=%STAGE%result.txt"
set "TRIES=0"
set "UNDOFAIL="

:wait
"%SystemRoot%\System32\tasklist.exe" /fi "PID eq %~1" /nh >"%STAGE%tasks.txt" 2>nul
if errorlevel 1 goto again
"%SystemRoot%\System32\find.exe" " %~1 " "%STAGE%tasks.txt" >nul
if errorlevel 2 goto again
if errorlevel 1 goto swap
:again
set /a TRIES+=1
if %TRIES% gtr 120 goto timeout
"%SystemRoot%\System32\ping.exe" -n 2 127.0.0.1 >nul
goto wait

:timeout
>"%RESULT%" echo failed: ggui did not exit
goto start

:swap
del /f /q "%DEST%\ggui.exe.old" "%DEST%\git-gg.exe.old" >nul 2>&1
if exist "%DEST%\ggui.exe.old" goto fail_stale
if exist "%DEST%\git-gg.exe.old" goto fail_stale
move /y "%DEST%\ggui.exe" "%DEST%\ggui.exe.old" >nul 2>&1
if errorlevel 1 goto fail_backup_ggui
move /y "%DEST%\git-gg.exe" "%DEST%\git-gg.exe.old" >nul 2>&1
if errorlevel 1 goto fail_backup_gitgg
move /y "%NEW%\ggui.exe" "%DEST%\ggui.exe" >nul 2>&1
if errorlevel 1 goto fail_install_ggui
move /y "%NEW%\git-gg.exe" "%DEST%\git-gg.exe" >nul 2>&1
if errorlevel 1 goto fail_install_gitgg
rem Every other file of new\ (a data file, a sub folder). Its name goes to done.txt once the old
rem file is safe, so the undo restores or removes exactly the files that were touched.
set "S=%NEW%\"
set "NEWLEN=0"
:len
call set "C=%%S:~%NEWLEN%,1%%"
if not defined C goto lendone
set /a NEWLEN+=1
goto len
:lendone
type nul >"%STAGE%done.txt"
for /r "%NEW%" %%F in (*) do (set "P=%%F" & call :extra)
if defined FAILSTEP goto fail_extra
>"%RESULT%" echo ok
del /f /q "%DEST%\ggui.exe.old" "%DEST%\git-gg.exe.old" >nul 2>&1
for /f "usebackq delims=" %%R in ("%STAGE%done.txt") do call :dropold "%%R"
goto start

:extra
if defined FAILSTEP goto :eof
call set "REL=%%P:~%NEWLEN%%%"
if /i "%REL%"=="ggui.exe" goto :eof
if /i "%REL%"=="git-gg.exe" goto :eof
for %%D in ("%DEST%\%REL%") do if not exist "%%~dpD" mkdir "%%~dpD"
if not exist "%DEST%\%REL%" goto extra_put
del /f /q "%DEST%\%REL%.old" >nul 2>&1
move /y "%DEST%\%REL%" "%DEST%\%REL%.old" >nul 2>&1
if errorlevel 1 set "FAILSTEP=backup %REL%"
if defined FAILSTEP goto :eof
:extra_put
>>"%STAGE%done.txt" echo(%REL%
move /y "%NEW%\%REL%" "%DEST%\%REL%" >nul 2>&1
if errorlevel 1 set "FAILSTEP=install %REL%"
goto :eof

:dropold
del /f /q "%DEST%\%~1.old" >nul 2>&1
goto :eof

:restore
if not exist "%DEST%\%~1.old" goto restore_new
move /y "%DEST%\%~1.old" "%DEST%\%~1" >nul 2>&1
if errorlevel 1 set "UNDOFAIL=1"
goto :eof
:restore_new
del /f /q "%DEST%\%~1" >nul 2>&1
goto :eof

:fail_extra
set "STEP=%FAILSTEP%"
for /f "usebackq delims=" %%R in ("%STAGE%done.txt") do call :restore "%%R"
goto undo3

:fail_stale
set "STEP=delete old files"
goto undo0
:fail_backup_ggui
set "STEP=backup ggui"
goto undo0
:fail_backup_gitgg
set "STEP=backup git-gg"
goto undo1
:fail_install_ggui
set "STEP=install ggui"
goto undo2
:fail_install_gitgg
set "STEP=install git-gg"
goto undo3

:undo3
:undo2
move /y "%DEST%\git-gg.exe.old" "%DEST%\git-gg.exe" >nul 2>&1
if errorlevel 1 set "UNDOFAIL=1"
:undo1
move /y "%DEST%\ggui.exe.old" "%DEST%\ggui.exe" >nul 2>&1
if errorlevel 1 set "UNDOFAIL=1"
:undo0
>"%RESULT%" echo failed: %STEP%
if defined UNDOFAIL >>"%RESULT%" echo failed: undo

:start
if /i "%~2"=="nostart" goto done
start "" "%DEST%\ggui.exe"
:done
endlocal
exit /b 0
)CMD";

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trimmed(const std::string& text)
{
    size_t b = 0;
    size_t e = text.size();
    while (b < e && isSpace(text[b])) {
        ++b;
    }
    while (e > b && isSpace(text[e - 1])) {
        --e;
    }
    return text.substr(b, e - b);
}

// Removes `<dir>/<name>.old` when `<dir>/<name>` exists (else the .old file may be the only copy).
void removeOldFile(const fs::path& dir, const char* name)
{
    std::error_code ec;
    if (fs::exists(dir / name, ec)) {
        fs::remove(dir / (std::string(name) + ".old"), ec);
    }
}

} // namespace

std::string installProblem(const fs::path& exe)
{
    if (exe.filename() != fs::path("ggui") && exe.filename() != fs::path("ggui.exe")) {
        return "This is not an installed ggui.";
    }
#ifdef __linux__
    // Text only, no disk access: a package manager owns /usr, but /usr/local is a manual install.
    const std::string text = exe.lexically_normal().generic_string();
    if (text.starts_with("/usr/") && !text.starts_with("/usr/local/")) {
        return "Installed by the package manager. Update it with apt.";
    }
#endif
    const fs::path dir = exe.parent_path();
    std::error_code ec;
    if (!fs::exists(dir / "git-gg", ec) && !fs::exists(dir / "git-gg.exe", ec)) {
        return "This is not an installed ggui.";
    }
    const fs::path stage = stageDir(dir);
    const bool stageExisted = fs::exists(stage, ec);
    const fs::path probe = stage / "probe";
    bool writable = false;
    fs::create_directories(stage, ec);
    if (!ec) {
        std::ofstream file(probe, std::ios::binary);
        writable = file.good();
    }
    fs::remove(probe, ec);
    if (!stageExisted) {
        fs::remove(stage, ec);
    }
    return writable ? std::string() : std::string("The install folder is not writable.");
}

fs::path stageDir(const fs::path& installDir)
{
    return installDir / ".ggui-update";
}

std::string windowsUpdateScript()
{
    std::string out;
    for (const char* c = kWindowsScript; *c; ++c) {
        if (*c == '\n') {
            out += '\r';
        }
        out += *c;
    }
    return out;
}

std::string unixUpdateScript()
{
    return kUnixScript;
}

fs::path scriptPath(const fs::path& stage)
{
#ifdef _WIN32
    return stage / "update.cmd";
#else
    return stage / "update.sh";
#endif
}

std::string writeScript(const fs::path& stage)
{
    std::error_code ec;
    fs::create_directories(stage, ec);
    if (ec) {
        return "Cannot create the update folder: " + ec.message();
    }
#ifdef _WIN32
    const std::string text = windowsUpdateScript();
#else
    const std::string text = unixUpdateScript();
#endif
    const fs::path path = scriptPath(stage);
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        file.flush();
        if (!file) {
            return "Cannot write the update script.";
        }
    }
#ifndef _WIN32
    fs::permissions(path,
        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read |
            fs::perms::others_exec,
        fs::perm_options::replace, ec);
    if (ec) {
        return "Cannot make the update script executable: " + ec.message();
    }
#endif
    return {};
}

InstallLock::InstallLock(const fs::path& installDir)
{
#ifdef _WIN32
    m_file = CreateFileW((installDir / ".ggui-update.lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (m_file == INVALID_HANDLE_VALUE) {
        m_file = nullptr;
        m_held = GetLastError() != ERROR_SHARING_VIOLATION;
    }
#else
    m_fd = ::open(installDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (m_fd >= 0 && ::flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
        m_held = errno != EWOULDBLOCK;
    }
#endif
}

InstallLock::~InstallLock()
{
#ifdef _WIN32
    if (m_file) {
        CloseHandle(m_file);
    }
#else
    if (m_fd >= 0) {
        ::close(m_fd);
    }
#endif
}

InstallLock::InstallLock(InstallLock&& other) noexcept : m_held(other.m_held)
{
#ifdef _WIN32
    m_file = std::exchange(other.m_file, nullptr);
#else
    m_fd = std::exchange(other.m_fd, -1);
#endif
}

std::optional<std::string> takeResult(const fs::path& installDir)
{
    const fs::path stage = stageDir(installDir);
    std::error_code ec;
    if (!fs::is_directory(stage, ec)) {
        return std::nullopt;
    }
    const InstallLock lock(installDir);
    if (!lock.held()) {
        return std::nullopt; // the stage of another ggui that waits for "Restart now"
    }
    std::optional<std::string> result;
    {
        std::ifstream file(stage / "result.txt", std::ios::binary);
        if (file) {
            const std::string text = trimmed(std::string(std::istreambuf_iterator<char>(file), {}));
            if (!text.empty()) {
                result = text;
            }
        }
    }
    if (!result) {
        // A second ggui can start while the script of the first still runs: keep a young stage.
        fs::file_time_type time = fs::last_write_time(scriptPath(stage), ec);
        if (ec) {
            ec.clear();
            time = fs::last_write_time(stage, ec);
        }
        if (ec || fs::file_time_type::clock::now() - time < std::chrono::minutes(10)) {
            return std::nullopt;
        }
    }
    gg::removeTree(stage, ec);
    if (result) {
        removeOldFile(installDir, kGguiName);
        removeOldFile(installDir, kGitGgName);
    }
    return result;
}

namespace {

constexpr size_t kMaxEntries = 1000;
constexpr std::uint64_t kMaxTotalBytes = std::uint64_t(1) << 30; // 1 GiB
constexpr mz_uint kUnixHost = 3;                                 // "version made by" host: Unix
constexpr mz_uint kModeTypeMask = 0170000;
constexpr mz_uint kModeFile = 0100000;
constexpr mz_uint kModeDir = 0040000;
constexpr auto kVersionTimeout = std::chrono::seconds(20);

// A Windows device name, with or without an extension: Windows opens the device, not a file.
bool isReservedName(const std::string& part)
{
    const std::string stem = gg::toLower(part.substr(0, part.find('.')));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul")
        return true;
    return stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) &&
           stem[3] >= '1' && stem[3] <= '9';
}

// Splits a ZIP entry name into its parts when it is a plain relative path. A folder entry may end
// in one "/".
bool splitEntryName(const std::string& name, std::vector<std::string>& parts)
{
    parts.clear();
    std::string text = name;
    if (!text.empty() && text.back() == '/') {
        text.pop_back();
    }
    size_t start = 0;
    while (true) {
        const size_t end = text.find('/', start);
        const std::string part = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' ||
            isReservedName(part)) {
            return false;
        }
        for (const char c : part) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u >= 0x7f || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
                c == '>' || c == '|') {
                return false;
            }
        }
        parts.push_back(part);
        if (end == std::string::npos) {
            return true;
        }
        start = end + 1;
    }
}

size_t readZipBlock(void* opaque, mz_uint64 offset, void* buffer, size_t count)
{
    std::ifstream& file = *static_cast<std::ifstream*>(opaque);
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file) {
        return 0;
    }
    file.read(static_cast<char*>(buffer), static_cast<std::streamsize>(count));
    return static_cast<size_t>(file.gcount());
}

struct ZipReader {
    mz_zip_archive zip;
    bool open = false;

    ZipReader() { mz_zip_zero_struct(&zip); }
    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;
    ~ZipReader()
    {
        if (open) {
            mz_zip_reader_end(&zip);
        }
    }
};

struct PlannedEntry {
    mz_uint index = 0;
    std::vector<std::string> parts;
    bool isDir = false;
    std::uint64_t size = 0;
};

fs::path joinParts(const fs::path& root, const std::vector<std::string>& parts)
{
    fs::path out = root;
    for (const std::string& part : parts) {
        out /= part;
    }
    return out;
}

// Checks every entry and lists the ones to write. Returns "" or an error text.
std::string planEntries(ZipReader& reader, std::vector<PlannedEntry>& plan)
{
    const mz_uint count = mz_zip_reader_get_num_files(&reader.zip);
    if (count == 0) {
        return "The update is empty.";
    }
    if (count > kMaxEntries) {
        return "The update has too many files.";
    }
    std::set<std::string> seen;
    std::set<std::string> tops;
    std::uint64_t total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&reader.zip, i, &st)) {
            return "The update is damaged.";
        }
        const std::string name = st.m_filename;
        PlannedEntry entry;
        entry.index = i;
        entry.isDir = mz_zip_reader_is_file_a_directory(&reader.zip, i) != 0;
        if (!splitEntryName(name, entry.parts)) {
            return "The update has an unsafe file name: " + name;
        }
        std::string key;
        for (const std::string& part : entry.parts) {
            key += gg::toLower(part) + '/';
        }
        if (!seen.insert(key).second) {
            return "The update has a duplicate file name: " + name;
        }
        if (!st.m_is_supported || st.m_is_encrypted) {
            return "The update has an unsupported entry: " + name;
        }
        if (static_cast<mz_uint>(st.m_version_made_by >> 8) == kUnixHost) {
            const mz_uint type = (st.m_external_attr >> 16) & kModeTypeMask;
            if (type != 0 && type != (entry.isDir ? kModeDir : kModeFile)) {
                return "The update has a link or a special file: " + name;
            }
        }
        if (entry.isDir) {
            if (st.m_uncomp_size != 0) {
                return "The update has a folder with data: " + name;
            }
        } else if (entry.parts.size() < 2) {
            return "The update must hold exactly one top folder.";
        }
        entry.size = st.m_uncomp_size;
        if (entry.size > kMaxTotalBytes - total) {
            return "The update is too big.";
        }
        total += entry.size;
        tops.insert(gg::toLower(entry.parts.front()));
        plan.push_back(std::move(entry));
    }
    if (tops.size() != 1) {
        return "The update must hold exactly one top folder.";
    }
    return {};
}

// Writes one file entry. `budget` is the number of bytes still allowed in total.
std::string writeEntry(ZipReader& reader, const PlannedEntry& entry, const fs::path& path, std::uint64_t& budget)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return "Cannot create a folder for the update: " + ec.message();
    }
    mz_zip_reader_extract_iter_state* iter = mz_zip_reader_extract_iter_new(&reader.zip, entry.index, 0);
    if (iter == nullptr) {
        return "The update is damaged.";
    }
    std::string error;
    std::uint64_t written = 0;
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "Cannot write a file of the update.";
        }
        std::vector<char> buffer(64 * 1024);
        while (error.empty()) {
            const size_t got = mz_zip_reader_extract_iter_read(iter, buffer.data(), buffer.size());
            if (got == 0) {
                break;
            }
            if (got > budget || written + got > entry.size) {
                error = "The update holds more data than it announces.";
                break;
            }
            budget -= got;
            written += got;
            out.write(buffer.data(), static_cast<std::streamsize>(got));
            if (!out) {
                error = "Cannot write a file of the update.";
            }
        }
        out.flush();
        if (error.empty() && !out) {
            error = "Cannot write a file of the update.";
        }
    }
    // The call checks the CRC when all data was read.
    const bool crcOk = mz_zip_reader_extract_iter_free(iter) != 0;
    if (error.empty() && (!crcOk || written != entry.size)) {
        error = "The update is damaged (a file does not match its checksum).";
    }
    return error;
}

std::string unpackZip(const fs::path& zipFile, std::uint64_t zipSize, const fs::path& unpackDir)
{
    std::ifstream file(zipFile, std::ios::binary);
    if (!file) {
        return "Cannot open the downloaded update.";
    }
    ZipReader reader;
    reader.zip.m_pRead = readZipBlock;
    reader.zip.m_pIO_opaque = &file;
    if (!mz_zip_reader_init(&reader.zip, zipSize, 0)) {
        return "The downloaded update is not a valid ZIP file.";
    }
    reader.open = true;
    std::vector<PlannedEntry> plan;
    if (std::string error = planEntries(reader, plan); !error.empty()) {
        return error;
    }
    std::error_code ec;
    fs::create_directories(unpackDir, ec);
    if (ec) {
        return "Cannot create the update folder: " + ec.message();
    }
    std::uint64_t budget = kMaxTotalBytes;
    for (const PlannedEntry& entry : plan) {
        const fs::path path = joinParts(unpackDir, entry.parts);
        if (entry.isDir) {
            fs::create_directories(path, ec);
            if (ec) {
                return "Cannot create a folder for the update: " + ec.message();
            }
        } else if (std::string error = writeEntry(reader, entry, path, budget); !error.empty()) {
            return error;
        }
    }
    return {};
}

// Moves `from` to `to` when `from` is a regular file (never a link). A `required` file gives an
// error when it is missing.
std::string moveFile(const fs::path& from, const fs::path& to, const char* what, bool required)
{
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(from, ec))) {
        return required ? std::string("The update has no ") + what + "." : std::string();
    }
    fs::rename(from, to, ec);
    return ec ? std::string("Cannot move ") + what + ": " + ec.message() : std::string();
}

// Moves the program files from the single top folder of `unpackDir` into `newDir`.
std::string collectFiles(const fs::path& unpackDir, const fs::path& newDir)
{
    std::error_code ec;
    fs::path top;
    int count = 0;
    for (fs::directory_iterator it(unpackDir, ec), end; !ec && it != end; it.increment(ec)) {
        top = it->path();
        ++count;
    }
    if (ec || count != 1 || !fs::is_directory(fs::symlink_status(top, ec))) {
        return "The update must hold exactly one top folder.";
    }
    fs::create_directories(newDir, ec);
    if (ec) {
        return "Cannot create the update folder: " + ec.message();
    }
#ifdef _WIN32
    const fs::path programs = top;
#else
    const fs::path programs = top / "bin";
#endif
    if (std::string error = moveFile(programs / kGguiName, newDir / kGguiName, kGguiName, true); !error.empty()) {
        return error;
    }
    if (std::string error = moveFile(programs / kGitGgName, newDir / kGitGgName, kGitGgName, true); !error.empty()) {
        return error;
    }
    // Every other file of the program folder follows, with its sub folders. The unpack step made
    // no links, but each entry is checked again. The update scripts quote a name, and cmd.exe also
    // reads some marks (for example % and &) inside a quoted name, so only plain characters pass.
    std::vector<fs::path> rest;
    for (fs::recursive_directory_iterator it(programs, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::file_status status = it->symlink_status(ec);
        if (ec || !(fs::is_regular_file(status) || fs::is_directory(status))) {
            return "The update has a link or a special file.";
        }
        if (fs::is_regular_file(status)) {
            rest.push_back(it->path());
        }
    }
    if (ec) {
        return "Cannot read the unpacked update: " + ec.message();
    }
    for (const fs::path& file : rest) {
        const fs::path relPath = file.lexically_relative(programs);
        const std::string rel = relPath.generic_string();
        const bool plain = std::all_of(rel.begin(), rel.end(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-' || c == '/' ||
                   c == ' ';
        });
        if (!plain || rel.empty()) {
            return "The update has a file with an unsafe name: " + rel;
        }
        const fs::path target = newDir / relPath;
        fs::create_directories(target.parent_path(), ec);
        if (!ec) {
            fs::rename(file, target, ec);
        }
        if (ec) {
            return "Cannot move " + rel + ": " + ec.message();
        }
    }
    return {};
}

} // namespace

std::string checkVersion(const fs::path& gitGg, std::chrono::milliseconds timeout)
{
    gg::RunRequest request;
    request.args = {pathUtf8(gitGg), "--version"};
    request.gitEnvironment = false;
    request.cancel = gg::CancelToken(); // a token of its own: cancel() on the default none() is a no-op
    std::mutex mutex;
    std::condition_variable wake;
    bool done = false;
    const gg::CancelToken cancel = request.cancel;
    std::thread watchdog([&] {
        std::unique_lock lock(mutex);
        if (!wake.wait_for(lock, timeout, [&] { return done; })) {
            cancel.cancel();
        }
    });
    const gg::RunResult result = gg::run(request);
    {
        std::lock_guard lock(mutex);
        done = true;
    }
    wake.notify_all();
    watchdog.join();
    if (result.startFailed) {
        return "The new git-gg does not start.";
    }
    if (result.cancelled) {
        return "The new git-gg did not answer in time.";
    }
    if (!result.ok() || !result.out.starts_with("git gg ")) {
        return "The new git-gg gives a wrong version answer.";
    }
    return {};
}

std::string stageUpdate(const fs::path& installDir, const fs::path& zipFile, const Asset& asset)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(zipFile, ec);
    if (ec) {
        return "Cannot read the downloaded update: " + ec.message();
    }
    if (size != asset.size) {
        return "The downloaded update has the wrong size.";
    }
    std::string hashError;
    const std::string digest = sha256File(zipFile, hashError);
    if (digest.empty()) {
        return "Cannot read the downloaded update: " + hashError;
    }
    if (digest != gg::toLower(asset.sha256)) {
        return "The downloaded update has the wrong checksum.";
    }

    const fs::path stage = stageDir(installDir);
    const auto fail = [&](const std::string& error) {
        std::error_code ignored;
        gg::removeTree(stage, ignored);
        return error;
    };
    gg::removeTree(stage, ec);
    if (ec) {
        return fail("Cannot remove the old update folder: " + ec.message());
    }
    const fs::path unpackDir = stage / "unpack";
    const fs::path newDir = stage / "new";
    if (std::string error = unpackZip(zipFile, size, unpackDir); !error.empty()) {
        return fail(error);
    }
    if (std::string error = collectFiles(unpackDir, newDir); !error.empty()) {
        return fail(error);
    }
#ifndef _WIN32
    for (const char* name : {kGguiName, kGitGgName}) {
        fs::permissions(newDir / name,
            fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read |
                fs::perms::others_exec,
            fs::perm_options::replace, ec);
        if (ec) {
            return fail(std::string("Cannot make ") + name + " executable: " + ec.message());
        }
    }
#endif
    if (std::string error = checkVersion(newDir / kGitGgName, kVersionTimeout); !error.empty()) {
        return fail(error);
    }
    gg::removeTree(unpackDir, ec);
    if (ec) {
        return fail("Cannot remove the unpacked files: " + ec.message());
    }
    return {};
}

} // namespace ggui::update
