#include "Installer.h"
#include "Detect.h"
#include "DisplayConfig.h"
#include "Download.h"
#include "DxvkAssets.h"
#include "ExePatch.h"
#include "Extract.h"
#include "Release.h"
#include "Unpacker.h"
#ifndef _WIN32
#include "LinuxLauncher.h"
#include "SteamShortcut.h"
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <system_error>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace mctde {

// Download endpoints. The mod payload is host-agnostic (one constant); Link and
// launcher track the latest GitHub release. The MCTDE_*_URL macros exist so a
// test build can be pointed at a local server (cl /DMCTDE_MOD_URL=...) to
// rehearse failed and damaged downloads; release builds never define them.
//
//   *** SHARED WITH mctde-Launcher -- KEEP THE TWO IN STEP ***
//   Most recent mctde download (the project's R2 bucket):
//       https://pub-a585848bebaf4be2a03b1c1051f1ba79.r2.dev/mctde-0.88.zip      (mctde 0.88)
//   mctde-Launcher's Update button downloads the same file: MCTDE_MOD_HOST + MCTDE_MOD_PATH and
//   MCTDE_VERSION at the top of its mctde_launcher.cpp. When a new mctde is uploaded to the
//   bucket, change the link and the version in BOTH repos, release both, and only then bump
//   mctde= in mctde-Link's latest.txt (that line is what makes launchers offer the update).
//
// MCTDE_MOD_VERSION is the version the zip at MCTDE_MOD_URL holds. After installing the mod the
// installer writes it to mctde-version.txt beside the game exe; the launcher reads that file to
// tell which mctde is installed (and writes it itself after an update).
#ifndef MCTDE_MOD_URL
#define MCTDE_MOD_URL "https://pub-a585848bebaf4be2a03b1c1051f1ba79.r2.dev/mctde-0.88.zip"
#endif
#ifndef MCTDE_MOD_VERSION
#define MCTDE_MOD_VERSION "0.88"
#endif
#ifndef MCTDE_LINK_URL
#define MCTDE_LINK_URL "https://github.com/McRoodyPoo/mctde-Link/releases/latest/download/mctde-Link.zip"
#endif
#ifndef MCTDE_LAUNCHER_ZIP_URL
#define MCTDE_LAUNCHER_ZIP_URL "https://github.com/McRoodyPoo/mctde-Launcher/releases/latest/download/mctde-launcher-windows.zip"
#endif
#ifndef MCTDE_LAUNCHER_EXE_URL   // pre-0.6.0 releases: the bare exe
#define MCTDE_LAUNCHER_EXE_URL "https://github.com/McRoodyPoo/mctde-Launcher/releases/latest/download/mctde_launcher.exe"
#endif
static const char* kModUrl = MCTDE_MOD_URL;
static const char* kLinkUrl = MCTDE_LINK_URL;
static const char* kLauncherZipUrl = MCTDE_LAUNCHER_ZIP_URL;
static const char* kLauncherExeUrl = MCTDE_LAUNCHER_EXE_URL;

// How many times a download is attempted before the install gives up on it.
static const int kDownloadTries = 3;

// Free space the mod, mctde-Link, the launcher and DXVK need on top of the game:
// the mod zip (~150 MB) sits next to its extracted files (~255 MB) for a moment.
static const uint64_t kModSpaceBytes = 450ull * 1024 * 1024;

// "5.3 GB" for the free-space message.
static std::string gigabytes(uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

#ifdef _WIN32
// A Windows error code as the system's own sentence, plus the number.
static std::string winErrorText(DWORD code) {
    std::string s = std::system_category().message((int)code);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == '.' || s.back() == ' '))
        s.pop_back();
    return s + " (Windows error " + std::to_string(code) + ")";
}
#endif

// Clear the read-only flag of an existing file (a copy restored from a disc or
// another PC often has it), so that file can be overwritten or replaced.
static void makeWritable(const fs::path& p) {
    std::error_code ec;
    fs::file_status st = fs::status(p, ec);
    if (!ec && fs::is_regular_file(st) && (st.permissions() & fs::perms::owner_write) == fs::perms::none)
        fs::permissions(p, fs::perms::owner_write, fs::perm_options::add, ec);
}

// Move `from` over `to`, replacing it in one step: `to` is never left missing,
// whatever happens in between. false + err on failure.
static bool replaceFile(const fs::path& from, const fs::path& to, std::string& err) {
    makeWritable(to);
#ifdef _WIN32
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    err = winErrorText(GetLastError());
    return false;
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    err = ec.message();
    return false;
#endif
}

// True if `p` holds a Windows program (starts with "MZ" and isn't tiny). Guards
// against an error page or a cut-short file being installed as a .exe/.dll.
static bool looksLikeProgram(const fs::path& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamoff size = f.tellg();
    char mz[2] = {0, 0};
    f.seekg(0);
    f.read(mz, 2);
    return size > 1024 && mz[0] == 'M' && mz[1] == 'Z';
}

// The entry of `dir` named `name`, compared without case (the game's files keep
// whatever case they were unpacked or extracted with on Linux). Empty if none.
static fs::path findNoCase(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    if (fs::exists(dir / name, ec)) return dir / name;
    auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    const std::string want = lower(name);
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (lower(it->path().filename().string()) == want) return it->path();
    return {};
}

