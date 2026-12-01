#include "Updater.h"

#include "../utils/HttpClient.h"
#include "../utils/Logger.h"
#include "../utils/Paths.h"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

extern "C"
{
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <dirent.h>
#include <ftw.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#ifndef RETROCAPTURE_VERSION
#define RETROCAPTURE_VERSION "0.0.0-dev"
#endif

namespace
{
    const char *kLatestApi =
        "https://api.github.com/repos/geldoronie/RetroCapture/releases/latest";
    const char *kReleasesPage =
        "https://github.com/geldoronie/RetroCapture/releases/latest";

    // Suffix of this platform's asset: RetroCapture-<tag><suffix>.
    const char *assetSuffix()
    {
#if defined(_WIN32)
        return "-windows-x86_64-Setup.exe";
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
        return "-macos-arm64.tar.gz";
#else
        return "-macos-x86_64.tar.gz";
#endif
#elif defined(__linux__) && defined(__x86_64__)
        return "-linux-x86_64.AppImage";
#elif defined(__linux__) && defined(__aarch64__)
        return "-linux-arm64v8.tar.gz";
#elif defined(__linux__) && defined(__arm__)
        return "-linux-arm32v7.tar.gz";
#else
        return "";
#endif
    }

    std::string parentDir(const std::string &p)
    {
        size_t end = p.size();
        while (end > 1 && (p[end - 1] == '/' || p[end - 1] == '\\')) --end;
        const size_t pos = p.find_last_of("/\\", end - 1);
        if (pos == std::string::npos) return ".";
        if (pos == 0) return p.substr(0, 1);
        return p.substr(0, pos);
    }

    std::string baseName(const std::string &p)
    {
        size_t end = p.size();
        while (end > 1 && (p[end - 1] == '/' || p[end - 1] == '\\')) --end;
        const size_t pos = p.find_last_of("/\\", end - 1);
        return p.substr(pos == std::string::npos ? 0 : pos + 1,
                        end - (pos == std::string::npos ? 0 : pos + 1));
    }

#ifndef _WIN32
    bool endsWith(const std::string &s, const std::string &suffix)
    {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }
#endif

#ifdef _WIN32
    std::wstring widen(const std::string &s)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? static_cast<size_t>(n) : 0, L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
        if (!w.empty()) w.pop_back();
        return w;
    }

    FILE *openRead(const std::string &p) { return _wfopen(widen(p).c_str(), L"rb"); }
    bool fileExists(const std::string &p)
    {
        const DWORD a = GetFileAttributesW(widen(p).c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }
    void removeFile(const std::string &p) { DeleteFileW(widen(p).c_str()); }
    bool moveReplace(const std::string &from, const std::string &to)
    {
        return MoveFileExW(widen(from).c_str(), widen(to).c_str(),
                           MOVEFILE_REPLACE_EXISTING) != 0;
    }
#else
    FILE *openRead(const std::string &p) { return std::fopen(p.c_str(), "rb"); }
    bool fileExists(const std::string &p)
    {
        struct stat st{};
        return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    }
    bool dirExists(const std::string &p)
    {
        struct stat st{};
        return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    void removeFile(const std::string &p) { ::unlink(p.c_str()); }
    bool moveReplace(const std::string &from, const std::string &to)
    {
        return ::rename(from.c_str(), to.c_str()) == 0;
    }
    bool writable(const std::string &p) { return ::access(p.c_str(), W_OK) == 0; }

    // Deletes a folder tree the updater itself created or set aside.
    // Refuses any path that isn't one of the updater's own names.
    bool removeOwnTree(const std::string &p)
    {
        if (!endsWith(p, "/.retrocapture-update") && !endsWith(p, ".previous"))
        {
            LOG_ERROR("Updater: refusing to delete " + p);
            return false;
        }
        if (!dirExists(p)) return true;
        return ::nftw(p.c_str(),
                      [](const char *path, const struct stat *, int, struct FTW *) {
                          return ::remove(path);
                      },
                      16, FTW_DEPTH | FTW_PHYS) == 0;
    }

    // Runs a program from PATH with the given arguments; returns its exit
    // code, or -1 if it couldn't start.
    int runAndWait(const std::vector<std::string> &args)
    {
        std::vector<char *> argv;
        for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        pid_t pid = 0;
        if (posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0)
            return -1;
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
#endif

    std::string sha256OfFile(const std::string &path)
    {
        FILE *fp = openRead(path);
        if (!fp) return {};
        struct AVSHA *ctx = av_sha_alloc();
        if (!ctx) { std::fclose(fp); return {}; }
        av_sha_init(ctx, 256);
        std::vector<uint8_t> buf(256 * 1024);
        for (;;)
        {
            const size_t n = std::fread(buf.data(), 1, buf.size(), fp);
            if (n == 0) break;
            av_sha_update(ctx, buf.data(), static_cast<unsigned int>(n));
        }
        std::fclose(fp);
        std::array<uint8_t, 32> digest{};
        av_sha_final(ctx, digest.data());
        av_free(ctx);
        static const char kHex[] = "0123456789abcdef";
        std::string out(64, '0');
        for (size_t i = 0; i < digest.size(); ++i)
        {
            out[i * 2]     = kHex[digest[i] >> 4];
            out[i * 2 + 1] = kHex[digest[i] & 0xF];
        }
        return out;
    }

    std::string readSmallFile(const std::string &path)
    {
        FILE *fp = openRead(path);
        if (!fp) return {};
        std::string s;
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0 && s.size() < 1024 * 1024)
            s.append(buf, n);
        std::fclose(fp);
        return s;
    }

    // How this copy of RetroCapture can be replaced. `root` is what gets
    // swapped: the NSIS install folder, the AppImage file, the .app bundle
    // or the tarball folder.
    Updater::InstallKind detectInstall(std::string &root, std::string &reason)
    {
        const std::string exeDir = Paths::getExecutableDir();
#if defined(_WIN32)
        const std::string installRoot = parentDir(exeDir);
        if (baseName(exeDir) == "bin" && fileExists(installRoot + "\\Uninstall.exe"))
        {
            root = installRoot;
            return Updater::InstallKind::WindowsInstaller;
        }
        reason = "not an installed copy (no Uninstall.exe next to bin\\)";
        return Updater::InstallKind::Manual;
#elif defined(__APPLE__)
        if (exeDir.find("/AppTranslocation/") != std::string::npos)
        {
            reason = "macOS is running RetroCapture from a temporary copy; "
                     "move RetroCapture.app to Applications first";
            return Updater::InstallKind::Manual;
        }
        const std::string bundle = parentDir(parentDir(exeDir));
        if (!endsWith(exeDir, "/Contents/MacOS") || !endsWith(bundle, ".app"))
        {
            reason = "not running from an .app bundle";
            return Updater::InstallKind::Manual;
        }
        if (!writable(bundle) || !writable(parentDir(bundle)))
        {
            reason = "no write permission on " + parentDir(bundle);
            return Updater::InstallKind::Manual;
        }
        root = bundle;
        return Updater::InstallKind::MacBundle;
#elif defined(__linux__) && defined(__x86_64__)
        const char *appimage = std::getenv("APPIMAGE");
        if (!appimage || !*appimage)
        {
            reason = "not running as an AppImage";
            return Updater::InstallKind::Manual;
        }
        if (!writable(appimage) || !writable(parentDir(appimage)))
        {
            reason = std::string("no write permission on ") + appimage;
            return Updater::InstallKind::Manual;
        }
        root = appimage;
        return Updater::InstallKind::AppImage;
#elif defined(__linux__)
        // The release tarball: retrocapture, LICENSE, README.md, shaders/.
        if (!fileExists(exeDir + "/LICENSE") || !fileExists(exeDir + "/README.md") ||
            !dirExists(exeDir + "/shaders"))
        {
            reason = "not running from the release tarball folder";
            return Updater::InstallKind::Manual;
        }
        if (!writable(exeDir) || !writable(parentDir(exeDir)))
        {
            reason = "no write permission on " + parentDir(exeDir);
            return Updater::InstallKind::Manual;
        }
        root = exeDir;
        return Updater::InstallKind::LinuxTarball;
#else
        (void)exeDir;
        reason = "unsupported platform";
        return Updater::InstallKind::Manual;
#endif
    }

#ifdef _WIN32
    std::string base64(const std::string &in)
    {
        static const char t[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        size_t i = 0;
        for (; i + 2 < in.size(); i += 3)
        {
            const unsigned v = (static_cast<unsigned char>(in[i]) << 16) |
                               (static_cast<unsigned char>(in[i + 1]) << 8) |
                               static_cast<unsigned char>(in[i + 2]);
            out += t[(v >> 18) & 63]; out += t[(v >> 12) & 63];
            out += t[(v >> 6) & 63];  out += t[v & 63];
        }
        if (i < in.size())
        {
            unsigned v = static_cast<unsigned char>(in[i]) << 16;
            if (i + 1 < in.size()) v |= static_cast<unsigned char>(in[i + 1]) << 8;
            out += t[(v >> 18) & 63]; out += t[(v >> 12) & 63];
            out += (i + 1 < in.size()) ? t[(v >> 6) & 63] : '=';
            out += '=';
        }
        return out;
    }

    // PowerShell single-quoted string literal.
    std::wstring psQuote(const std::wstring &s)
    {
        std::wstring out = L"'";
        for (wchar_t c : s)
        {
            if (c == L'\'') out += L"''";
            else out += c;
        }
        return out + L"'";
    }
#endif
} // namespace

// ─────────────────────────────────────────────────────────────────────

Updater &Updater::instance()
{
    static Updater u;
    return u;
}

Updater::Updater()
{
    m_snap.currentVersion = currentVersion();
    m_snap.kind = detectInstall(m_installRoot, m_snap.manualReason);
    m_snap.releaseUrl = kReleasesPage;
}

Updater::~Updater() { shutdown(); }

std::string Updater::currentVersion()
{
    const char *pretend = std::getenv("RETROCAPTURE_UPDATER_PRETEND_VERSION");
    if (pretend && *pretend) return pretend;
    return RETROCAPTURE_VERSION;
}

int Updater::compareVersions(const std::string &a, const std::string &b)
{
    auto parts = [](const std::string &s) {
        std::vector<long> v;
        size_t i = 0;
        while (i < s.size())
        {
            if (std::isdigit(static_cast<unsigned char>(s[i])))
            {
                long n = 0;
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
                    n = n * 10 + (s[i++] - '0');
                v.push_back(n);
            }
            else
            {
                ++i;
            }
        }
        return v;
    };
    const std::vector<long> va = parts(a), vb = parts(b);
    const size_t n = va.size() > vb.size() ? va.size() : vb.size();
    for (size_t i = 0; i < n; ++i)
    {
        const long x = i < va.size() ? va[i] : 0;
        const long y = i < vb.size() ? vb[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

Updater::Snapshot Updater::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snap;
}

void Updater::setQuitHandler(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_quit = std::move(fn);
}

void Updater::fail(const std::string &err)
{
    LOG_ERROR("Updater: " + err);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snap.state = State::Failed;
    m_snap.error = err;
}

void Updater::runWorker(std::function<void()> job)
{
    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true)) return;
    if (m_worker.joinable()) m_worker.join();
    m_cancel.store(false);
    m_worker = std::thread([this, job]() {
        job();
        m_busy.store(false);
    });
}

void Updater::checkAsync(bool userInitiated)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Never throw away a download in progress or a staged package.
        if (m_snap.state == State::Downloading || m_snap.state == State::Ready) return;
    }
    runWorker([this, userInitiated]() { doCheck(userInitiated); });
}

void Updater::downloadAsync()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_snap.state != State::Available && m_snap.state != State::Failed) return;
        if (m_snap.kind == InstallKind::Manual || m_assetUrl.empty()) return;
    }
    runWorker([this]() { doDownload(); });
}

