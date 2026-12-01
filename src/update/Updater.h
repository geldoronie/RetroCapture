#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

/**
 * @brief In-app updater: finds the newest GitHub release, downloads this
 *        platform's package, checks it against the release's SHA256SUMS
 *        and installs it when the user restarts.
 *
 * How each platform installs:
 *   - Windows (NSIS install, <root>\bin\retrocapture.exe + Uninstall.exe):
 *     after RetroCapture exits, a hidden PowerShell runs the new Setup.exe
 *     silently into the same folder (one UAC prompt) and starts the app.
 *   - Linux x86_64 AppImage: the new AppImage replaces the file at
 *     $APPIMAGE (same path, so shortcuts keep working) and is relaunched.
 *   - macOS .app and the Linux ARM tarballs: the tarball is extracted next
 *     to the install; on restart the folders are swapped. The previous
 *     ARM folder is kept as "<folder>.previous" in case it held custom
 *     shaders; the previous .app is removed.
 *   - Anything else (dev build, system package, read-only folder, macOS
 *     App Translocation): Manual, the UI only links to the release page.
 *
 * All network and disk work runs on one worker thread. The UI polls
 * snapshot() every frame.
 */
class Updater
{
public:
    enum class State
    {
        Idle,
        Checking,
        UpToDate,
        Available,
        Downloading,
        Ready,        // package verified and staged, install on restart
        Failed,
    };

    enum class InstallKind
    {
        Manual,
        AppImage,
        WindowsInstaller,
        MacBundle,
        LinuxTarball,
    };

    struct Snapshot
    {
        State       state = State::Idle;
        InstallKind kind  = InstallKind::Manual;
        std::string currentVersion;
        std::string latestTag;       // e.g. "0.10.2-alpha"
        std::string releaseNotes;    // release body (Markdown)
        std::string releaseUrl;
        std::string manualReason;    // why kind == Manual (English, for logs/UI)
        std::string error;
        uint64_t    bytesDone  = 0;
        uint64_t    bytesTotal = 0;
        bool        userInitiated = false;
    };

    static Updater &instance();

    /// Query GitHub for the latest release. No-op while busy.
    void checkAsync(bool userInitiated);
    /// Download, verify and stage the package. Needs State::Available and
    /// an installable kind.
    void downloadAsync();
    /// Abort a running download.
    void cancel();
    /// State::Ready only: mark the update to be applied at exit, then ask
    /// the application to quit; finishOnExit() installs and relaunches.
    void requestInstallAndRestart();

    Snapshot snapshot() const;

    /// Called by Application so the updater can close the app.
    void setQuitHandler(std::function<void()> fn);

    /// Open the release page in the default browser.
    void openReleasePage() const;

    /// Call from main() after Application::shutdown(). Applies a staged
    /// update the user confirmed and relaunches; returns normally when
    /// there is nothing to do (and on Windows, where the helper finishes
    /// the job after this process exits). On Linux/macOS a successful
    /// relaunch never returns.
    void finishOnExit(int argc, char **argv, bool relaunch = true);

    /// `retrocapture --update`: check, download, verify and install
    /// without the GUI (headless Raspberry Pi setups, scripts). Doesn't
    /// relaunch. Returns the process exit code.
    int runCli();

    /// Stop the worker (cancels a download). Safe to call twice.
    void shutdown();

    /// <0, 0, >0 like strcmp; compares the numeric parts of
    /// "0.10.1", "0.10.2-alpha", "0.10.0-alpha-1".
    static int compareVersions(const std::string &a, const std::string &b);
    /// RETROCAPTURE_VERSION, or $RETROCAPTURE_UPDATER_PRETEND_VERSION when
    /// set (lets a maintainer test the update path against the current
    /// release).
    static std::string currentVersion();

private:
    Updater();
    ~Updater();
    Updater(const Updater &) = delete;
    Updater &operator=(const Updater &) = delete;

    void runWorker(std::function<void()> job);
    void doCheck(bool userInitiated);
    void doDownload();
    void fail(const std::string &err);

    mutable std::mutex m_mutex;
    Snapshot           m_snap;
    std::string        m_assetName;
    std::string        m_assetUrl;
    std::string        m_sumsUrl;
    std::string        m_installRoot;   // see detectInstall()
    std::string        m_stagedPath;    // verified package / extracted folder
    std::function<void()> m_quit;

    std::thread        m_worker;
    std::atomic<bool>  m_busy{false};
    std::atomic<bool>  m_cancel{false};
    std::atomic<bool>  m_applyOnExit{false};
    void waitIdle() const;
};