// Pick a backup folder name that doesn't collide with an existing one: returns
// `base` if it's free, otherwise `base (2)`, `base (3)`, ... This way a backup a
// previous run left behind is preserved instead of being skipped or overwritten
// (overwriting into a populated/locked leftover folder is what used to stall the
// install). The chosen folder is always fresh, so the copy starts from empty.
static fs::path uniqueBackupPath(const fs::path& base) {
    std::error_code ec;
    if (!fs::exists(base, ec)) return base;
    for (int n = 2; n < 1000; ++n) {
        fs::path cand = base.parent_path() / (base.filename().string() + " (" + std::to_string(n) + ")");
        if (!fs::exists(cand, ec)) return cand;
    }
    return base;   // pathological fallback (1000 existing backups); copy will report any error
}

// Copy one file over any existing one. CopyFileW is the native call: under Wine
// it is ~8x faster than libstdc++'s fs::copy_file (which moves data in small
// chunks: ~6 MB/s vs ~46 MB/s measured on an NTFS disk).
static bool copyOneFile(const fs::path& src, const fs::path& dst, std::string& err) {
#ifdef _WIN32
    if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
    err = winErrorText(GetLastError());
    return false;
#else
    // libstdc++ uses copy_file_range / sendfile here: kernel-side, fast.
    std::error_code ec;
    if (fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec)) return true;
    err = ec.message();
    return false;
#endif
}

// Recursively copy the contents of `src` into `dst` (created as needed), one
// file at a time so progress can be reported: counts the files first, then
// calls `step("  <relpath>", pct)` at most every 50 ms. On the first failure
// sets `failMsg` and stops. Returns the number of files copied.
static size_t copyTree(const fs::path& src, const fs::path& dst,
                       const std::function<void(const std::string&, int)>& step,
                       std::string& failMsg) {
    std::error_code ec;
    size_t total = 0;
    for (fs::recursive_directory_iterator it(src, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        std::error_code fc;
        if (it->is_regular_file(fc)) ++total;
    }

    fs::create_directories(dst, ec);
    size_t done = 0;
    auto lastTick = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    for (fs::recursive_directory_iterator it(src, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const fs::path& from = it->path();
        fs::path rel = fs::relative(from, src, ec);
        fs::path to = dst / rel;
        std::error_code ce;
        if (it->is_directory(ce)) {
            fs::create_directories(to, ce);
        } else if (it->is_regular_file(ce)) {
            fs::create_directories(to.parent_path(), ce);
            std::string err;
            if (!copyOneFile(from, to, err)) {
                failMsg = "copy failed for " + rel.string() + ": " + err;
                break;
            }
            ++done;
            auto now = std::chrono::steady_clock::now();
            if (now - lastTick >= std::chrono::milliseconds(50)) {
                lastTick = now;
                step("  " + rel.string(), total ? (int)(done * 100 / total) : -1);
            }
        }
    }
    return done;
}

// Snapshot the whole DATA folder to `dst` (a sibling backup folder). `dst` is
// expected to be a fresh, non-existing path (see uniqueBackupPath). The copy
// goes into "<dst>.partial" and is renamed to `dst` only once it is complete,
// so an interrupted backup (installer closed or killed) never shows up as a
// restorable backup. Returns false (and sets `message`) on a copy error.
static bool backupDataFolder(const fs::path& data, const fs::path& dst, std::string& message,
                             const std::function<void(const std::string&, int)>& step) {
    std::error_code ec;
    fs::path partial = dst;
    partial += ".partial";
    fs::remove_all(partial, ec);   // leftover from an interrupted run
    std::string failMsg;
    copyTree(data, partial, step, failMsg);
    if (failMsg.empty()) {
        fs::rename(partial, dst, ec);
        if (ec) failMsg = "could not rename " + partial.filename().string() + ": " + ec.message();
    }
    if (!failMsg.empty()) {
        fs::remove_all(partial, ec);
        message = "The backup to " + dst.filename().string() + " failed: " + failMsg +
                  ". The mod was not installed.";
        return false;
    }
    return true;
}

// ---- checks made before anything is changed ----

// Total size of the regular files under `dir` (unreadable entries are skipped).
static uint64_t treeSize(const fs::path& dir) {
    std::error_code ec;
    uint64_t total = 0;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        std::error_code fc;
        if (it->is_regular_file(fc)) {
            uint64_t n = (uint64_t)it->file_size(fc);
            if (!fc) total += n;
        }
    }
    return total;
}

// Size of the dvdbnd archives in a packed DATA folder.
static uint64_t archiveBytes(const fs::path& data) {
    uint64_t total = 0;
    for (int i = 0; i < 4; ++i)
        for (const char* ext : {".bhd5", ".bdt"}) {
            std::error_code ec;
            uint64_t n = (uint64_t)fs::file_size(data / ("dvdbnd" + std::to_string(i) + ext), ec);
            if (!ec) total += n;
        }
    return total;
}

// Can the installer create files in the DATA folder at all? (No: the folder is
// read-only, on a read-only mount, or guarded by antivirus "protected folders".)
static bool folderWritable(const fs::path& data, std::string& why) {
    fs::path probe = data / "_mctde_write_test.tmp";
    std::error_code ec;
    bool ok = false;
    {
        std::ofstream o(probe, std::ios::binary | std::ios::trunc);
        if (o) { o.write("ok", 2); o.close(); ok = !o.fail(); }
    }
    fs::remove(probe, ec);
    if (ok) return true;
    why = "The installer can't write to " + data.string() + ". Check that the folder isn't read-only "
          "and that antivirus or Windows \"Controlled folder access\" isn't blocking the installer, "
          "then click Install again.";
    return false;
}

#ifdef _WIN32
enum class FileUse { Free, Busy, Denied };

// Whether an existing file can be replaced right now. A running program (or a DLL
// a running game has loaded) can't: that shows up as a sharing violation when
// asking for write access. A read-only file is made writable on the way.
static FileUse probeFile(const fs::path& p, DWORD& code) {
    code = 0;
    bool clearedReadOnly = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return FileUse::Free; }
        code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return FileUse::Free;
        if (code == ERROR_ACCESS_DENIED && !clearedReadOnly) {
            DWORD a = GetFileAttributesW(p.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) {
                SetFileAttributesW(p.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
                clearedReadOnly = true;
                continue;
            }
        }
        const bool busy = (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION ||
                           code == ERROR_USER_MAPPED_FILE);
        if (!busy) return FileUse::Denied;
        Sleep(300);   // a virus scanner glancing at the file lets go within moments
    }
    return FileUse::Busy;
}
#endif