void Updater::cancel() { m_cancel.store(true); }

void Updater::shutdown()
{
    m_cancel.store(true);
    if (m_worker.joinable()) m_worker.join();
}

void Updater::doCheck(bool userInitiated)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snap.state = State::Checking;
        m_snap.userInitiated = userInitiated;
        m_snap.error.clear();
    }

    std::string tag, body, htmlUrl, assetUrl, sumsUrl;
    const std::string suffix = assetSuffix();

    HttpClient::Options opts;
    opts.recvTimeoutMs = 10000;
    opts.accept = "application/vnd.github+json";
    const HttpClient::Response r =
        HttpClient::send(HttpClient::Method::GET, kLatestApi, "", opts);
    if (r.ok && r.statusCode == 200)
    {
        try
        {
            const nlohmann::json j = nlohmann::json::parse(r.body);
            // Fields can be null (a release without notes); read strings only.
            auto str = [](const nlohmann::json &o, const char *k) {
                return o.contains(k) && o[k].is_string() ? o[k].get<std::string>() : std::string();
            };
            tag     = str(j, "tag_name");
            body    = str(j, "body");
            htmlUrl = str(j, "html_url");
            const std::string assetName = "RetroCapture-" + tag + suffix;
            if (j.contains("assets") && j["assets"].is_array())
            {
                for (const auto &a : j["assets"])
                {
                    const std::string name = str(a, "name");
                    const std::string url  = str(a, "browser_download_url");
                    if (name == assetName) assetUrl = url;
                    if (name == "SHA256SUMS") sumsUrl = url;
                }
            }
        }
        catch (const std::exception &e)
        {
            LOG_WARN(std::string("Updater: bad response from the GitHub API: ") + e.what());
            tag.clear();
        }
    }
    else
    {
        LOG_WARN("Updater: GitHub API unavailable (" +
                 (r.ok ? "HTTP " + std::to_string(r.statusCode) : r.error) +
                 "), using the releases page");
    }

    // Fallback: the API allows 60 requests an hour per IP, which users
    // behind a shared (CGNAT) address can run out of. The releases page
    // isn't limited that way: /releases/latest redirects to the latest
    // tag, and the asset names follow from it. No release notes then.
    if (tag.empty())
    {
        HttpClient::Options web;
        web.recvTimeoutMs = 10000;
        web.accept = "text/html";
        const HttpClient::Response w =
            HttpClient::send(HttpClient::Method::GET, kReleasesPage, "", web);
        const std::string marker = "/releases/tag/";
        const size_t at = w.location.find(marker);
        if (!w.ok || at == std::string::npos)
        {
            fail(!w.ok ? "could not reach GitHub: " + w.error
                       : "GitHub answered HTTP " + std::to_string(w.statusCode));
            return;
        }
        tag = w.location.substr(at + marker.size());
        const size_t end = tag.find_first_of("?#/");
        if (end != std::string::npos) tag.resize(end);
        htmlUrl = w.location;
        body.clear();
        const std::string base =
            "https://github.com/geldoronie/RetroCapture/releases/download/" + tag + "/";
        if (!suffix.empty()) assetUrl = base + "RetroCapture-" + tag + suffix;
        sumsUrl = base + "SHA256SUMS";
    }
    if (tag.empty())
    {
        fail("GitHub returned no release tag");
        return;
    }
    const std::string assetName = "RetroCapture-" + tag + suffix;

    const bool newer = compareVersions(tag, currentVersion()) > 0;
    LOG_INFO("Updater: latest release " + tag + ", running " + currentVersion() +
             (newer ? " (update available)" : " (up to date)"));

    std::lock_guard<std::mutex> lock(m_mutex);
    m_snap.latestTag    = tag;
    m_snap.releaseNotes = body;
    if (!htmlUrl.empty()) m_snap.releaseUrl = htmlUrl;
    m_assetName = assetName;
    m_assetUrl  = assetUrl;
    m_sumsUrl   = sumsUrl;
    if (newer && m_snap.kind != InstallKind::Manual && (assetUrl.empty() || sumsUrl.empty()))
    {
        m_snap.kind = InstallKind::Manual;
        m_snap.manualReason = "the release has no " + assetName + " or SHA256SUMS";
    }
    m_snap.state = newer ? State::Available : State::UpToDate;
}

