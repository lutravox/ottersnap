#pragma once

#include <QSettings>
#include <string_view>

// Defaults
constexpr bool c_defaultRestoreSession = false;
constexpr int  c_defaultThumbnailCacheMB = 128;
constexpr int  c_defaultDeltaCacheMB = 1024;
constexpr int  c_defaultBaseInterval = 100;
constexpr bool c_defaultAutosaveSnapshots = true;
constexpr bool c_defaultAutoreloadImages = true;
constexpr bool c_defaultSnapshotOnReopen = false;
constexpr bool c_defaultToolbarVisible = true;
constexpr bool c_defaultForceCpuReconstruction = false;
// UI range
constexpr int c_minCacheSizeMB = 16;
constexpr int c_minBaseInterval = 1;
constexpr int c_maxBaseInterval = 1000;
// Setting keys
constexpr std::string_view c_keyResizeToFit = "General/resizeToFit";
constexpr std::string_view c_keyRestoreSession = "General/restoreSession";
constexpr std::string_view c_keyAutosaveSnapshots = "General/autosaveSnapshots";
constexpr std::string_view c_keyAutoreloadImages = "General/autoreloadImages";
constexpr std::string_view c_keySnapshotOnReopen = "General/snapshotOnReopen";
constexpr std::string_view c_keyToolbarVisible = "General/toolbarVisible";
constexpr std::string_view c_keyForceCpuReconstruction = "Debug/forceCpuReconstruction";
constexpr std::string_view c_keyBaseInterval = "General/baseInterval";
constexpr std::string_view c_keyThumbnailCacheSizeMB = "General/maxThumbnailCacheSizeMB";
constexpr std::string_view c_keyDeltaCacheSizeMB = "General/maxDeltaCacheSizeMB";
constexpr std::string_view c_keyBackgroundColor = "General/backgroundColor";
constexpr std::string_view c_keyLastOpenDir = "General/lastOpenDir";
constexpr std::string_view c_keyLastSnapshotDir = "General/lastSnapshotDir";
constexpr const char      *c_defaultBackgroundColor = "#1f1f1f";

/// @brief Global application settings persisted via QSettings.
class AppSettings {
    Q_DISABLE_COPY(AppSettings)

  public:
    /// @brief Return whether window resize should keep the image scaled with the viewport.
    /// @return True to scale on resize, false to keep zoom percentage constant.
    static bool scaleWithWindow();
    /// @brief Set the scale-with-window preference.
    /// @param value The new value.
    static void setScaleWithWindow(bool value);

    /// @brief Return whether the viewer toolbar should be visible.
    static bool toolbarVisible();
    /// @brief Set whether the viewer toolbar should be visible.
    static void setToolbarVisible(bool value);

    /// @brief Return whether the previous session should be restored on startup.
    static bool restoreSession();
    /// @brief Set the session restore preference.
    /// @param value The new value.
    static void setRestoreSession(bool value);

    /// @brief Return the application name.
    static const char *applicationName();
    /// @brief Return the lowercase application id used for storage paths.
    static const char *applicationId();
    /// @brief Return the repository URL.
    static const char *repositoryUrl();
    /// @brief Return the organization name.
    static const char *organizationName();
    /// @brief Return the organization domain.
    static const char *organizationDomain();

    /// @brief Return the QFileDialog filter string for image types that can be opened.
    static QString openFilter();

    /// @brief Return the QFileDialog filter string for image types that can be exported.
    static QString saveFilter();

    /// @brief Return the directory the open-file dialog should start in.
    /// @return The last directory an image was opened from, or an empty string.
    static QString lastOpenDir();
    /// @brief Set the directory the open-file dialog should start in.
    /// @param dir The directory path to remember.
    static void setLastOpenDir(const QString& dir);

    /// @brief Return the directory the snapshot import/export dialogs should start in.
    /// @return The last directory a snapshot file was picked in, or an empty string.
    static QString lastSnapshotDir();
    /// @brief Set the directory the snapshot import/export dialogs should start in.
    /// @param dir The directory path to remember.
    static void setLastSnapshotDir(const QString& dir);

    /// @brief Return whether snapshots should be automatically saved when the file changes.
    static bool autosaveSnapshots();
    /// @brief Set the autosave snapshots preference.
    static void setAutosaveSnapshots(bool value);

    /// @brief Return whether the image should be automatically reloaded when the file changes.
    static bool autoreloadImages();
    /// @brief Set the autoreload images preference.
    static void setAutoreloadImages(bool value);

    /// @brief Return whether a snapshot should be saved when opening an image that is already open.
    static bool snapshotOnReopen();
    /// @brief Set the snapshot-on-reopen preference.
    static void setSnapshotOnReopen(bool value);

    /// @brief Return whether GPU reconstruction should be bypassed in favor of CPU reconstruction.
    static bool forceCpuReconstruction();
    /// @brief Set whether GPU reconstruction should be bypassed.
    static void setForceCpuReconstruction(bool value);

    /// @brief Return the number of snapshots between base snapshots.
    /// @return The interval, clamped to [c_minBaseInterval, c_maxBaseInterval].
    static int baseInterval();
    /// @brief Set the number of snapshots between base snapshots.
    /// @param value The interval; clamped to [c_minBaseInterval, c_maxBaseInterval].
    static void setBaseInterval(int value);

    /// @brief Return the maximum memory allowed for the thumbnail cache in MB.
    /// @return The cache size in MB.
    static int maxThumbnailCacheSizeMB();
    /// @brief Set the maximum memory allowed for the thumbnail cache.
    /// @param value The size in MB.
    static void setMaxThumbnailCacheSizeMB(int value);

    /// @brief Return the maximum memory allowed for the delta cache in MB.
    static int maxDeltaCacheSizeMB();
    /// @brief Set the maximum memory allowed for the delta cache.
    /// @param value The size in MB.
    static void setMaxDeltaCacheSizeMB(int value);

    /// @brief Return the background color of the image viewer.
    static QColor backgroundColor();
    /// @brief Set the background color of the image viewer.
    static void setBackgroundColor(const QColor& color);
    /// @brief Reset the background color to the default.
    static void resetBackgroundColor();

    /// @brief Return whether snapshots should be automatically saved when the file changes.

  private:
    AppSettings() = delete;
    ~AppSettings() = delete;

    /// @brief Return a reference to the singleton QSettings instance.
    static QSettings& settings();
};