// The programs the install replaces must not be running: Windows won't let a
// running .exe or a loaded .dll be overwritten, which used to surface as a
// half-finished install.
static bool programsNotInUse(const fs::path& data, std::string& why) {
#ifdef _WIN32
    struct { const char* file; const char* busy; } checks[] = {
        {"DARKSOULS.exe",      "Dark Souls is still running"},
        {"d3d9.dll",           "Dark Souls is still running (its d3d9.dll is in use)"},
        {"DINPUT8.dll",        "Dark Souls is still running (its DINPUT8.dll is in use)"},
        {"mctde_input.dll",    "Dark Souls is still running (mctde_input.dll is in use)"},
        {"d3d9_dxvk.dll",      "Dark Souls is still running (d3d9_dxvk.dll is in use)"},
        {"mctde_launcher.exe", "The mctde launcher is still open"},
    };
    for (const auto& c : checks) {
        DWORD code = 0;
        FileUse use = probeFile(data / c.file, code);
        if (use == FileUse::Busy) {
            why = std::string(c.busy) + ". Close it, then click Install again.";
            return false;
        }
        if (use == FileUse::Denied) {
            why = std::string("Windows won't let the installer change ") + c.file + ": " +
                  winErrorText(code) + ". Check that antivirus isn't blocking the installer, "
                  "then click Install again.";
            return false;
        }
    }
#else
    (void)data; (void)why;   // Linux lets a running program's file be replaced
#endif
    return true;
}

// Is there room for everything this install will write? Returns the most extra
// space in use at any moment, following the install step by step. The unpacked
// game takes about 1.65x the size of the archives it comes from (5.7 GB from
// 3.5 GB), and the archives are only deleted once unpacking has succeeded; each
// backup is a full copy of DATA as it is at that point.
static uint64_t spaceNeeded(uint64_t archives, uint64_t dataNow, bool packed,
                            bool backupPacked, bool backupUnpacked) {
    const uint64_t unpackGrowth = archives * 17 / 10;
    uint64_t used = 0, peak = 0;
    auto grow = [&](uint64_t n) { used += n; if (used > peak) peak = used; };
    if (packed && backupPacked) grow(dataNow);                 // DATA-Backup-Packed
    if (packed) { grow(unpackGrowth); used -= archives; }      // loose files, then the archives go
    if (backupUnpacked)                                        // DATA-Backup-Unpacked
        grow(packed ? dataNow - archives + unpackGrowth : dataNow);
    grow(kModSpaceBytes);                                      // the mod, Link, launcher, DXVK
    return peak;
}

static bool spaceVerdict(uint64_t need, uint64_t available, bool anyBackup, std::string& why) {
    if (available >= need) return true;
    why = "There isn't enough free space on the disk that holds the game: this install needs about " +
          gigabytes(need) + " free, and only " + gigabytes(available) + " is. " +
          (anyBackup ? "Free up some space, or install without a backup, then click Install again."
                     : "Free up some space, then click Install again.");
    return false;
}

static bool enoughDiskSpace(const fs::path& data, bool packed, bool backupPacked,
                            bool backupUnpacked, std::string& why) {
    std::error_code ec;
    const fs::space_info si = fs::space(data, ec);
    if (ec) return true;   // can't tell (odd filesystem): let the install find out

    const bool anyBackup = (packed && backupPacked) || backupUnpacked;
    const uint64_t archives = packed ? archiveBytes(data) : 0;
    const uint64_t dataNow = anyBackup ? treeSize(data) : 0;
    return spaceVerdict(spaceNeeded(archives, dataNow, packed, backupPacked, backupUnpacked),
                        (uint64_t)si.available, anyBackup, why);
}

static bool preflight(const fs::path& data, bool packed, bool backupPacked, bool backupUnpacked,
                      std::string& why) {
    return folderWritable(data, why) &&
           programsNotInUse(data, why) &&
           enoughDiskSpace(data, packed, backupPacked, backupUnpacked, why);
}