void Updater::doDownload()
{
    std::string assetUrl, sumsUrl, assetName, root;
    InstallKind kind;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snap.state = State::Downloading;
        m_snap.error.clear();
        m_snap.bytesDone = m_snap.bytesTotal = 0;
        assetUrl  = m_assetUrl;
        sumsUrl   = m_sumsUrl;
        assetName = m_assetName;
        root      = m_installRoot;
        kind      = m_snap.kind;
    }

    // Where the download lands. The AppImage is written next to the
    // running one so the final rename stays on one filesystem.
    const std::string cache = Paths::getCacheDir();
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    const std::string sumsPath = cache + sep + "update-SHA256SUMS";
    std::string partPath = cache + sep + assetName + ".part";
    if (kind == InstallKind::AppImage)
        partPath = parentDir(root) + "/.retrocapture-update.AppImage.part";

    HttpClient::Options opts;
    opts.recvTimeoutMs = 15000;
    opts.accept = "application/octet-stream";

    // 1. SHA256SUMS → expected hash of our asset.
    const HttpClient::DownloadResult sr = HttpClient::download(sumsUrl, sumsPath, opts, nullptr);
    std::string expected;
    if (sr.ok)
    {
        std::istringstream in(readSmallFile(sumsPath));
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string hash, name;
            std::istringstream ls(line);
            ls >> hash >> name;
            if (!name.empty() && name[0] == '*') name.erase(0, 1);
            if (name == assetName && hash.size() == 64) expected = hash;
        }
    }
    removeFile(sumsPath);
    if (!sr.ok)
    {
        fail("could not download SHA256SUMS: " + sr.error);
        return;
    }
    if (expected.empty())
    {
        fail("SHA256SUMS has no entry for " + assetName);
        return;
    }
    for (char &c : expected) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    // 2. The package.
    LOG_INFO("Updater: downloading " + assetUrl);
    const HttpClient::DownloadResult dr = HttpClient::download(
        assetUrl, partPath, opts, [this](uint64_t done, uint64_t total) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_snap.bytesDone  = done;
            m_snap.bytesTotal = total;
            return !m_cancel.load();
        });
    if (!dr.ok)
    {
        removeFile(partPath);
        if (m_cancel.load())
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_snap.state = State::Available;
            return;
        }
        fail("download failed: " + dr.error);
        return;
    }

    // 3. Verify.
    const std::string actual = sha256OfFile(partPath);
    if (actual != expected)
    {
        removeFile(partPath);
        fail("checksum mismatch for " + assetName + " (expected " + expected +
             ", got " + actual + "); nothing was installed");
        return;
    }
    LOG_INFO("Updater: " + assetName + " verified (sha256 " + actual + ")");

    // 4. Stage.
    std::string staged;
