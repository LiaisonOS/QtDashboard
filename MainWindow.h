//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : QtDashboard main window.
//           Desktop Mode: fixed 320px sidebar with collapsible mode sections.
//           Touch Mode: fullscreen large-card layout.
//           Four top sections mirror et-dashboard: Time/GPS, Operator,
//           Interfaces, Active Mode bar.
//

#pragma once

#include <QMainWindow>
#include <QTimer>
#include <QPointer>
#include <QElapsedTimer>
#include <QProcess>
#include <QLabel>
#include <QMap>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLineEdit>
#include <QComboBox>
class QVBoxLayout;
#include <QEvent>
#include <QUdpSocket>
#include <QFileSystemWatcher>
#include "UserConfig.h"
#include "SupervisorClient.h"
#include "ModeLoader.h"
#include "MenuLoader.h"

QT_BEGIN_NAMESPACE
namespace Ui { class MainWindow; }
QT_END_NAMESPACE

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private slots:
    void onTouchModeChanged(bool enabled);
    void onGpsNotify();
    void onStatusReceived(const QJsonObject &status);
    void onModeButtonClicked(const QString &modeId);
    void onStopClicked();
    void onToggleTouchMode();
    void refreshStatus();
    void updateClock();
    void refreshInterfaces();
    void refreshOperator();
    void buildCallsignRow(QVBoxLayout *lay, bool touch);
    void loadCallsignsIntoCombo();
    void refreshRecentModes();
    void clearRecentModes();
    void syncSeparators();
    void fastPoll();
    void toggleOperatorEditor();
    void saveOperator();
    void toggleIfaceEditor();
    void applyRadio();
    void onScreenGeometryChanged();
    void onMenuChanged();