InstallResult installFlow(const std::string& dataDir,
                          const std::string& namelistPath,
                          std::string& message,
                          const InstallProgress& progress) {
    fs::path data(dataDir);
    fs::path exe = data / "DARKSOULS.exe";
    std::error_code ec;
    if (!fs::exists(exe, ec)) {
        message = "no DARKSOULS.exe in " + dataDir + " (not a PTDE DATA folder)";
        return InstallResult::Failed;
    }

    fs::path sentinel = data / ".mctde-unpacked";
    if (fs::exists(sentinel, ec)) {
        message = "already unpacked (sentinel present); nothing to do";
        return InstallResult::AlreadyDone;
    }

    // The patched exe is built in a temp file; it is removed again on every way
    // out that doesn't move it into place.
    fs::path tmpExe = data / "DARKSOULS.exe.mctde-tmp";
    struct TmpGuard {
        fs::path p;
        ~TmpGuard() { std::error_code e; fs::remove(p, e); }
    } tmpGuard{tmpExe};

    try {
        // 0. All four archive pairs must be there. A missing one would unpack
        //    "successfully" into a game with holes in it, and the archives that
        //    are left would then be deleted.
        for (int i = 0; i < 4; ++i)
            for (const char* ext : {".bhd5", ".bdt"}) {
                const std::string name = "dvdbnd" + std::to_string(i) + ext;
                if (!fs::exists(data / name, ec)) {
                    message = name + " is missing, so the game's archives are incomplete. "
                              "Verify the game's files in Steam (Properties > Installed Files), then try again";
                    return InstallResult::Failed;
                }
            }

        // 1. Work out the patched exe first. An exe this installer doesn't know
        //    stops the install here, before a single file has been unpacked.
        std::string pm;
        PatchResult pr = patchExe(exe.string(), tmpExe.string(), pm);
        if (pr != PatchResult::Patched && pr != PatchResult::AlreadyPatched) {
            message = "DARKSOULS.exe can't be patched: " + pm;
            return InstallResult::Failed;
        }

        // 2. Unpack dvdbnd -> loose files (in place) + nested archives.
        //    (Backups, if any, are made by the caller before we get here.)
        //    Report each file to the log, but throttle to a readable rate so a
        //    fast disk doesn't flood the UI with thousands of messages.
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        UnpackProgress onFile = [&](const std::string& rel, int pct) {
            if (!progress) return;
            auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(10)) return;
            last = now;
            progress("  " + rel, pct);
        };
        UnpackStats st = unpackAll(dataDir, dataDir, namelistPath, onFile);
        if (progress)
            progress("Unpacked " + std::to_string(st.files) + " files (" +
                     std::to_string(st.decompressed) + " decompressed, " +
                     std::to_string(st.errors) + " errors).", 100);

        // A clean copy unpacks with no errors at all. Any error means a file
        // the game needs is missing or damaged, so stop while the archives (and
        // the unpatched exe that reads them) are still in place.
        if (st.errors) {
            message = std::to_string(st.errors) + " game file(s) could not be unpacked, so the game's "
                      "archives look damaged. Nothing was removed. Verify the game's files in Steam "
                      "(Properties > Installed Files), then try again";
            return InstallResult::Failed;
        }

        // 3. Swap the patched exe in, in one step (DARKSOULS.exe is never missing).
        if (pr == PatchResult::Patched) {
            std::string re;
            if (!replaceFile(tmpExe, exe, re)) {
                message = "DARKSOULS.exe could not be replaced with the patched one: " + re +
                          ". Is the game running?";
                return InstallResult::Failed;
            }
        }

        // 4. Delete the now-redundant archives.
        for (int i = 0; i < 4; ++i) {
            fs::remove(data / ("dvdbnd" + std::to_string(i) + ".bhd5"), ec);
            fs::remove(data / ("dvdbnd" + std::to_string(i) + ".bdt"), ec);
        }

        // 5. Sentinel so re-runs are no-ops.
        std::ofstream(sentinel) << "unpacked by mctde-installer\n";

        message = "unpacked " + std::to_string(st.files) + " files (" +
                  std::to_string(st.decompressed) + " decompressed, " +
                  std::to_string(st.errors) + " errors); exe patched; archives removed";
        return InstallResult::Done;
    } catch (const std::exception& e) {
        message = std::string("unpacking stopped on an error: ") + e.what();
        return InstallResult::Failed;
    } catch (...) {
        message = "unpacking stopped on an unexpected error";
        return InstallResult::Failed;
    }
}

// Build a byte-level progress adapter for a download stage.
static ProgressFn dlProgress(const InstallProgress& progress, const std::string& stage) {
    return [progress, stage](uint64_t got, uint64_t total) -> bool {
        if (progress) progress(stage, total ? int(got * 100 / total) : -1);
        return true;
    };
}