#ifdef _WIN32
    staged = cache + sep + assetName;
    if (!moveReplace(partPath, staged))
    {
        removeFile(partPath);
        fail("could not move the installer into " + cache);
        return;
    }
#else
    if (kind == InstallKind::AppImage)
    {
        staged = parentDir(root) + "/.retrocapture-update.AppImage";
        ::chmod(partPath.c_str(), 0755);
        if (!moveReplace(partPath, staged))
        {
            removeFile(partPath);
            fail("could not stage the AppImage next to " + root);
            return;
        }
    }
    else
    {
        // Tarball: extract next to the install so the final swap is a
        // rename on the same filesystem.
        const std::string stageDir = parentDir(root) + "/.retrocapture-update";
        removeOwnTree(stageDir);
        if (::mkdir(stageDir.c_str(), 0755) != 0)
        {
            removeFile(partPath);
            fail("could not create " + stageDir);
            return;
        }
        const int rc = runAndWait({"tar", "-xzf", partPath, "-C", stageDir});
        removeFile(partPath);
        if (rc != 0)
        {
            removeOwnTree(stageDir);
            fail("could not extract the update (tar exit " + std::to_string(rc) + ")");
            return;
        }
        // The tarball holds a single top-level folder.
        std::string top;
        int count = 0;
        if (DIR *d = ::opendir(stageDir.c_str()))
        {
            while (struct dirent *e = ::readdir(d))
            {
                const std::string n = e->d_name;
                if (n == "." || n == "..") continue;
                top = stageDir + "/" + n;
                ++count;
            }
            ::closedir(d);
        }
        const std::string exe = kind == InstallKind::MacBundle
                                    ? top + "/Contents/MacOS/retrocapture"
                                    : top + "/retrocapture";
        if (count != 1 || !fileExists(exe))
        {
            removeOwnTree(stageDir);
            fail("the update package has an unexpected layout");
            return;
        }
        staged = top;
    }
