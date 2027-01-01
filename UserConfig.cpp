//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : Reads and watches ~/.config/emcomm-tools/user.json
//

#include "UserConfig.h"
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QSaveFile>
#include <QDir>

UserConfig::UserConfig(QObject *parent)
    : QObject(parent)
{
    m_path = QDir::homePath() + "/.config/liaisonos/user.json";

    connect(&m_watcher, &QFileSystemWatcher::fileChanged,
            this, &UserConfig::onFileChanged);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &UserConfig::onDirChanged);

    // Watch the parent directory too. QFileSystemWatcher::addPath(file) fails
    // silently if the file doesn't exist yet (first-boot before any save) —
    // watching the dir catches the file's CREATION event so we can reload as
    // soon as et-firstboot / et-persistence-restore drops user.json in place.
    const QString dir = QFileInfo(m_path).absolutePath();
    QDir().mkpath(dir);
    m_watcher.addPath(dir);

    load();
    m_lastGrid = m_gridSquare;
    if (QFile::exists(m_path))
        m_watcher.addPath(m_path);
}

void UserConfig::load()
{
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly))
        return;

    QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();

    if (doc.isNull() || !doc.isObject())
        return;

    m_json = doc.object();

    m_touchMode  = m_json.value("touch_mode").toBool(false);
    m_tracking   = m_json.value("tracking").toBool(false);
    m_callsign   = m_json.value("callsign").toString();
    m_gridSquare = m_json.value("grid").toString();
    m_language   = m_json.value("language").toString("en");
    m_theme      = m_json.value("theme").toString();

    m_recentModes.clear();
    for (const QJsonValue &v : m_json.value("recent_modes").toArray())
        m_recentModes.append(v.toString());

    // Sync the legacy /tmp/et-gps-tracking flag file used by et-repeater
    // and any other Flask app polling /api/tracking-status. This ensures
    // the flag reflects the persisted state even before any Track toggle.
    const QString flag = "/tmp/et-gps-tracking";
    if (m_tracking) {
        QFile f(flag);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.close();
    } else {
        QFile::remove(flag);
    }
}

void UserConfig::writeJson(const QStringList &keys)
{
    // This program changes a few keys (recent modes, touch mode, tracking, the
    // GPS position). It used to rewrite the WHOLE file from the copy it read
    // earlier: a callsign or theme another program had saved a moment before
    // went back to its old value. Now the file is read again first, only our
    // keys are put into it, and it is written whole or not at all.
    QJsonObject disk;
    bool diskOk = false;
    {
        QFile f(m_path);
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonDocument d = QJsonDocument::fromJson(f.readAll());
            if (d.isObject()) { disk = d.object(); diskOk = true; }
        } else if (!QFile::exists(m_path)) {
            diskOk = true;                       // no file yet: ours is the first
        }
    }
    if (!diskOk) {
        // The file is there but cannot be read as settings right now (another
        // program is writing it, or it is damaged): it is NOT overwritten.
        qWarning() << "user.json could not be read - this change is not written:" << keys;
        return;
    }
    for (const QString &k : keys) {
        if (m_json.contains(k)) disk[k] = m_json.value(k);
        else disk.remove(k);
    }
    const bool othersChanged = [&]() {
        QJsonObject a = disk, b = m_json;
        return a != b;
    }();
    m_watcher.removePath(m_path);
    QSaveFile fw(m_path);
    if (fw.open(QIODevice::WriteOnly)) {
        fw.write(QJsonDocument(disk).toJson(QJsonDocument::Indented));
        if (!fw.commit()) qWarning() << "user.json could not be written:" << fw.errorString();
    }
    if (QFile::exists(m_path)) m_watcher.addPath(m_path);
    if (othersChanged) {
        // Another program's change was on disk: take it in, and tell the screen.
        // (said after the current click has been dealt with: the screen may
        // rebuild itself on this news, and must not do so under a button
        // whose own click is still being handled)
        const bool prevTouch = m_touchMode;
        load();
        const bool touchNow = m_touchMode;
        QTimer::singleShot(0, this, [this, prevTouch, touchNow]() {
            emit configChanged();
            if (touchNow != prevTouch) emit touchModeChanged(touchNow);
        });
    }
}

void UserConfig::save()
{
    m_json["touch_mode"] = m_touchMode;
    m_json["tracking"]   = m_tracking;
    writeJson({"touch_mode", "tracking"});
}