// Run one download step up to kDownloadTries times. `attempt` reports whether a
// failure is the kind worth retrying (see downloadUrl); anything else, such as a
// missing file or a full disk, fails at once. Each retry is announced in the log.
// On failure `network` says which kind it was, so the message can give advice
// that fits (check the connection vs. the file is gone).
static bool withRetries(const InstallProgress& progress, std::string& err, bool& network,
                        const std::function<bool(std::string& err, bool& transient)>& attempt) {
    for (int n = 1;; ++n) {
        bool transient = false;
        err.clear();
        if (attempt(err, transient)) return true;
        network = transient;
        if (!transient || n >= kDownloadTries) return false;
        if (progress)
            progress("    Download problem: " + err + ". Trying again (" + std::to_string(n + 1) +
                     " of " + std::to_string(kDownloadTries) + ")...", -1);
        std::this_thread::sleep_for(std::chrono::seconds(2 * n));
    }
}

// Download a zip to `zipPath` (with retries) and make sure it really is a
// readable zip before anything is extracted from it. With `verifySha`, it must
// also match its published ".sha256" sidecar when there is one.
// What to tell the player after a download that could not be completed.
static std::string downloadAdvice(bool network) {
    return network ? "Check the internet connection, then click Install again."
                   : "The file may have moved: run the latest installer, or try again later.";
}

static bool fetchZip(const char* url, const fs::path& zipPath, bool verifySha,
                     const InstallProgress& progress, std::string& err, bool& network) {
    // The download-source line doubles as the progress stage, so the URL is
    // logged once and the repeated percentage updates don't spam the log.
    const std::string from = std::string("    from ") + url;
    return withRetries(progress, err, network, [&](std::string& e, bool& transient) {
        if (progress) progress(from, 0);
        const bool got = verifySha
            ? downloadVerifiedZip(url, zipPath.string(), e, dlProgress(progress, from), &transient)
            : downloadUrl(url, zipPath.string(), e, dlProgress(progress, from), &transient);
        if (!got) return false;
        if (!zipLooksValid(zipPath.string(), e)) {
            std::error_code ec;
            fs::remove(zipPath, ec);
            transient = true;   // a damaged download: a fresh one may be fine
            return false;
        }
        return true;
    });
}

// Extract a downloaded zip into DATA. Anything short of every file extracted is
// a failure: `message` then says which file and why. `what` names the payload
// ("The mod", "mctde-Link").
static bool unzipInto(const fs::path& zip, const std::string& dataDir, const std::string& what,
                      std::string& message) {
    std::string err;
    ExtractStats st = extractZip(zip.string(), dataDir, err);
    if (!err.empty()) {
        message = what + " could not be installed: " + err + ". Click Install to download it again.";
        return false;
    }
    if (st.errors) {
        message = what + " was only partly installed: " + st.firstError;
        if (st.errors > 1) message += " (and " + std::to_string(st.errors - 1) + " more file(s) failed)";
        message += ". Close the game and its launcher if they are open, then click Install again.";
        return false;
    }
    if (st.files == 0) {
        message = what + " could not be installed: its download held no files. Click Install to try again.";
        return false;
    }
    return true;
}

// The last look before reporting success: the pieces a working install needs
// are really on disk. Catches whatever slipped past the per-step checks, such as
// antivirus quarantining a freshly written DLL.
static bool verifyInstalled(const fs::path& data, std::string& why) {
    struct { const char* file; const char* what; } need[] = {
        {"DARKSOULS.exe",      "the game itself"},
        {"d3d9.dll",           "mctde-Link"},
        {"mctde_launcher.exe", "the mctde launcher"},
    };
    for (const auto& n : need) {
        fs::path p = findNoCase(data, n.file);
        if (p.empty() || !looksLikeProgram(p)) {
            why = std::string(n.file) + " (" + n.what + ") is " + (p.empty() ? "missing" : "damaged") +
                  " right after being installed. Antivirus software may have removed it: add the "
                  "game folder as an exception, then click Install again.";
            return false;
        }
    }
    return true;
}