#endif

    std::lock_guard<std::mutex> lock(m_mutex);
    m_stagedPath = staged;
    m_snap.state = State::Ready;
    LOG_INFO("Updater: " + m_snap.latestTag + " is ready, installs on restart");
}

void Updater::requestInstallAndRestart()
{
    std::function<void()> quit;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_snap.state != State::Ready) return;
        quit = m_quit;
    }
    m_applyOnExit.store(true);
    if (quit) quit();
}

void Updater::openReleasePage() const
{
    const std::string url = snapshot().releaseUrl;
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#ifdef __APPLE__
    const char *opener = "open";
#else
    const char *opener = "xdg-open";
#endif
    std::vector<char *> argv = {const_cast<char *>(opener), const_cast<char *>(url.c_str()),
                                nullptr};
    pid_t pid = 0;
    if (posix_spawnp(&pid, opener, nullptr, nullptr, argv.data(), environ) == 0)
    {
        // Reap it off the UI thread; xdg-open returns quickly.
        std::thread([pid]() { int st = 0; ::waitpid(pid, &st, 0); }).detach();
    }
#endif
}

void Updater::finishOnExit(int argc, char **argv, bool relaunch)
{
    if (!m_applyOnExit.load()) return;
    shutdown();

    std::string staged, root, tag;
    InstallKind kind;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        staged = m_stagedPath;
        root   = m_installRoot;
        kind   = m_snap.kind;
        tag    = m_snap.latestTag;
    }
    if (staged.empty() || root.empty()) return;
    LOG_INFO("Updater: installing " + tag);