void UserConfig::setTouchMode(bool enabled)
{
    if (m_touchMode == enabled)
        return;
    m_touchMode = enabled;
    save();
    emit touchModeChanged(m_touchMode);
}

void UserConfig::setTracking(bool enabled)
{
    if (m_tracking == enabled)
        return;
    m_tracking = enabled;
    save();

    // Legacy flag file used by et-repeater (and any other Flask app polling
    // /api/tracking-status). The old Python/GTK et-dashboard used to create
    // this; QtDashboard must keep doing it so downstream apps see the same
    // tracking signal.
    const QString flag = "/tmp/et-gps-tracking";
    if (enabled) {
        QFile f(flag);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.close();
    } else {
        QFile::remove(flag);
    }
}

void UserConfig::addToRecent(const QString &modeId)
{
    // Dedup by BASE ID (part before the colon), not by full composite.
    // Otherwise every modem choice for the same mode piles up in Recents:
    //   "bbs-server:vara-hf" and "bbs-server:vara-fm" both survive
    //   simple removeAll(modeId) because they're different strings.
    // Same trap catches legacy "bbs-server" (no modem) entries created
    // by an older version — the new composite doesn't match them so they
    // linger forever. Extract the base id and clear ALL entries that
    // share it before prepending the fresh one.
    const int sep = modeId.indexOf(':');
    const QString baseId = (sep >= 0) ? modeId.left(sep) : modeId;

    for (int i = m_recentModes.size() - 1; i >= 0; --i) {
        const QString &existing = m_recentModes[i];
        const int esep = existing.indexOf(':');
        const QString existingBase = (esep >= 0) ? existing.left(esep) : existing;
        if (existingBase == baseId)
            m_recentModes.removeAt(i);
    }
    m_recentModes.prepend(modeId);
    while (m_recentModes.size() > 6)
        m_recentModes.removeLast();

    QJsonArray arr;
    for (const QString &id : m_recentModes) arr.append(id);
    m_json["recent_modes"] = arr;
    writeJson({"recent_modes"});
}

void UserConfig::clearRecent()
{
    m_recentModes.clear();
    m_json["recent_modes"] = QJsonArray();
    writeJson({"recent_modes"});
}

void UserConfig::updateGpsPosition(const QString &grid, double lat, double lon)
{
    m_gridSquare     = grid;
    m_json["grid"]   = grid;
    m_json["lat"]    = lat;
    m_json["lon"]    = lon;
    m_json["latitude"]  = lat;      // the name the wizard, logger and repeater app read
    m_json["longitude"] = lon;
    m_lastGrid       = grid;
    writeJson({"grid", "lat", "lon", "latitude", "longitude"});
}

void UserConfig::onFileChanged(const QString &path)
{
    Q_UNUSED(path)
    bool prevTouch = m_touchMode;
    load();
    m_lastGrid = m_gridSquare;
    // Re-add path — some editors replace the file (inotify loses track)
    if (QFile::exists(m_path) && !m_watcher.files().contains(m_path))
        m_watcher.addPath(m_path);
    emit configChanged();
    if (m_touchMode != prevTouch)
        emit touchModeChanged(m_touchMode);
}

void UserConfig::onDirChanged(const QString &dir)
{
    Q_UNUSED(dir)
    // Triggered when files appear/disappear/get renamed in the parent dir.
    // If user.json just appeared (or was atomic-renamed in by a restore),
    // add it to the watcher and reload immediately.
    if (QFile::exists(m_path) && !m_watcher.files().contains(m_path)) {
        m_watcher.addPath(m_path);
        bool prevTouch = m_touchMode;
        load();
        m_lastGrid = m_gridSquare;
        emit configChanged();
        if (m_touchMode != prevTouch)
            emit touchModeChanged(m_touchMode);
    }
}

void UserConfig::onPollTimer()
{
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return;
    QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();
    if (doc.isNull() || !doc.isObject()) return;

    QString newGrid = doc.object().value("grid").toString();
    if (newGrid != m_lastGrid) {
        m_lastGrid = newGrid;
        bool prevTouch = m_touchMode;
        load();
        m_watcher.addPath(m_path);
        emit configChanged();
        if (m_touchMode != prevTouch)
            emit touchModeChanged(m_touchMode);
    }
}