InstallResult fullInstall(const std::string& dataDir, const std::string& namelistPath,
                          std::string& message, const InstallProgress& progress,
                          bool backupPacked, bool backupUnpacked) {
    auto step = [&](const std::string& s, int pct) { if (progress) progress(s, pct); };

    fs::path data(dataDir);
    std::error_code ec;
    if (!fs::exists(data / "DARKSOULS.exe", ec)) {
        message = "There is no DARKSOULS.exe in " + dataDir + ".";
        return InstallResult::Failed;
    }
    fs::path parent = data.parent_path();

    // Downloads land in these temp files; whatever is left of them is removed on
    // every way out, so a failed install doesn't leave them in the game folder.
    const fs::path modZip = data / "_mctde_mod.zip";
    const fs::path linkZip = data / "_mctde_link.zip";
    const fs::path launcherExe = data / "mctde_launcher.exe";
    const fs::path launcherTmp = data / "mctde_launcher.exe.mctde-new";
    struct TempFiles {
        std::vector<fs::path> paths;
        ~TempFiles() { for (const fs::path& p : paths) { std::error_code e; fs::remove(p, e); } }
    } temps{{modZip, linkZip, launcherTmp, fs::path(launcherTmp.string() + ".zip.part"),
             fs::path(launcherTmp.string() + ".zip.part.sha256"),
             fs::path(linkZip.string() + ".sha256")}};

    int warnings = 0;
    auto warn = [&](const std::string& s) { ++warnings; step("Warning: " + s, -1); };

    try {
        bool packed = (detectGameState(dataDir) == GameState::Packed);

        // 0. Catch what would otherwise fail halfway through: an unwritable
        //    folder, the game or launcher still running, too little disk space.
        step("Checking the game folder...", -1);
        if (!preflight(data, packed, backupPacked, backupUnpacked, message))
            return InstallResult::Failed;

        // 0a. Back up the still-packed copy (before unpacking), if requested.
        //     Only meaningful while the install is actually packed.
        if (packed && backupPacked) {
            fs::path dst = uniqueBackupPath(parent / "DATA-Backup-Packed");
            step("Backing up the packed copy to " + dst.filename().string() + "...", -1);
            if (!backupDataFolder(data, dst, message, step))
                return InstallResult::Failed;
        }

        // 1. Unpack + patch only if the game is still packed.
        if (packed) {
            step("Unpacking the game (this takes a minute)...", -1);
            std::string um;
            if (installFlow(dataDir, namelistPath, um, progress) == InstallResult::Failed) {
                message = "The game could not be unpacked: " + um + ".";
                return InstallResult::Failed;
            }
        }

        // 1b. Back up the unpacked (still-vanilla) copy before the mod goes in.
        if (backupUnpacked) {
            fs::path dst = uniqueBackupPath(parent / "DATA-Backup-Unpacked");
            step("Backing up the unpacked copy to " + dst.filename().string() + "...", -1);
            if (!backupDataFolder(data, dst, message, step))
                return InstallResult::Failed;
        }

        std::string err;
        bool network = false;   // was the last failed download a connection problem?

        // 2. Mod payload -> extracted into DATA. The zip is DATA-relative
        //    (loose chr/, map/, ... plus DSFix's DINPUT8.dll/DSfix.ini/dsfix/),
        //    so it must land next to DARKSOULS.exe, not the game root.
        step("Downloading the mod...", -1);
        if (!fetchZip(kModUrl, modZip, /*verifySha=*/false, progress, err, network)) {
            message = "The mod could not be downloaded: " + err + ". Nothing of the mod was installed. " +
                      downloadAdvice(network);
            return InstallResult::Failed;
        }
        step("Installing the mod...", -1);
        if (!unzipInto(modZip, dataDir, "The mod", message))
            return InstallResult::Failed;
        fs::remove(modZip, ec);
        // Record which mctde this is, for the launcher's version line and Update button. Not
        // fatal: without the file the launcher takes the install for 0.88.
        {
            std::ofstream marker(data / "mctde-version.txt", std::ios::trunc);
            marker << MCTDE_MOD_VERSION << "\n";
            if (!marker.good()) warn("could not write mctde-version.txt (the launcher may show mctde as out of date)");
        }

        // 3. mctde-Link -> DATA (checked against the release's SHA-256).
        step("Downloading mctde-Link...", -1);
        if (!fetchZip(kLinkUrl, linkZip, /*verifySha=*/true, progress, err, network)) {
            message = "mctde-Link could not be downloaded: " + err + ". The mod's files are in place, "
                      "but it won't run without mctde-Link. " + downloadAdvice(network);
            return InstallResult::Failed;
        }
        step("Installing mctde-Link...", -1);
        if (!unzipInto(linkZip, dataDir, "mctde-Link", message))
            return InstallResult::Failed;
        fs::remove(linkZip, ec);

        // 4. Windows launcher -> DATA, taken out of mctde-launcher-windows.zip.
        //    Installed on Linux too: it runs through Proton, and it's what
        //    mctde-Link's launcher guard reopens. Falls back to the bare
        //    mctde_launcher.exe asset older releases carried. Either way it is
        //    downloaded next to the real one and only swapped in once it is
        //    known to be a program, so a failed download never costs the player
        //    a launcher that was working.
        step("Downloading the launcher...", -1);
        {
            std::string zipErr, exeErr;
            const std::string zipFrom = std::string("    from ") + kLauncherZipUrl;
            bool zipNetwork = false, exeNetwork = false;
            bool got = withRetries(progress, zipErr, zipNetwork, [&](std::string& e, bool& transient) {
                step(zipFrom, 0);
                return fetchFromReleaseZip(kLauncherZipUrl, "mctde_launcher.exe", launcherTmp.string(), e,
                                           dlProgress(progress, zipFrom), &transient);
            });
            if (!got) {
                const std::string exeFrom = std::string("    from ") + kLauncherExeUrl;
                got = withRetries(progress, exeErr, exeNetwork, [&](std::string& e, bool& transient) {
                    step(exeFrom, 0);
                    return downloadUrl(kLauncherExeUrl, launcherTmp.string(), e,
                                       dlProgress(progress, exeFrom), &transient);
                });
            }
            if (!got) {
                message = "The launcher could not be downloaded: " + zipErr + ". " +
                          downloadAdvice(zipNetwork || exeNetwork);
                return InstallResult::Failed;
            }
            if (!looksLikeProgram(launcherTmp)) {
                message = "The launcher download was not a valid program. Click Install to try again.";
                return InstallResult::Failed;
            }
            std::string re;
            if (!replaceFile(launcherTmp, launcherExe, re)) {
                message = "mctde_launcher.exe could not be put in place: " + re +
                          ". Close the mctde launcher if it is open, then click Install again.";
                return InstallResult::Failed;
            }
        }
#ifndef _WIN32
        // 4b. Linux: the native launcher (mctde-launcher-linux.zip), next to the
        //     Windows one. Optional: if it can't be fetched, the Windows
        //     launcher above still works through Proton.
        {
            std::string lm;
            if (installLinuxLauncher(dataDir, lm, step)) {
                step(lm + ".", -1);
                // Steam's own Play button for this copy should open the native launcher,
                // not DARKSOULS.exe (whose launcher guard would reopen the Windows one).
                if (isSteamLibraryCopy(dataDir)) {
                    std::string sm;
                    bool ok = setSteamPlay(dataDir, sm);
                    step((ok ? sm : "Steam's Play button left unchanged: " + sm) + ".", -1);
                }
            }
            else step("Linux launcher skipped: " + lm + ". The Windows launcher will be used through Proton.", -1);
        }
#endif

        // 4c. DXVK (Vulkan) -> DATA. Windows only: drops d3d9_dxvk.dll + a default
        //     dxvk.conf and points mctde-Link at it (Vulkan on by default). A no-op on
        //     Linux/Proton (Proton has its own DXVK). Best-effort: a DXVK write problem
        //     shouldn't fail an otherwise-complete install.
        {
            std::string dm;
            if (deployDxvk(dataDir, dm, progress) == InstallResult::Failed)
                warn("could not deploy DXVK (" + dm + ").");
        }

        // 5. steam_appid.txt (exactly "480", Spacewar) so the game launches under
        //    the mod's Steam setup. Written last, into the DATA folder.
        {
            const fs::path appId = data / "steam_appid.txt";
            makeWritable(appId);
            std::ofstream sa(appId, std::ios::binary | std::ios::trunc);
            sa.write("480", 3);
            sa.close();
            if (sa.fail()) {
                message = "steam_appid.txt could not be written in the game folder, and the game "
                          "won't start under the mod without it. Check that the file isn't open in "
                          "another program, then click Install again.";
                return InstallResult::Failed;
            }
        }

        // 6. Apply display tweaks in the user's DarkSouls.ini (windowed mode +
        //    no in-game AA) so DSFix works cleanly. Best-effort: a locked or
        //    unwritable ini shouldn't fail an otherwise-complete install, so log it.
        {
#ifdef _WIN32
            std::string dm;
            if (ensureDisplayConfig(dm))
                step("Display: " + dm + ".", -1);
            else
                warn("could not apply display settings (" + dm + ").");
#endif
            // On Linux (native or Wine) the game runs in Steam's Proton prefix for
            // PTDE, which reads its own DarkSouls.ini: apply the same tweaks there.
            const std::vector<std::string> prefixes = protonGameLocalAppData();
#ifndef _WIN32
            if (prefixes.empty())
                step("Note: no Proton prefix for Dark Souls found yet. Launch the game once "
                     "through Steam, then run the installer again to set windowed mode / no AA "
                     "for DSFix (or set them in the game's options).", -1);
#endif
            for (const std::string& lad : prefixes) {
                std::string pm;
                if (ensureDisplayConfigIn(lad, pm))
                    step("Display (Proton prefix " + lad + "): " + pm + ".", -1);
                else
                    warn("could not apply display settings in " + lad + " (" + pm + ").");
            }
        }

        // 7. Only call it done if the install is really there.
        if (!verifyInstalled(data, message))
            return InstallResult::Failed;

        step("Done!", 100);
        message = warnings == 0 ? "Install complete."
                : "Install complete, with " + std::to_string(warnings) +
                  (warnings == 1 ? " warning" : " warnings") + " (see the log above).";
        return InstallResult::Done;
    } catch (const std::exception& e) {
        message = std::string("The install stopped on an unexpected error: ") + e.what() + ".";
        return InstallResult::Failed;
    } catch (...) {
        message = "The install stopped on an unexpected error.";
        return InstallResult::Failed;
    }
}