#ifdef _WIN32
    (void)argc; (void)argv; (void)kind;
    // The installer can't replace files while we run, and it needs admin
    // rights for Program Files. A hidden, non-elevated PowerShell waits
    // for this process to exit, runs Setup.exe silently and elevated
    // (UAC), then starts RetroCapture again without elevation. If UAC is
    // refused, the old version simply starts again.
    const std::wstring exe = widen(root + "\\bin\\retrocapture.exe");
    std::wstring script =
        L"$ErrorActionPreference='SilentlyContinue';"
        L"Wait-Process -Id " + std::to_wstring(GetCurrentProcessId()) + L" -Timeout 120;"
        L"$p=Start-Process -FilePath " + psQuote(widen(staged)) +
        L" -ArgumentList " + psQuote(L"/S /D=" + widen(root)) +
        L" -Verb RunAs -Wait -PassThru;"
        L"if($p -and $p.ExitCode -eq 0){Remove-Item -LiteralPath " + psQuote(widen(staged)) + L"};";
    if (relaunch) script += L"Start-Process -FilePath " + psQuote(exe);
    // -EncodedCommand takes base64 of the UTF-16LE script.
    std::string utf16(reinterpret_cast<const char *>(script.data()),
                      script.size() * sizeof(wchar_t));
    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass "
                       L"-WindowStyle Hidden -EncodedCommand " + widen(base64(utf16));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi))
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        LOG_INFO("Updater: installer will run after RetroCapture exits");
    }
    else
    {
        LOG_ERROR("Updater: could not start the install helper (error " +
                  std::to_string(GetLastError()) + ")");
    }
    return;