private:
    // Resolve an "auto" menu item to a mode id from the active radio profile
    // (kiss_usb / bluetooth / default). Returns empty if nothing maps.
    QString resolveAutoMode(const QMap<QString, QString> &map) const;

    // Multi-rig (Liaison Pro): before a mode starts, ask the supervisor which
    // bound rig should run it. Sets active-radio to the chosen rig and returns
    // true to proceed; false to abort (operator cancelled, or no free rig).
    // Legacy (no bound rigs) → returns true unchanged (current active radio).
    bool resolveAndSelectRig(const QString &baseId);
    // Multi-rig pool: resolve a free rig and dispatch via the supervisor pool
    // engine. Returns true when it handled the start (dispatched, showed
    // none-free, or the operator cancelled); false → not a pool start, fall
    // through to the legacy single-rig path.
    bool tryStartPool(const QString &baseId, const QString &modem = QString());
    void setActiveRadioFile(const QString &rigId);

    void buildDesktopUI();
    void buildTouchUI();
    void buildStripUI();
    void setStripMode(bool enabled);
    void clearUI();
    void applyStyleSheet();
    QString builtinStyleSheet();
    QString themed(QString css) const;
    void rebuildCurrentUI();
    void reThemeInlineStyles();
    QString m_appliedTheme;
    QString m_accent    = "#b9ce34";
    QString m_accentBg  = "#2a3310";
    QString m_accentMid = "#56691a";
    void startClockTimer();
    // The optional `modem` parameter is the param-mode option key (e.g.
    // "vara-hf"). It's stored separately from modeId so highlighting can
    // distinguish between e.g. QtTermTCP via VARA-HF vs via Mercury — without
    // it, both Recent buttons would glow when either is launched.
    void setActiveMode(const QString &modeId,
                       const QString &modeName = QString(),
                       const QString &modem = QString());
    bool eventFilter(QObject *obj, QEvent *event) override;

    Ui::MainWindow    *ui;
    UserConfig        *m_userConfig;
    SupervisorClient  *m_supervisor;
    ModeLoader        *m_modeLoader;
    MenuLoader        *m_menu;
    QTimer            *m_statusTimer;
    QTimer            *m_clockTimer;
    QUdpSocket        *m_gpsNotifySocket = nullptr;

    // Top section labels — reset in clearUI()
    QLabel       *m_clockLabel      = nullptr;
    QLabel       *m_gpsLabel        = nullptr;
    QPushButton  *m_trackBtn        = nullptr;
    QLabel       *m_callsignLabel   = nullptr;
    QLabel       *m_gridLabel       = nullptr;
    QLabel       *m_radioLabel      = nullptr;
    QLabel       *m_catLabel        = nullptr;
    QLabel       *m_audioLabel      = nullptr;
    // CAT liveness: green must mean "the radio ANSWERED", not "the udev
    // symlink exists" — a deaf rigctld showed CAT ✓ while every packet mode
    // refused to start. Async probe (rigctl f via rigctld), 5 s throttle.
    enum CatState { CatUnknown = 0, CatAnswered, CatDeaf };
    void           startCatProbe();
    QProcess      *m_catProbe   = nullptr;
    QElapsedTimer  m_catProbeAge;
    CatState       m_catState   = CatUnknown;
    bool           m_catPttOnly = false;
    QLabel       *m_tncLabel        = nullptr;
    QLabel       *m_activeModeLabel = nullptr;
    QPushButton  *m_stopBtn         = nullptr;
    QWidget      *m_processBox      = nullptr;

    // Recent modes section — refreshed on every mode launch
    QVBoxLayout  *m_recentLayout      = nullptr;  // desktop
    QHBoxLayout  *m_recentTouchLayout = nullptr;  // touch
    // The [x] that empties the Recent list (shown only when there is something to clear)
    QPointer<QPushButton> m_recentClear;       // desktop, on the title line
    QPointer<QPushButton> m_recentClearTouch;  // touch, right end of the row
    QVBoxLayout  *m_recentStripLayout = nullptr;  // strip

    // Operator inline editor
    QWidget      *m_operatorEditor  = nullptr;

    // Interfaces inline editor
    QWidget      *m_ifaceEditor     = nullptr;
    QWidget      *m_ifaceSection    = nullptr;  // INTERFACES card; hidden when empty
    QComboBox    *m_radioCombo      = nullptr;
    QLabel       *m_radioNotesLabel = nullptr;
    QLineEdit    *m_editCallsign    = nullptr;
    QComboBox    *m_callsignCombo   = nullptr;
    QLineEdit    *m_editGrid        = nullptr;
    QLineEdit    *m_editLat         = nullptr;
    QLineEdit    *m_editLon         = nullptr;
    QLineEdit    *m_editName        = nullptr;
    QLineEdit    *m_editPassword    = nullptr;
    QComboBox    *m_editLang        = nullptr;

    QString       m_activeMode;
    QString       m_activeModeName;
    QString       m_activeModem;     // "" for non-param modes
    QString       m_activeRigModel;  // multi-rig: model of the rig running the active mode (status line)
    bool          m_rigAutoSelected = false;  // active radio was resolver-picked (clear it when the mode stops → rig is free again)

    // Tiny in-line warning shown just above the Recent section.
    // Replaces the modal error dialog for soft errors (e.g. "mode already
    // running"). Two labels because Desktop and Touch dashboards live in
    // separate widget trees; only one is visible at a time.
    // QPointer: a label deleted with its layout reads as null, never as a
    // stale address (a message after a layout switch wrote to freed memory).
    QPointer<QLabel> m_recentToast;
    // Desktop: the line under INTERFACES and the line under the running mode.
    // Each shows only with its section (no stack of lines when both are hidden).
    QPointer<QFrame> m_sepIface;
    QPointer<QFrame> m_sepActive;
    QPointer<QLabel> m_recentToastTouch;
    QTimer       *m_toastTimer       = nullptr;   // ONE hide timer: the latest message decides when it goes
    void          showRecentToast(const QString &msg, int durationMs = 3000);
    void          onSupervisorLink(bool up);      // the supervisor went away / came back: said on screen
    void          openGpsSync();                  // one GPS tool at a time
    QMap<QString, qint64> m_startInFlight;        // mode -> when its start was sent (until it is up)
    QSet<QString> m_poolModes;                    // modes running in the rig pool now
    qint64        m_gpsLastWordMs    = 0;         // last pulse / position from the GPS tool
    void          onCommandDropped(const QString &what);

    // Returns true if it's OK to start a new mode (nothing currently active).
    // Returns false AND shows the inline Recent toast if a mode is already
    // running — caller MUST abort. Operator is expected to press Stop or
    // close the mode's app before launching a different one. Replaces the
    // old "launch anyway, supervisor rejects, dialog appears" flow.
    bool          canStartNewMode();
    QString       m_language;
    QString       m_lastCrash;
    bool          m_gpsActive = false;
    bool          m_stripMode = false;

    QMap<QString, QPushButton*> m_modeButtons;

    // Toggle items (TOOLS → AUTOMATION). Map id → list-of-buttons (we may
    // have one per UI rebuild; Touch and Desktop layouts both render it,
    // and clearUI() doesn't always wipe the map before rebuild). State is
    // derived from the file existence test in onToggleStateChanged().
    QMap<QString, QList<QPushButton*>> m_toggleButtons;
    QMap<QString, QString>             m_toggleStateFiles;   // id → path
    QMap<QString, bool>                m_toggleOffWhenExists;// id → polarity
    QFileSystemWatcher                *m_toggleWatcher = nullptr;
    QPushButton  *makeToggleBtn(const MenuLoader::Item &it, QWidget *parent,
                                bool touchMode);
    void          updateToggleVisual(const QString &id);
    void          onToggleClicked(const QString &id);
    void          onToggleStateChanged(const QString &path);
    static bool   isFileToggleOn(const QString &path, bool offWhenExists);
    static QString expandHome(const QString &path);
};