#ifdef _WIN32
// True when the Windows installer is itself running under Wine / Proton (Linux). ntdll
// exports wine_get_version only there. On Linux the game already renders on Vulkan via
// Proton's own DXVK, so bundling our Windows DXVK is redundant (and double-DXVK can glitch).
static bool runningUnderWine() {
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    return nt && GetProcAddress(nt, "wine_get_version") != nullptr;
}
#endif

InstallResult deployDxvk(const std::string& dataDir, std::string& message,
                         const InstallProgress& progress) {
#ifndef _WIN32
    // Native Linux build: never ship DXVK; Proton provides its own.
    (void)dataDir; (void)progress;
    message = "DXVK not deployed on Linux (Proton provides its own DXVK)";
    return InstallResult::Done;
#else
    auto step = [&](const std::string& s, int pct) { if (progress) progress(s, pct); };
    fs::path data(dataDir);
    std::error_code ec;
    if (!fs::exists(data, ec)) {
        message = "DATA folder not found: " + dataDir;
        return InstallResult::Failed;
    }

    // Windows installer running under Wine/Proton: same as native Linux -- skip DXVK.
    if (runningUnderWine()) {
        message = "skipped DXVK (running under Wine/Proton; Proton provides its own DXVK)";
        step("DXVK: skipped on Linux/Proton (Proton has its own DXVK).", -1);
        return InstallResult::Done;
    }

    // 1. DXVK's 32-bit d3d9, dropped as d3d9_dxvk.dll (never as d3d9.dll -- that's
    //    mctde-Link's slot). Always refreshed to the build we ship.
    const uint8_t* dll = nullptr; size_t dllLen = 0;
    if (!dxvkDllBytes(&dll, &dllLen) || dllLen == 0) {
        message = "embedded DXVK payload missing (built without dxvk_assets.res?)";
        return InstallResult::Failed;
    }
    fs::path dllPath = data / "d3d9_dxvk.dll";
    {
        std::ofstream o(dllPath, std::ios::binary | std::ios::trunc);
        if (!o) { message = "cannot write " + dllPath.string(); return InstallResult::Failed; }
        o.write(reinterpret_cast<const char*>(dll), (std::streamsize)dllLen);
        if (!o)  { message = "write failed for " + dllPath.string(); return InstallResult::Failed; }
    }
    step("DXVK: wrote d3d9_dxvk.dll (" + std::to_string(dllLen / 1024) + " KB).", -1);

    // 2. dxvk.conf -- only if the player doesn't already have one, so a tuned conf is
    //    never clobbered (same best-effort spirit as the DarkSouls.ini tweaks).
    fs::path confPath = data / "dxvk.conf";
    if (!fs::exists(confPath, ec)) {
        const uint8_t* cf = nullptr; size_t cfLen = 0;
        if (dxvkConfBytes(&cf, &cfLen) && cfLen) {
            std::ofstream o(confPath, std::ios::binary | std::ios::trunc);
            if (o) o.write(reinterpret_cast<const char*>(cf), (std::streamsize)cfLen);
        }
        step("DXVK: wrote default dxvk.conf.", -1);
    } else {
        step("DXVK: kept the existing dxvk.conf.", -1);
    }

    // 3. Point mctde-Link at DXVK so a fresh install runs on Vulkan by default. An
    //    absolute path into this DATA folder is correct on any machine. The launcher's
    //    Vulkan tab flips this key off/on later. Best-effort.
    fs::path ini = data / "mctde-link.ini";
    std::wstring wIni = ini.wstring();
    std::wstring wDll = dllPath.wstring();
    if (WritePrivateProfileStringW(L"Compatibility", L"RealD3D9Path", wDll.c_str(), wIni.c_str()))
        step("DXVK: enabled Vulkan (RealD3D9Path set in mctde-link.ini).", -1);
    else
        step("DXVK: note - could not set RealD3D9Path (enable it from the launcher).", -1);

    message = "DXVK deployed (Vulkan on by default).";
    return InstallResult::Done;
#endif
}