#else
    std::string newExe;
    if (kind == InstallKind::AppImage)
    {
        if (!moveReplace(staged, root))
        {
            LOG_ERROR("Updater: could not replace " + root + ": " + std::strerror(errno));
            return;
        }
        newExe = root;

        // We run inside the old AppImage's mount with its AppRun
        // environment; drop its library path so the new AppRun starts
        // from a clean one, and go back to the user's working folder.
        const char *appdir = std::getenv("APPDIR");
        const char *ldPath = std::getenv("LD_LIBRARY_PATH");
        if (appdir && *appdir && ldPath)
        {
            std::string kept, entry;
            std::istringstream ss(ldPath);
            while (std::getline(ss, entry, ':'))
            {
                if (entry.empty() || entry.compare(0, std::strlen(appdir), appdir) == 0) continue;
                if (!kept.empty()) kept += ':';
                kept += entry;
            }
            if (kept.empty()) ::unsetenv("LD_LIBRARY_PATH");
            else ::setenv("LD_LIBRARY_PATH", kept.c_str(), 1);
        }
        if (const char *owd = std::getenv("OWD"))
        {
            if (::chdir(owd) != 0) { /* keep the current folder */ }
        }
    }
    else
    {
        const std::string previous = root + ".previous";
        if (!removeOwnTree(previous))
        {
            LOG_ERROR("Updater: could not clear " + previous);
            return;
        }
        if (::rename(root.c_str(), previous.c_str()) != 0)
        {
            LOG_ERROR("Updater: could not move " + root + " aside: " + std::strerror(errno));
            return;
        }
        if (::rename(staged.c_str(), root.c_str()) != 0)
        {
            LOG_ERROR("Updater: could not move the new version into place: " +
                      std::string(std::strerror(errno)));
            ::rename(previous.c_str(), root.c_str());
            return;
        }
        ::rmdir((parentDir(root) + "/.retrocapture-update").c_str());
        // A .app holds nothing of the user's; the ARM folder may hold
        // custom shaders, so it stays as "<folder>.previous".
        if (kind == InstallKind::MacBundle) removeOwnTree(previous);
        else LOG_INFO("Updater: the previous version was kept in " + previous);
        newExe = kind == InstallKind::MacBundle ? root + "/Contents/MacOS/retrocapture"
                                                : root + "/retrocapture";
    }

    if (!relaunch)
    {
        LOG_INFO("Updater: " + tag + " installed; start " + newExe + " to use it");
        return;
    }
    LOG_INFO("Updater: " + tag + " installed, restarting");

    // Don't hand our sockets (web portal, streaming) to the new process:
    // it must be able to bind the same ports.
    long maxFd = ::sysconf(_SC_OPEN_MAX);
    if (maxFd < 0 || maxFd > 65536) maxFd = 65536;
    for (int fd = 3; fd < maxFd; ++fd) ::close(fd);

    std::vector<char *> args;
    args.push_back(const_cast<char *>(newExe.c_str()));
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);
    ::execv(newExe.c_str(), args.data());
    // Only reached when exec fails; the update is installed, the user just
    // has to start it by hand.
    std::fprintf(stderr, "RetroCapture: updated to %s, please start it again (%s)\n",
                 tag.c_str(), std::strerror(errno));
#endif
}

void Updater::waitIdle() const
{
    while (m_busy.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

int Updater::runCli()
{
    checkAsync(true);
    waitIdle();
    Snapshot s = snapshot();
    std::printf("Installed: %s\n", s.currentVersion.c_str());
    if (s.state == State::Failed)
    {
        std::fprintf(stderr, "update: %s\n", s.error.c_str());
        return 1;
    }
    if (s.state == State::UpToDate)
    {
        std::printf("Up to date (latest release: %s)\n", s.latestTag.c_str());
        return 0;
    }
    std::printf("Available: %s\n", s.latestTag.c_str());
    if (s.kind == InstallKind::Manual)
    {
        std::fprintf(stderr, "update: can't install automatically (%s); download it from %s\n",
                     s.manualReason.c_str(), s.releaseUrl.c_str());
        return 2;
    }

    downloadAsync();
    // Let the worker leave the Available state before polling.
    for (int i = 0; i < 50 && snapshot().state == State::Available; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    int lastPct = -1;
    while (m_busy.load())
    {
        s = snapshot();
        if (s.bytesTotal)
        {
            const int pct = static_cast<int>(s.bytesDone * 100 / s.bytesTotal);
            if (pct / 10 != lastPct / 10)
            {
                std::printf("  %d%%\n", pct);
                std::fflush(stdout);
                lastPct = pct;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    s = snapshot();
    if (s.state != State::Ready)
    {
        std::fprintf(stderr, "update: %s\n", s.error.c_str());
        return 1;
    }
    std::printf("Downloaded and verified (SHA256SUMS). Installing...\n");
    m_applyOnExit.store(true);
    finishOnExit(0, nullptr, /*relaunch=*/false);
#ifdef _WIN32
    std::printf("The installer runs once this command exits (Windows asks for permission).\n");
#else
    std::printf("Done. Start RetroCapture again to use %s.\n", s.latestTag.c_str());
#endif
    return 0;
}