InstallResult restoreFromBackup(const std::string& backupDir,
                                const std::string& dataDir,
                                std::string& message,
                                const InstallProgress& progress) {
    fs::path backup(backupDir), data(dataDir);
    std::error_code ec;

    if (!fs::exists(backup / "DARKSOULS.exe", ec)) {
        message = "that backup has no DARKSOULS.exe: " + backupDir;
        return InstallResult::Failed;
    }
    if (fs::weakly_canonical(backup, ec) == fs::weakly_canonical(data, ec)) {
        message = "backup and DATA are the same folder";
        return InstallResult::Failed;
    }

    auto step = [&](const std::string& s, int pct) { if (progress) progress(s, pct); };

    try {
        fs::path parent = data.parent_path();

        // 1. Move the live DATA aside with a fast same-volume rename. It is only
        //    deleted once the copy below fully succeeds, so a mid-copy failure
        //    can be rolled back to the original.
        fs::path aside;
        bool haveData = fs::exists(data, ec);
        if (haveData) {
            aside = uniqueBackupPath(parent / "DATA (replaced by restore)");
            fs::rename(data, aside, ec);
            if (ec) {
                message = "The current DATA folder could not be moved aside: " + ec.message() +
                          ". Close the game, its launcher and any Explorer window open inside DATA, then try again.";
                return InstallResult::Failed;
            }
        }

        // 2. Copy the backup into place as the new DATA.
        step("Reading " + backup.filename().string() + "...", -1);
        std::string failMsg;
        size_t done = copyTree(backup, data, step, failMsg);

        if (!failMsg.empty()) {
            // Roll back: discard the partial copy and put the original DATA back.
            fs::remove_all(data, ec);
            message = "The restore failed: " + failMsg + ".";
            if (haveData) {
                fs::rename(aside, data, ec);
                message += ec ? " Your previous DATA folder could not be moved back either: it is now named \"" +
                                aside.filename().string() + "\". Rename it back to DATA by hand."
                              : " Your previous DATA folder was put back unchanged.";
            }
            return InstallResult::Failed;
        }

        // 3. Success: drop the now-stale pre-restore copy.
        if (haveData) fs::remove_all(aside, ec);

        step("Restore complete.", 100);
        message = "Restored " + std::to_string(done) + " files from " + backup.filename().string() + ".";
        return InstallResult::Done;
    } catch (const std::exception& e) {
        message = std::string("The restore stopped on an unexpected error: ") + e.what() + ".";
        return InstallResult::Failed;
    } catch (...) {
        message = "The restore stopped on an unexpected error.";
        return InstallResult::Failed;
    }
}

} // namespace mctde
