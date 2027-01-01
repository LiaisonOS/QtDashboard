//
// Author  : Sylvain Deguire (VA2OPS)
// Date    : May 2026
// Purpose : QtDashboard main window — Desktop Mode and Touch Mode.
//

#include "MainWindow.h"
#include "ui_MainWindow.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QPushButton>
#include <QLabel>
#include <QScrollArea>
#include <QFrame>
#include <QPropertyAnimation>
#include <QEasingCurve>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QApplication>
#include <QStyle>
#include <QProcess>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QStandardPaths>
#include <QDebug>
#include <QFileInfo>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QIcon>

static QIcon crossIcon(int side, const QColor &color, qreal pen, qreal dpr);
#include <QInputDialog>
#include <QFont>
#include <QRegularExpression>
#include <QJsonArray>
#include <QScroller>

#include <memory>
#include <tuple>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
    , m_userConfig(new UserConfig(this))
    , m_supervisor(new SupervisorClient(this))
    , m_modeLoader(new ModeLoader(this))
    , m_menu(nullptr)
    , m_statusTimer(new QTimer(this))
    , m_clockTimer(new QTimer(this))
{
    ui->setupUi(this);
    setWindowTitle("LiaisonOS Dashboard");
    setWindowOpacity(0.92);

    m_language = m_userConfig->language();
    m_modeLoader->load();
    m_menu = new MenuLoader(m_modeLoader, this);
    connect(m_menu, &MenuLoader::menuChanged,
            this, &MainWindow::onMenuChanged,
            Qt::QueuedConnection);
    connect(m_menu, &MenuLoader::menuError, this, [this](const QString &text) {
        showRecentToast(text, 60000);
        QProcess::startDetached("notify-send", {"-u", "critical", "-i", "dialog-warning",
                                                "LiaisonOS Dashboard", text});
    }, Qt::QueuedConnection);

    connect(m_userConfig, &UserConfig::touchModeChanged,
            this, &MainWindow::onTouchModeChanged);
    connect(m_userConfig, &UserConfig::configChanged,
            this, &MainWindow::refreshOperator);
    // theme change (Theme Selector wrote user.json "theme") → live re-tint
    connect(m_userConfig, &UserConfig::configChanged, this, [this]() {
        const QString t = m_userConfig->theme().toLower();
        if (t != m_appliedTheme && !(t.isEmpty() && m_appliedTheme == "olive")) {
            applyStyleSheet();
            rebuildCurrentUI();   // re-run the inline (themed) styles for the new accent
        }
    });
    connect(m_userConfig, &UserConfig::configChanged,
            this, &MainWindow::refreshRecentModes);
    // language change (operator editor, or another program) -> the screen is
    // redrawn in the new language at once, no restart
    connect(m_userConfig, &UserConfig::configChanged, this, [this]() {
        const QString lang = m_userConfig->language();
        if (lang != m_language) {
            m_language = lang;
            rebuildCurrentUI();
        }
    });
    // tracking() change → GPS label needs to flip between green/yellow
    connect(m_userConfig, &UserConfig::configChanged,
            this, &MainWindow::refreshInterfaces);
    connect(m_supervisor, &SupervisorClient::statusReceived,
            this, &MainWindow::onStatusReceived,
            Qt::QueuedConnection);
    connect(m_supervisor, &SupervisorClient::linkChanged,
            this, &MainWindow::onSupervisorLink, Qt::QueuedConnection);
    connect(m_supervisor, &SupervisorClient::commandDropped,
            this, &MainWindow::onCommandDropped, Qt::QueuedConnection);
    connect(m_statusTimer, &QTimer::timeout,
            this, &MainWindow::refreshStatus);
    connect(m_clockTimer, &QTimer::timeout,
            this, &MainWindow::updateClock);
    connect(QApplication::primaryScreen(), &QScreen::availableGeometryChanged,
            this, &MainWindow::onScreenGeometryChanged);

    m_statusTimer->start(5000);
    startClockTimer();

    // GPS notify socket — receives JSON/text from QtGpsSync via /tmp/et-gps-notify.sock
    {
        int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/tmp/et-gps-notify.sock", sizeof(addr.sun_path) - 1);
        ::unlink("/tmp/et-gps-notify.sock");
        if (::bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            delete m_gpsNotifySocket;
            m_gpsNotifySocket = new QUdpSocket(this);
            m_gpsNotifySocket->setSocketDescriptor(fd);
            connect(m_gpsNotifySocket, &QUdpSocket::readyRead,
                    this, &MainWindow::onGpsNotify);
        } else {
            ::close(fd);
        }
    }

    applyStyleSheet();

    if (m_userConfig->touchMode())
        buildTouchUI();
    else
        buildDesktopUI();
}

MainWindow::~MainWindow()
{
    delete ui;
}

// ---------------------------------------------------------------------------
// Style — dark grey palette matching et-dashboard
// ---------------------------------------------------------------------------

void MainWindow::applyStyleSheet()
{
    // Load the per-theme dashboard .qss (user override dir first, then the
    // system dir); fall back to the built-in olive scheme if none is found.
    // Re-called on user.json change so picking a theme in the Theme Selector
    // re-tints the UI live.
    QString theme = (m_userConfig && !m_userConfig->theme().isEmpty())
                        ? m_userConfig->theme().toLower() : QString("olive");
    QString qss;
    const QStringList dirs{ QDir::homePath() + "/.config/liaisonos/themes",
                            QStringLiteral("/opt/liaisonos/conf/themes") };
    for (const QString &d : dirs) {
        QFile f(d + "/dashboard-" + theme + ".qss");
        if (f.open(QIODevice::ReadOnly)) { qss = QString::fromUtf8(f.readAll()); f.close(); }
        if (!qss.trimmed().isEmpty()) break;
    }
    if (qss.trimmed().isEmpty()) qss = builtinStyleSheet();
    // Pull the accent shades from the header marker so themed() can recolor the
    // inline-styled parts (strip / touch / bottom bar / automation toggle).
    m_accent = "#b9ce34"; m_accentBg = "#2a3310"; m_accentMid = "#56691a";
    QRegularExpression rx(
        "accent=(#[0-9a-fA-F]{6})\\s+bg=(#[0-9a-fA-F]{6})\\s+mid=(#[0-9a-fA-F]{6})");
    const auto mt = rx.match(qss);
    if (mt.hasMatch()) {
        m_accent = mt.captured(1); m_accentBg = mt.captured(2); m_accentMid = mt.captured(3);
    }
    setStyleSheet(qss);
    m_appliedTheme = theme;
}

QString MainWindow::themed(QString css) const
{
    // Inline styles are authored in the OLIVE palette — a whole family of
    // green shades, not one accent. Map that family onto the active theme's
    // three shades (accent / mid / dark-bg). Olive is the source palette, so
    // when it's active this is the identity: the olive look stays pixel-exact.
    if (m_accent.compare("#b9ce34", Qt::CaseInsensitive) == 0)
        return css;
    // bright accent
    css.replace("#cfe07a", m_accent);
    css.replace("#b9ce34", m_accent);
    // mid tier (borders, buttons, mid fills)
    css.replace("#727e40", m_accentMid);
    css.replace("#56691a", m_accentMid);
    css.replace("#4e5e1c", m_accentMid);
    css.replace("#404e18", m_accentMid);
    css.replace("#2d5a2d", m_accentMid);
    css.replace("#1a4a1a", m_accentMid);
    css.replace("#3a4a16", m_accentMid);
    // dark-bg tier (panel / card / active-row backgrounds)
    css.replace("#2a3310", m_accentBg);
    css.replace("#2f3a14", m_accentBg);
    css.replace("#1e3a1e", m_accentBg);
    css.replace("#1a3a2a", m_accentBg);
    css.replace("#1e2a1e", m_accentBg);
    css.replace("#161f16", m_accentBg);
    css.replace("#0d1f0d", m_accentBg);
    return css;
}

void MainWindow::rebuildCurrentUI()
{
    if (m_userConfig->touchMode())  buildTouchUI();
    else if (m_stripMode)           buildStripUI();
    else                            buildDesktopUI();
    reThemeInlineStyles();
}

void MainWindow::reThemeInlineStyles()
{
    // The app-level .qss handles objectName-selected widgets; this re-colors
    // the per-widget INLINE styles (strip / touch / bottom bar / automation)
    // authored in the olive palette. Run themed() on every widget's inline
    // sheet and keep the result only when it actually changed — idempotent,
    // and no hand-kept hex list to fall out of date. Olive theme = no-op
    // (themed() short-circuits). Dynamic refresh-set styles also wrap themed().
    const QList<QWidget*> all = findChildren<QWidget*>();
    for (QWidget *w : all) {
        const QString ss = w->styleSheet();
        if (ss.isEmpty()) continue;
        const QString t = themed(ss);
        if (t != ss) w->setStyleSheet(t);
    }
}

QString MainWindow::builtinStyleSheet()
{
    return QString(
        "QMainWindow, QWidget { background-color: #000000; color: #e0e0e0; }"

        "QPushButton {"
        "  background-color: #000000; color: #ffffff;"
        "  border: 1px solid #404040; border-radius: 4px;"
        "  padding: 9px 14px; font-size: 15px; text-align: left;"
        "}"
        "QPushButton:hover   { background-color: #3d3d3d; }"
        "QPushButton:pressed { background-color: #484848; }"

        "QPushButton[active=\"true\"] {"
        "  background-color: #2a3310; color: #b9ce34;"
        "  border: 1px solid #b9ce34;"
        "}"

        "QPushButton#stopBtn {"
        "  background-color: transparent; color: #e53935;"
        "  border: none; padding: 2px; text-align: center; font-size: 15px;"
        "}"
        "QPushButton#stopBtn:hover   { color: #ff5555; }"
        "QPushButton#stopBtn:pressed { color: #ff8080; }"

        "QPushButton#utilBtn {"
        "  background-color: #000000; color: #9e9e9e;"
        "  border: 1px solid #404040; border-radius: 4px;"
        "  padding: 5px 11px; font-size: 14px; text-align: center;"
        "}"
        "QPushButton#utilBtn:hover   { background-color: #333333; color: #e0e0e0; }"
        "QPushButton#utilBtn:checked { background-color: #56691a; color: #ffffff; border: 1px solid #b9ce34; }"

        "QPushButton#sectionHeader {"
        "  background-color: #000000; color: #b0b0b0;"
        "  border: none; border-bottom: 1px solid #333333;"
        "  border-radius: 0px; padding: 7px 10px;"
        "  font-size: 14px; font-weight: bold; text-align: left;"
        "}"
        "QPushButton#sectionHeader:hover { background-color: #2d2d2d; }"

        "QWidget#clickableSection { background-color: #000000; border: 1px solid #333333; border-radius: 4px; }"

        "QPushButton#modemBtn {"
        "  background-color: #000000; color: #9e9e9e;"
        "  border: 1px solid #353535; border-radius: 4px;"
        "  padding: 6px 9px; font-size: 14px; text-align: center;"
        "}"
        "QPushButton#modemBtn:hover   { background-color: #2d2d2d; color: #e0e0e0; }"
        "QPushButton#modemBtn:pressed { background-color: #2a3310; color: #b9ce34; }"

        "QLabel#clockLabel      { font-size: 13px; font-weight: bold; color: #b9ce34; font-family: monospace; }"
        "QLabel#sectionTitle    { font-size: 13px; font-weight: bold; color: #888888; }"
        "QLabel#infoLabel       { font-size: 14px; color: #9e9e9e; }"
        "QLabel#callsignLabel   { font-size: 18px; font-weight: bold; color: #b9ce34; }"
        "QLabel#gridLabel       { font-size: 15px; color: #9e9e9e; }"
        "QLabel#activeModeLabel { font-size: 15px; color: #b9ce34; }"
        "QLabel#gpsLabel        { font-size: 14px; }"

        "QScrollArea { border: none; }"
        "QScrollBar:vertical { width: 4px; background: #000000; }"
        "QScrollBar::handle:vertical { background: #404040; border-radius: 2px; min-height: 20px; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"

        "QFrame#separator { color: #2d2d2d; }"
    );
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static QFrame* makeSep(QWidget *parent)
{
    QFrame *f = new QFrame(parent);
    f->setObjectName("separator");
    f->setFrameShape(QFrame::HLine);
    f->setFixedHeight(1);
    return f;
}

void MainWindow::clearUI()
{
    m_modeButtons.clear();
    // Toggle buttons get destroyed by Qt when their parent (sc / cw) is
    // wiped on UI rebuild — clear the map so stale pointers don't survive
    // into the next render. The watcher stays — it's owned by `this` and
    // re-attaches to any state file paths on the next makeToggleBtn call.
    m_toggleButtons.clear();
    m_recentToast      = nullptr;
    m_recentToastTouch = nullptr;
    m_callsignCombo    = nullptr;
    m_clockLabel      = nullptr;
    m_gpsLabel        = nullptr;
    m_trackBtn        = nullptr;
    m_callsignLabel   = nullptr;
    m_gridLabel       = nullptr;
    m_radioLabel      = nullptr;
    m_catLabel        = nullptr;
    m_audioLabel      = nullptr;
    m_tncLabel        = nullptr;
    m_activeModeLabel = nullptr;
    m_stopBtn         = nullptr;
    m_processBox        = nullptr;
    m_recentLayout      = nullptr;
    m_recentTouchLayout = nullptr;
    m_recentStripLayout = nullptr;
    m_operatorEditor    = nullptr;
    m_ifaceEditor     = nullptr;
    m_ifaceSection    = nullptr;
    m_radioCombo      = nullptr;
    m_radioNotesLabel = nullptr;
    m_editCallsign    = nullptr;
    m_editGrid        = nullptr;
    m_editLat         = nullptr;
    m_editLon         = nullptr;
    m_editName        = nullptr;
    m_editPassword    = nullptr;
    m_editLang        = nullptr;

    QWidget *central = new QWidget(this);
    setCentralWidget(central);
}

// ---------------------------------------------------------------------------
// Desktop UI
// ---------------------------------------------------------------------------

void MainWindow::buildDesktopUI()
{
    clearUI();
    setWindowOpacity(0.92);
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);

    QWidget *central = centralWidget();
    QVBoxLayout *main = new QVBoxLayout(central);
    main->setContentsMargins(8, 8, 8, 8);
    main->setSpacing(6);

    // -----------------------------------------------------------------------
    // TOP 1 — UTC clock | Sync | Track | GPS status | Touch toggle
    // -----------------------------------------------------------------------
    {
        QHBoxLayout *row = new QHBoxLayout();
        row->setSpacing(4);

        m_clockLabel = new QLabel("UTC --:--:--", central);
        m_clockLabel->setObjectName("clockLabel");
        updateClock();
        row->addWidget(m_clockLabel);
        row->addStretch();

        QPushButton *syncBtn = new QPushButton("Sync", central);
        syncBtn->setObjectName("utilBtn");
        connect(syncBtn, &QPushButton::clicked, this, [this]() { openGpsSync(); });
        row->addWidget(syncBtn);

        m_trackBtn = new QPushButton("Track", central);
        m_trackBtn->setObjectName("utilBtn");
        m_trackBtn->setCheckable(true);
        m_trackBtn->setChecked(m_userConfig->tracking());
        connect(m_trackBtn, &QPushButton::toggled, this, [this](bool on) {
            m_userConfig->setTracking(on);
            refreshOperator();
        });
        row->addWidget(m_trackBtn);

        m_gpsLabel = new QLabel("GPS: —", central);
        m_gpsLabel->setObjectName("gpsLabel");
        row->addWidget(m_gpsLabel);

        QPushButton *touchToggle = new QPushButton("Touch", central);
        touchToggle->setObjectName("utilBtn");
        connect(touchToggle, &QPushButton::clicked, this, &MainWindow::onToggleTouchMode);
        row->addWidget(touchToggle);

        main->addLayout(row);
    }
    main->addWidget(makeSep(central));

    // -----------------------------------------------------------------------
    // TOP 2 — OPERATOR (click to expand inline editor)
    // -----------------------------------------------------------------------
    {
        // Summary row (always visible)
        QWidget *section = new QWidget(central);
        section->setObjectName("clickableSection");
        section->setCursor(Qt::PointingHandCursor);
        QVBoxLayout *vl = new QVBoxLayout(section);
        vl->setContentsMargins(6, 4, 6, 4);
        vl->setSpacing(2);

        QHBoxLayout *hdr = new QHBoxLayout();
        QLabel *title = new QLabel("OPERATOR", section);
        title->setObjectName("sectionTitle");
        title->setStyleSheet("color: #ffffff; font-size: 13px; font-weight: bold;");
        QLabel *arrow = new QLabel("  ✎", section);
        arrow->setObjectName("sectionTitle");
        hdr->addWidget(title);
        hdr->addStretch();
        hdr->addWidget(arrow);
        vl->addLayout(hdr);

        QHBoxLayout *info = new QHBoxLayout();
        m_callsignLabel = new QLabel(m_userConfig->callsign(), section);
        m_callsignLabel->setObjectName("callsignLabel");
        QString gs = m_userConfig->gridSquare();
        m_gridLabel = new QLabel(gs.isEmpty() ? "—" : gs, section);
        m_gridLabel->setObjectName("gridLabel");
        QLabel *sepLabel = new QLabel(" — ", section);
        sepLabel->setStyleSheet("color: #555555; font-size: 14px;");
        info->addWidget(m_callsignLabel);
        info->addWidget(sepLabel);
        info->addWidget(m_gridLabel);
        info->addStretch();
        vl->addLayout(info);

        connect(section, &QWidget::customContextMenuRequested, this, &MainWindow::toggleOperatorEditor);
        section->installEventFilter(this);
        section->setProperty("action", "operator-edit");
        main->addWidget(section);
        refreshOperator();

        // Inline editor (hidden until section clicked)
        m_operatorEditor = new QWidget(central);
        m_operatorEditor->setVisible(false);
        m_operatorEditor->setStyleSheet("background-color: #222; border: 1px solid #444; border-radius: 4px;");
        QVBoxLayout *el = new QVBoxLayout(m_operatorEditor);
        el->setContentsMargins(8, 8, 8, 8);
        el->setSpacing(6);

        auto addField = [&](const QString &lbl, QLineEdit *&field, const QString &placeholder, bool password = false) {
            QLabel *l = new QLabel(lbl, m_operatorEditor);
            l->setStyleSheet("color: #888; font-size: 10px;");
            el->addWidget(l);
            field = new QLineEdit(m_operatorEditor);
            field->setPlaceholderText(placeholder);
            field->setStyleSheet("background: #2d2d2d; color: #e0e0e0; border: 1px solid #444; border-radius: 3px; padding: 4px;");
            if (password) field->setEchoMode(QLineEdit::Password);
            el->addWidget(field);
        };

        buildCallsignRow(el, false);
        addField("Grid Square",      m_editGrid,     "e.g. FN35fl");
        addField("Latitude",         m_editLat,      "e.g. 45.5017 (optional, overrides grid)");
        addField("Longitude",        m_editLon,      "e.g. -73.5673 (optional)");
        addField("Name",             m_editName,     "Your name (optional)");
        addField("Winlink Password", m_editPassword, "••••••••", true);

        QLabel *ll = new QLabel("Language", m_operatorEditor);
        ll->setStyleSheet("color: #888; font-size: 10px;");
        el->addWidget(ll);
        m_editLang = new QComboBox(m_operatorEditor);
        m_editLang->addItem("English", "en");
        m_editLang->addItem("Français", "fr");
        m_editLang->setStyleSheet("background: #2d2d2d; color: #e0e0e0; border: 1px solid #444; border-radius: 3px; padding: 3px;");
        el->addWidget(m_editLang);

        QHBoxLayout *btnRow = new QHBoxLayout();
        QPushButton *saveBtn   = new QPushButton("Save",   m_operatorEditor);
        QPushButton *cancelBtn = new QPushButton("Cancel", m_operatorEditor);
        saveBtn->setStyleSheet("background: #56691a; color: #fff; border-radius: 3px; padding: 5px;");
        cancelBtn->setStyleSheet("background: #444; color: #e0e0e0; border-radius: 3px; padding: 5px;");
        btnRow->addWidget(saveBtn);
        btnRow->addWidget(cancelBtn);
        el->addLayout(btnRow);

        connect(saveBtn,   &QPushButton::clicked, this, &MainWindow::saveOperator);
        connect(cancelBtn, &QPushButton::clicked, this, &MainWindow::toggleOperatorEditor);

        main->addWidget(m_operatorEditor);
    }
    main->addWidget(makeSep(central));

    // -----------------------------------------------------------------------
    // TOP 3 — INTERFACES (click to expand inline radio editor)
    // -----------------------------------------------------------------------
    {
        QWidget *section = new QWidget(central);
        section->setObjectName("clickableSection");
        m_ifaceSection = section;          // hidden when it has nothing to show
        QVBoxLayout *vl = new QVBoxLayout(section);
        vl->setContentsMargins(6, 4, 6, 4);
        vl->setSpacing(2);

        QHBoxLayout *hdr = new QHBoxLayout();
        QLabel *title = new QLabel("INTERFACES", section);
        title->setObjectName("sectionTitle");
        title->setStyleSheet("color: #ffffff; font-size: 13px; font-weight: bold;");
        hdr->addWidget(title);
        hdr->addStretch();
        vl->addLayout(hdr);

        m_tncLabel = new QLabel("", section);
        m_tncLabel->setObjectName("infoLabel");
        m_tncLabel->setVisible(false);
        vl->addWidget(m_tncLabel);

        main->addWidget(section);
        refreshInterfaces();

        // ---- Inline radio editor ----
        m_ifaceEditor = new QWidget(central);
        m_ifaceEditor->setVisible(false);
        m_ifaceEditor->setStyleSheet("background-color: #222; border: 1px solid #444; border-radius: 4px;");
        QVBoxLayout *el = new QVBoxLayout(m_ifaceEditor);
        el->setContentsMargins(8, 8, 8, 8);
        el->setSpacing(6);

        QLabel *rl = new QLabel("Select Radio", m_ifaceEditor);
        rl->setStyleSheet("color: #888; font-size: 10px;");
        el->addWidget(rl);

        m_radioCombo = new QComboBox(m_ifaceEditor);
        m_radioCombo->setStyleSheet("background: #2d2d2d; color: #e0e0e0; border: 1px solid #444; border-radius: 3px; padding: 3px;");
        el->addWidget(m_radioCombo);



        QHBoxLayout *btnRow = new QHBoxLayout();
        QPushButton *applyBtn  = new QPushButton("Apply",  m_ifaceEditor);
        QPushButton *cancelBtn = new QPushButton("Cancel", m_ifaceEditor);
        applyBtn->setStyleSheet("background: #56691a; color: #fff; border-radius: 3px; padding: 5px;");
        cancelBtn->setStyleSheet("background: #444; color: #e0e0e0; border-radius: 3px; padding: 5px;");
        btnRow->addWidget(applyBtn);
        btnRow->addWidget(cancelBtn);
        el->addLayout(btnRow);


        connect(applyBtn,  &QPushButton::clicked, this, &MainWindow::applyRadio);
        connect(cancelBtn, &QPushButton::clicked, this, &MainWindow::toggleIfaceEditor);

        main->addWidget(m_ifaceEditor);
    }
    m_sepIface = makeSep(central);
    main->addWidget(m_sepIface);

    // -----------------------------------------------------------------------
    // TOP 4 — Active mode label + STOP (both hidden when no mode running)
    // -----------------------------------------------------------------------
    {
        QHBoxLayout *row = new QHBoxLayout();
        row->setSpacing(4);

        m_activeModeLabel = new QLabel("", central);
        m_activeModeLabel->setObjectName("activeModeLabel");
        m_activeModeLabel->setVisible(false);
        if (!m_activeMode.isEmpty()) {
            m_activeModeLabel->setText("● " + (m_activeModeName.isEmpty() ? m_activeMode : m_activeModeName)
                                       + (m_activeRigModel.isEmpty() ? QString() : " - " + m_activeRigModel));
            m_activeModeLabel->setVisible(true);
        }
        row->addWidget(m_activeModeLabel, 1);

        m_stopBtn = new QPushButton("■", central);
        m_stopBtn->setObjectName("stopBtn");
        m_stopBtn->setToolTip(tr("Stop"));
        m_stopBtn->setMinimumWidth(24);
        m_stopBtn->setVisible(!m_activeMode.isEmpty());
        connect(m_stopBtn, &QPushButton::clicked, this, &MainWindow::onStopClicked);
        row->addWidget(m_stopBtn);

        main->addLayout(row);

        // Process list — shown below active mode label, hidden when idle
        m_processBox = new QWidget(central);
        m_processBox->setVisible(false);
        QVBoxLayout *procLayout = new QVBoxLayout(m_processBox);
        procLayout->setContentsMargins(4, 0, 4, 4);
        procLayout->setSpacing(1);
        main->addWidget(m_processBox);
    }
    m_sepActive = makeSep(central);
    main->addWidget(m_sepActive);
    // A section that is hidden takes its line with it (see syncSeparators).
    if (m_ifaceSection) m_ifaceSection->installEventFilter(this);
    m_activeModeLabel->installEventFilter(this);
    m_processBox->installEventFilter(this);
    syncSeparators();

    // The message line ("Starting on ...", start errors): above the scroll
    // area, so it is on screen wherever the list is scrolled to.
    m_recentToast = new QLabel("", central);
    m_recentToast->setObjectName("recentToast");
    m_recentToast->setVisible(false);
    m_recentToast->setAlignment(Qt::AlignCenter);
    m_recentToast->setWordWrap(true);
    m_recentToast->setStyleSheet(
        "background: rgba(185,206,52,0.15);"
        "color: #b9ce34;"
        "border: 1px solid rgba(185,206,52,0.4);"
        "border-radius: 4px;"
        "padding: 5px 10px;"
        "font-size: 11px;"
        "font-weight: 600;"
        "margin: 4px 6px;");
    main->addWidget(m_recentToast);

    // -----------------------------------------------------------------------
    // MODE SECTIONS — accordion, touch-scrollable
    // -----------------------------------------------------------------------
    QScrollArea *scroll = new QScrollArea(central);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    QScroller::grabGesture(scroll->viewport(), QScroller::LeftMouseButtonGesture);

    QWidget *sc = new QWidget();
    QVBoxLayout *sl = new QVBoxLayout(sc);
    sl->setContentsMargins(0, 0, 0, 60);
    sl->setSpacing(4);

    // Accordion: track currently open {header, content}
    using AccordionPair = std::pair<QPushButton*, QWidget*>;
    auto accordion = std::make_shared<AccordionPair>(nullptr, nullptr);

    auto addSection = [&](const QString &title, bool expanded = false) -> QVBoxLayout* {
        QPushButton *hdr = new QPushButton((expanded ? "  v  " : "  >  ") + title, sc);
        hdr->setObjectName("sectionHeader");
        QWidget *content = new QWidget(sc);
        content->setVisible(expanded);
        QVBoxLayout *cl = new QVBoxLayout(content);
        cl->setContentsMargins(6, 6, 6, 8);
        cl->setSpacing(5);

        if (expanded) {
            accordion->first  = hdr;
            accordion->second = content;
        }

        connect(hdr, &QPushButton::clicked, this, [hdr, content, title, accordion]() {
            if (accordion->second && accordion->second != content) {
                accordion->second->setVisible(false);
                QString t = accordion->first->text();
                t.replace("  v  ", "  >  ");
                accordion->first->setText(t);
            }
            bool opening = !content->isVisible();
            content->setVisible(opening);
            hdr->setText((opening ? "  v  " : "  >  ") + title);
            accordion->first  = opening ? hdr     : nullptr;
            accordion->second = opening ? content : nullptr;
        });

        sl->addWidget(hdr);
        sl->addWidget(content);
        return cl;
    };

    // Direct-launch button
    auto addModeBtn = [&](QVBoxLayout *cl, const QString &modeId, const QString &label) {
        QPushButton *btn = new QPushButton(label, sc);
        btn->setProperty("active", m_activeMode == modeId);
        connect(btn, &QPushButton::clicked, this, [this, modeId]() {
            onModeButtonClicked(modeId);
        });
        m_modeButtons[modeId] = btn;
        cl->addWidget(btn);
    };

    // Auto-route button: ONE button that launches the mode matching the active
    // radio (USB KISS / Bluetooth KISS / Direwolf) — no sub-menu, no choice.
    auto addAutoBtn = [&](QVBoxLayout *cl, const QString &label,
                          const QMap<QString,QString> &map) {
        QPushButton *btn = new QPushButton(label, sc);
        // Register under each mapped id so the active-state refresh highlights
        // this button whichever variant is running.
        for (const QString &mid : map.values()) {
            if (m_activeMode == mid) btn->setProperty("active", true);
            m_modeButtons[mid] = btn;
        }
        connect(btn, &QPushButton::clicked, this, [this, map]() {
            const QString modeId = resolveAutoMode(map);
            if (!modeId.isEmpty()) onModeButtonClicked(modeId);
        });
        cl->addWidget(btn);
    };

    // Multi-mode expander: each modem button launches a different modeId
    using ModeList = QList<QPair<QString,QString>>;
    auto addMultiMode = [&](QVBoxLayout *cl, const QString &groupLabel, const ModeList &modes) {
        QPushButton *groupBtn = new QPushButton(groupLabel, sc);

        QWidget *modemWidget = new QWidget(sc);
        modemWidget->setVisible(false);
        QGridLayout *mg = new QGridLayout(modemWidget);
        mg->setContentsMargins(8, 2, 4, 6);
        mg->setSpacing(3);

        int col = 0, row = 0;
        for (const auto &m : modes) {
            QString modeId = m.first;
            QString mlbl   = m.second;
            QPushButton *mb = new QPushButton(mlbl, modemWidget);
            mb->setObjectName("modemBtn");
            mb->setProperty("active", m_activeMode == modeId);
            m_modeButtons[modeId] = mb;
            connect(mb, &QPushButton::clicked, this, [this, modeId, modemWidget]() {
                modemWidget->setVisible(false);
                onModeButtonClicked(modeId);
            });
            mg->addWidget(mb, row, col++);
            if (col >= 3) { col = 0; row++; }
        }

        connect(groupBtn, &QPushButton::clicked, this, [modemWidget]() {
            modemWidget->setVisible(!modemWidget->isVisible());
        });

        cl->addWidget(groupBtn);
        cl->addWidget(modemWidget);
    };

    // Param-mode expander: all modem buttons launch same modeId with different param
    using ModemList = QList<QPair<QString,QString>>;
    auto addParamMode = [&](QVBoxLayout *cl, const QString &modeId,
                            const QString &label, const ModemList &modems) {
        QPushButton *modeBtn = new QPushButton(label, sc);
        modeBtn->setProperty("active", m_activeMode == modeId);
        m_modeButtons[modeId] = modeBtn;

        QWidget *modemWidget = new QWidget(sc);
        modemWidget->setVisible(false);
        QGridLayout *mg = new QGridLayout(modemWidget);
        mg->setContentsMargins(8, 2, 4, 6);
        mg->setSpacing(3);

        int col = 0, row = 0;
        for (const auto &m : modems) {
            QString key  = m.first;
            QString mlbl = m.second;
            QPushButton *mb = new QPushButton(mlbl, modemWidget);
            mb->setObjectName("modemBtn");
            connect(mb, &QPushButton::clicked, this, [this, modeId, key, mlbl, label, modemWidget]() {
                modemWidget->setVisible(false);
                if (tryStartPool(modeId, key)) return;   // multi-rig: modem drives band+chain
                if (!canStartNewMode()) return;
                if (!resolveAndSelectRig(modeId)) return;
                QJsonObject params;
                params["modem"] = key;
                m_supervisor->startMode(modeId, params);
                m_userConfig->addToRecent(modeId + ":" + key);
                refreshRecentModes();
                setActiveMode(modeId, label + " - " + mlbl, key);
                fastPoll();
            });
            mg->addWidget(mb, row, col++);
            if (col >= 3) { col = 0; row++; }
        }

        connect(modeBtn, &QPushButton::clicked, this, [modemWidget]() {
            modemWidget->setVisible(!modemWidget->isVisible());
        });

        cl->addWidget(modeBtn);
        cl->addWidget(modemWidget);
    };

    // Auto row WITH a speed choice (YAAC, Mesh25): the expander shows the
    // options, and the mode VARIANT is still resolved from the active radio
    // at click time. The composite "id:value" start path carries the param
    // (hardware-TNC variants ignore it — their speed lives in the radio).
    auto addAutoParamMode = [&](QVBoxLayout *cl, const QString &label,
                                const QMap<QString,QString> &map,
                                const ModemList &opts) {
        QPushButton *groupBtn = new QPushButton(label, sc);
        for (const QString &mid : map.values()) {
            if (m_activeMode == mid) groupBtn->setProperty("active", true);
            m_modeButtons[mid] = groupBtn;
        }
        QWidget *ow = new QWidget(sc);
        ow->setVisible(false);
        QGridLayout *og = new QGridLayout(ow);
        og->setContentsMargins(8, 2, 4, 6);
        og->setSpacing(3);
        int col = 0, row = 0;
        for (const auto &o : opts) {
            QPushButton *ob = new QPushButton(o.second, ow);
            ob->setObjectName("modemBtn");
            const QString key = o.first;
            connect(ob, &QPushButton::clicked, this, [this, map, key, ow]() {
                ow->setVisible(false);
                const QString modeId = resolveAutoMode(map);
                if (!modeId.isEmpty()) onModeButtonClicked(modeId + ":" + key);
            });
            og->addWidget(ob, row, col++);
            if (col >= 3) { col = 0; row++; }
        }
        connect(groupBtn, &QPushButton::clicked, this, [ow]() {
            ow->setVisible(!ow->isVisible());
        });
        cl->addWidget(groupBtn);
        cl->addWidget(ow);
    };

    // --- RECENT MODES ---
    {
        QLabel *recentTitle = new QLabel((m_language == "fr" ? "⭐ RÉCENTS" : "⭐ RECENT"), sc);
        recentTitle->setObjectName("sectionTitle");
        recentTitle->setContentsMargins(8, 6, 0, 2);
        // Title line: "RECENT" on the left, a small [x] on the right that
        // empties the list (after a confirmation).
        QHBoxLayout *recentHead = new QHBoxLayout();
        recentHead->setContentsMargins(0, 0, 8, 0);
        recentHead->setSpacing(0);
        recentHead->addWidget(recentTitle, 1);
        m_recentClear = new QPushButton(sc);
        m_recentClear->setIcon(crossIcon(10, QColor("#bbbbbb"), 1.6, devicePixelRatioF()));
        m_recentClear->setIconSize(QSize(10, 10));
        m_recentClear->setFixedSize(24, 22);
        m_recentClear->setCursor(Qt::PointingHandCursor);
        m_recentClear->setFocusPolicy(Qt::NoFocus);
        m_recentClear->setToolTip(m_language == "fr" ? QStringLiteral("Vider la liste des r\u00e9cents")
                                                      : QStringLiteral("Clear the Recent list"));
        m_recentClear->setStyleSheet(
            "QPushButton { background: transparent; color: #888888; border: 1px solid #555555;"
            "  border-radius: 4px; padding: 0; margin: 0; text-align: center; }"
            "QPushButton:hover { background: #3d3d3d; border-color: #aaaaaa; }"
            "QPushButton:pressed { background: #333333; }");
        connect(m_recentClear, &QPushButton::clicked, this, &MainWindow::clearRecentModes);
        recentHead->addWidget(m_recentClear, 0, Qt::AlignBottom);
        sl->addLayout(recentHead);

        // (the message line is created above the scroll area: here it
        // scrolled out of view with the list)

        QWidget *recentBox = new QWidget(sc);
        m_recentLayout = new QVBoxLayout(recentBox);
        m_recentLayout->setContentsMargins(6, 6, 6, 8);
        m_recentLayout->setSpacing(5);
        sl->addWidget(recentBox);
        sl->addWidget(makeSep(sc));

        refreshRecentModes();
    }

    // --- JSON-driven groups (system default + user overrides merged by MenuLoader) ---
    for (const MenuLoader::Group &g : m_menu->menu()) {
        const QString title = (m_language == "fr" && !g.titleFr.isEmpty()) ? g.titleFr : g.titleEn;
        QVBoxLayout *cl = addSection(title);
        for (const MenuLoader::Item &it : g.items) {
            const QString label = MenuLoader::labelFor(it.label, it.labelTouch, /*touch*/ false);
            switch (it.type) {
            case MenuLoader::ItemType::Mode:
                addModeBtn(cl, it.id, label);
                break;
            case MenuLoader::ItemType::Multi: {
                ModeList ml;
                for (const MenuLoader::ModeRef &m : it.modes) {
                    const QString mlbl = MenuLoader::labelFor(m.label, m.labelTouch, false);
                    if (!m.paramKey.isEmpty() && !m.options.isEmpty()) {
                        // A sub-mode with a speed choice becomes one entry
                        // per option; the composite id carries the param.
                        for (const MenuLoader::ParamOption &o : m.options)
                            ml.append({m.id + ":" + o.value,
                                       mlbl + " " + MenuLoader::labelFor(o.label, o.labelTouch, false)});
                    } else {
                        ml.append({m.id, mlbl});
                    }
                }
                addMultiMode(cl, label, ml);
                break;
            }
            case MenuLoader::ItemType::Param: {
                ModemList opts;
                for (const MenuLoader::ParamOption &o : it.options) {
                    opts.append({o.value, MenuLoader::labelFor(o.label, o.labelTouch, false)});
                }
                addParamMode(cl, it.id, label, opts);
                break;
            }
            case MenuLoader::ItemType::Toggle: {
                QPushButton *tb = makeToggleBtn(it, sc, /*touch*/ false);
                cl->addWidget(tb);
                break;
            }
            case MenuLoader::ItemType::Auto:
                if (!it.paramKey.isEmpty() && !it.options.isEmpty()) {
                    ModemList opts;
                    for (const MenuLoader::ParamOption &o : it.options)
                        opts.append({o.value, MenuLoader::labelFor(o.label, o.labelTouch, false)});
                    addAutoParamMode(cl, label, it.autoMap, opts);
                } else {
                    addAutoBtn(cl, label, it.autoMap);
                }
                break;
            }
        }
    }

    sl->addStretch();
    scroll->setWidget(sc);
    main->addWidget(scroll, 1);

    // Bottom bar — STRIP collapse trigger on the left, LiaisonOS version on
    // the right. Whole bar is clickable; the labels are mouse-transparent so
    // clicks pass through to the QPushButton beneath. Comment out this block
    // to ship without Strip mode (the version label disappears with it).
    {
        QString ver;
        QFile mf("/opt/liaisonos/manifest.json");
        if (mf.open(QFile::ReadOnly)) {
            QJsonDocument doc = QJsonDocument::fromJson(mf.readAll());
            ver = doc.object().value("version").toString();
        }
        if (ver.isEmpty()) {
            QFile vf("/opt/liaisonos/version.txt");
            if (vf.open(QFile::ReadOnly))
                ver = QString::fromUtf8(vf.readAll()).trimmed();
        }

        QPushButton *bottomBar = new QPushButton(central);
        bottomBar->setFixedHeight(28);
        bottomBar->setCursor(Qt::PointingHandCursor);
        bottomBar->setStyleSheet(
            "QPushButton { background: #1a3a2a; color: #cfe07a; border: 1px solid #404e18;"
            "  border-radius: 4px; text-align: left; padding: 0; }"
            "QPushButton:hover { background: #2f3a14; }"
        );
        bottomBar->setToolTip("Collapse to strip mode");

        QHBoxLayout *bl = new QHBoxLayout(bottomBar);
        bl->setContentsMargins(10, 0, 10, 0);
        bl->setSpacing(0);

        QLabel *stripLbl = new QLabel("⮕ STRIP", bottomBar);
        stripLbl->setStyleSheet(
            "color: #cfe07a; font-size: 11px; font-weight: bold; background: transparent; border: none;"
        );
        stripLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
        bl->addWidget(stripLbl);

        bl->addStretch();

        if (!ver.isEmpty()) {
            QLabel *verLbl = new QLabel("LiaisonOS v" + ver, bottomBar);
            verLbl->setStyleSheet(
                "color: #727e40; font-size: 10px; background: transparent; border: none;"
            );
            verLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
            bl->addWidget(verLbl);
        }

        connect(bottomBar, &QPushButton::clicked, this, [this]() { setStripMode(true); });
        main->addWidget(bottomBar);
    }

    // Snap to right edge, full available height (respects panel)
    QRect geo = QApplication::primaryScreen()->availableGeometry();
    setFixedSize(380, geo.height());
    move(geo.right() - 380 + 1, geo.top());
    show();
    reThemeInlineStyles();
}

// ---------------------------------------------------------------------------
// Touch UI
// ---------------------------------------------------------------------------

void MainWindow::buildTouchUI()
{
    clearUI();
    setWindowOpacity(0.92);
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);

    // Fill available screen (respects XFCE panel), stay below other apps
    QRect geo = QApplication::primaryScreen()->availableGeometry();
    setFixedSize(geo.width(), geo.height());
    move(geo.topLeft());
    show();

    QWidget *central = centralWidget();
    QVBoxLayout *root = new QVBoxLayout(central);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // -----------------------------------------------------------------------
    // TOP BAR
    // -----------------------------------------------------------------------
    QWidget *topBar = new QWidget(central);
    topBar->setStyleSheet("background-color: #111111;");
    topBar->setFixedHeight(70);
    QHBoxLayout *tb = new QHBoxLayout(topBar);
    tb->setContentsMargins(16, 8, 16, 8);
    tb->setSpacing(12);

    m_clockLabel = new QLabel("UTC --:--:--", topBar);
    m_clockLabel->setStyleSheet("font-size: 26px; font-weight: bold; color: #b9ce34; font-family: monospace;");
    updateClock();
    tb->addWidget(m_clockLabel);

    tb->addStretch();

    static const QString topBtnSS =
        "QPushButton { background: #2d2d2d; color: #e0e0e0; border: 1px solid #404040;"
        "  border-radius: 6px; font-size: 15px; padding: 0 14px; }"
        "QPushButton:pressed { background: #444; }"
        "QPushButton:checked { background: #2a3310; color: #b9ce34; border-color: #b9ce34; }";

    QPushButton *syncBtn = new QPushButton("Sync", topBar);
    syncBtn->setFixedHeight(48);
    syncBtn->setStyleSheet(topBtnSS);
    connect(syncBtn, &QPushButton::clicked, this, [this]() { openGpsSync(); });
    tb->addWidget(syncBtn);

    tb->addSpacing(6);

    m_trackBtn = new QPushButton("Track", topBar);
    m_trackBtn->setFixedHeight(48);
    m_trackBtn->setCheckable(true);
    m_trackBtn->setChecked(m_userConfig->tracking());
    m_trackBtn->setStyleSheet(topBtnSS);
    connect(m_trackBtn, &QPushButton::toggled, this, [this](bool on) {
        m_userConfig->setTracking(on);
        refreshOperator();
    });
    tb->addWidget(m_trackBtn);

    tb->addSpacing(6);

    m_gpsLabel = new QLabel("GPS: —", topBar);
    m_gpsLabel->setObjectName("gpsLabel");
    m_gpsLabel->setStyleSheet("font-size: 13px; color: #666;");
    tb->addWidget(m_gpsLabel);

    tb->addSpacing(12);

    QPushButton *desktopBtn = new QPushButton("☰", topBar);
    desktopBtn->setFixedSize(48, 48);
    desktopBtn->setStyleSheet("QPushButton { background: #2d2d2d; color: #e0e0e0; border-radius: 6px; font-size: 20px; }"
                              "QPushButton:pressed { background: #444; }");
    desktopBtn->setToolTip("Switch to Desktop Mode");
    connect(desktopBtn, &QPushButton::clicked, this, &MainWindow::onToggleTouchMode);
    tb->addWidget(desktopBtn);

    root->addWidget(topBar);

    // -----------------------------------------------------------------------
    // ACTIVE MODE BAR (hidden when idle)
    // -----------------------------------------------------------------------
    QWidget *modeBar = new QWidget(central);
    modeBar->setStyleSheet("background-color: #0d1f0d; border-bottom: 1px solid #1a4a1a;");
    modeBar->setFixedHeight(54);
    QHBoxLayout *mb = new QHBoxLayout(modeBar);
    mb->setContentsMargins(16, 6, 16, 6);

    m_activeModeLabel = new QLabel("", modeBar);
    m_activeModeLabel->setObjectName("activeModeLabel");
    m_activeModeLabel->setStyleSheet("font-size: 16px; font-weight: bold; color: #b9ce34;");
    mb->addWidget(m_activeModeLabel, 1);

    m_processBox = new QWidget(modeBar);
    QHBoxLayout *pb = new QHBoxLayout(m_processBox);
    pb->setContentsMargins(0, 0, 0, 0);
    pb->setSpacing(8);
    mb->addWidget(m_processBox);

    m_stopBtn = new QPushButton("■", modeBar);
    m_stopBtn->setObjectName("stopBtn");
    m_stopBtn->setToolTip(tr("Stop"));
    m_stopBtn->setFixedHeight(24);
    m_stopBtn->setMinimumWidth(25);
    connect(m_stopBtn, &QPushButton::clicked, this, &MainWindow::onStopClicked);
    mb->addWidget(m_stopBtn);

    modeBar->setVisible(false);
    root->addWidget(modeBar);

    // The message line ("Starting on ...", start errors): under the mode bar,
    // outside the folding sections, so it shows whichever section is open.
    m_recentToastTouch = new QLabel("", central);
    m_recentToastTouch->setObjectName("recentToastTouch");
    m_recentToastTouch->setVisible(false);
    m_recentToastTouch->setAlignment(Qt::AlignCenter);
    m_recentToastTouch->setWordWrap(true);
    m_recentToastTouch->setStyleSheet(
        "background: rgba(185,206,52,0.15);"
        "color: #b9ce34;"
        "border: 1px solid rgba(185,206,52,0.4);"
        "border-radius: 4px;"
        "padding: 8px 12px;"
        "font-size: 14px;"
        "font-weight: 600;"
        "margin: 2px 6px;");
    root->addWidget(m_recentToastTouch);

    // Store modeBar pointer via property for setActiveMode to find
    central->setProperty("touchModeBar", QVariant::fromValue((QWidget*)modeBar));

    // -----------------------------------------------------------------------
    // SCROLL AREA — section cards
    // -----------------------------------------------------------------------
    QScrollArea *scroll = new QScrollArea(central);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setStyleSheet("QScrollArea { border: none; }");
    QScroller::grabGesture(scroll->viewport(), QScroller::LeftMouseButtonGesture);

    QWidget *sc = new QWidget();
    sc->setStyleSheet("background-color: #000000;");
    QVBoxLayout *sl = new QVBoxLayout(sc);
    sl->setContentsMargins(12, 12, 12, 12);
    sl->setSpacing(8);

    // Accordion tracking
    using AccordionPair = std::pair<QPushButton*, QWidget*>;
    auto accordion = std::make_shared<AccordionPair>(nullptr, nullptr);

    // Stylesheets
    const QString cardSS =
        "QPushButton { background-color: #000000; color: #e0e0e0;"
        "  border: 1px solid #3a3a3a; border-radius: 10px;"
        "  font-size: 14px; font-weight: bold; }"
        "QPushButton:pressed { background-color: #2a3310; color: #b9ce34; border-color: #b9ce34; }"
        "QPushButton[active=\"true\"] { background-color: #2a3310; color: #b9ce34; border: 1px solid #b9ce34; }";

    const QString modemBtnSS =
        "QPushButton { background-color: #1e2a1e; color: #b2c84e;"
        "  border: 1px solid #3a4a16; border-radius: 10px; font-size: 15px; font-weight: bold; }"
        "QPushButton:pressed { background-color: #3a4a16; color: #b9ce34; border-color: #b9ce34; }";

    // makeRow — creates a QWidget row inside a section, returns its QHBoxLayout
    auto makeRow = [](QVBoxLayout *sectionVL, QWidget *parent) -> QHBoxLayout* {
        QWidget *rowW = new QWidget(parent);
        QHBoxLayout *hl = new QHBoxLayout(rowW);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(8);
        sectionVL->addWidget(rowW);
        return hl;
    };

    // makePicker — creates a hidden picker widget below a row (with mode label)
    auto makePicker = [](QVBoxLayout *sectionVL, QWidget *parent) -> std::tuple<QWidget*, QLabel*, QHBoxLayout*> {
        QWidget *pw = new QWidget(parent);
        pw->setStyleSheet("background-color: #161f16; border-radius: 10px;");
        QVBoxLayout *vl = new QVBoxLayout(pw);
        vl->setContentsMargins(10, 8, 10, 8);
        vl->setSpacing(6);
        QLabel *titleLbl = new QLabel(pw);
        titleLbl->setAlignment(Qt::AlignCenter);
        titleLbl->setStyleSheet("color: #d8ee82; font-size: 13px; font-weight: bold; background: transparent;");
        vl->addWidget(titleLbl);
        QWidget *btnRow = new QWidget(pw);
        QHBoxLayout *hl = new QHBoxLayout(btnRow);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(8);
        vl->addWidget(btnRow);
        pw->setVisible(false);
        sectionVL->addWidget(pw);
        return {pw, titleLbl, hl};
    };

    // addTouchSection — returns the content QVBoxLayout
    auto addTouchSection = [&](const QString &title, bool expanded = false) -> QVBoxLayout* {
        QPushButton *hdr = new QPushButton((expanded ? "▼  " : "▶  ") + title, sc);
        hdr->setStyleSheet(
            "QPushButton { background-color: #2a2a2a; color: #cccccc; border: none;"
            "  border-radius: 8px; padding: 14px 16px; font-size: 15px; font-weight: bold; text-align: left; }"
            "QPushButton:pressed { background-color: #333; }");
        hdr->setMinimumHeight(52);

        QWidget *content = new QWidget(sc);
        content->setStyleSheet("background-color: #1e1e1e; border-radius: 0 0 8px 8px;");
        content->setVisible(expanded);
        QVBoxLayout *cl = new QVBoxLayout(content);
        cl->setContentsMargins(10, 8, 10, 10);
        cl->setSpacing(8);

        if (expanded) {
            accordion->first  = hdr;
            accordion->second = content;
        }

        connect(hdr, &QPushButton::clicked, sc, [accordion, hdr, content]() {
            if (accordion->second && accordion->second != content) {
                accordion->second->setVisible(false);
                accordion->first->setText(accordion->first->text().replace("▼  ", "▶  "));
            }
            bool open = !content->isVisible();
            content->setVisible(open);
            hdr->setText((open ? "▼  " : "▶  ") + hdr->text().mid(3));
            if (open) { accordion->first = hdr; accordion->second = content; }
            else      { accordion->first = nullptr; accordion->second = nullptr; }
        });

        sl->addWidget(hdr);
        sl->addWidget(content);
        return cl;
    };

    // -----------------------------------------------------------------------
    // OPERATOR + INTERFACES — side by side on one row, editors expand below
    // -----------------------------------------------------------------------
    {
        static const QString fieldSS =
            "background: #2d2d2d; color: #e0e0e0; border: 1px solid #444;"
            "border-radius: 6px; padding: 8px; font-size: 16px;";
        static const QString fieldLabelSS = "color: #888; font-size: 12px;";
        static const QString cardHdrSS =
            "background-color: #2a2a2a; border-radius: 8px;";

        // ---- Header row: OPERATOR card | INTERFACES card ----
        // Wrap in a QWidget so the layout has a proper parent before adding children
        QWidget *headerRow = new QWidget(sc);
        QHBoxLayout *headerHL = new QHBoxLayout(headerRow);
        headerHL->setContentsMargins(0, 0, 0, 0);
        headerHL->setSpacing(8);
        sl->addWidget(headerRow);

        // OPERATOR card
        QWidget *opSection = new QWidget(headerRow);
        opSection->setStyleSheet(cardHdrSS);
        opSection->setCursor(Qt::PointingHandCursor);
        opSection->installEventFilter(this);
        opSection->setProperty("action", "operator-edit");
        QVBoxLayout *opVL = new QVBoxLayout(opSection);
        opVL->setContentsMargins(14, 10, 14, 10);
        opVL->setSpacing(3);

        QHBoxLayout *opHdr = new QHBoxLayout();
        QLabel *opTitle = new QLabel("OPERATOR", opSection);
        opTitle->setStyleSheet("color: #ffffff; font-size: 14px; font-weight: bold;");
        QLabel *opPen = new QLabel("✎", opSection);
        opPen->setStyleSheet("color: #666; font-size: 16px;");
        opHdr->addWidget(opTitle);
        opHdr->addStretch();
        opHdr->addWidget(opPen);
        opVL->addLayout(opHdr);

        QHBoxLayout *opInfo = new QHBoxLayout();
        m_callsignLabel = new QLabel(m_userConfig->callsign(), opSection);
        m_callsignLabel->setStyleSheet("font-size: 15px; font-weight: bold; color: #b9ce34;");
        QLabel *opSep = new QLabel(" — ", opSection);
        opSep->setStyleSheet("color: #444; font-size: 14px;");
        QString opGs = m_userConfig->gridSquare();
        m_gridLabel = new QLabel(opGs.isEmpty() ? "—" : opGs, opSection);
        m_gridLabel->setStyleSheet("font-size: 13px; color: #9e9e9e;");
        opInfo->addWidget(m_callsignLabel);
        opInfo->addWidget(opSep);
        opInfo->addWidget(m_gridLabel);
        opInfo->addStretch();
        opVL->addLayout(opInfo);
        headerHL->addWidget(opSection, 1);

        // INTERFACES card
        QWidget *ifSection = new QWidget(headerRow);
        ifSection->setStyleSheet(cardHdrSS);
        m_ifaceSection = ifSection;        // hidden when it has nothing to show
        QVBoxLayout *ifVL = new QVBoxLayout(ifSection);
        ifVL->setContentsMargins(14, 10, 14, 10);
        ifVL->setSpacing(3);

        QHBoxLayout *ifHdr = new QHBoxLayout();
        QLabel *ifTitle = new QLabel("INTERFACES", ifSection);
        ifTitle->setStyleSheet("color: #ffffff; font-size: 14px; font-weight: bold;");
        ifHdr->addWidget(ifTitle);
        ifHdr->addStretch();
        ifVL->addLayout(ifHdr);

        m_tncLabel = new QLabel("", ifSection);
        m_tncLabel->setStyleSheet("font-size: 12px; color: #b9ce34;");
        m_tncLabel->setVisible(false);
        ifVL->addWidget(m_tncLabel);

        headerHL->addWidget(ifSection, 1);

        refreshInterfaces();

        // ---- OPERATOR inline editor (below the row) ----
        m_operatorEditor = new QWidget(sc);
        m_operatorEditor->setVisible(false);
        m_operatorEditor->setStyleSheet("background-color: #1e1e1e; border: 1px solid #444; border-radius: 8px;");
        QVBoxLayout *oel = new QVBoxLayout(m_operatorEditor);
        oel->setContentsMargins(14, 14, 14, 14);
        oel->setSpacing(10);

        auto addTouchField = [&](const QString &lbl, QLineEdit *&field,
                                  const QString &placeholder, bool pw = false) {
            QLabel *l = new QLabel(lbl, m_operatorEditor);
            l->setStyleSheet(fieldLabelSS);
            oel->addWidget(l);
            field = new QLineEdit(m_operatorEditor);
            field->setPlaceholderText(placeholder);
            field->setMinimumHeight(46);
            field->setStyleSheet(fieldSS);
            if (pw) field->setEchoMode(QLineEdit::Password);
            oel->addWidget(field);
        };

        buildCallsignRow(oel, true);
        addTouchField("Grid Square",      m_editGrid,     "e.g. FN35fl");
        addTouchField("Latitude",         m_editLat,      "e.g. 45.5017 (optional)");
        addTouchField("Longitude",        m_editLon,      "e.g. -73.5673 (optional)");
        addTouchField("Name",             m_editName,     "Your name (optional)");
        addTouchField("Winlink Password", m_editPassword, "••••••••", true);

        QLabel *ll = new QLabel("Language", m_operatorEditor);
        ll->setStyleSheet(fieldLabelSS);
        oel->addWidget(ll);
        m_editLang = new QComboBox(m_operatorEditor);
        m_editLang->addItem("English", "en");
        m_editLang->addItem("Français", "fr");
        m_editLang->setMinimumHeight(46);
        m_editLang->setStyleSheet("background: #2d2d2d; color: #e0e0e0; border: 1px solid #444; border-radius: 6px; padding: 6px; font-size: 16px;");
        oel->addWidget(m_editLang);

        QHBoxLayout *opBtnRow = new QHBoxLayout();
        QPushButton *opSave   = new QPushButton("Save",   m_operatorEditor);
        QPushButton *opCancel = new QPushButton("Cancel", m_operatorEditor);
        opSave->setMinimumHeight(52);
        opCancel->setMinimumHeight(52);
        opSave->setStyleSheet("background: #56691a; color: #fff; border-radius: 6px; font-size: 16px; font-weight: bold;");
        opCancel->setStyleSheet("background: #444; color: #e0e0e0; border-radius: 6px; font-size: 16px;");
        opBtnRow->addWidget(opSave);
        opBtnRow->addWidget(opCancel);
        oel->addLayout(opBtnRow);

        connect(opSave,   &QPushButton::clicked, this, &MainWindow::saveOperator);
        connect(opCancel, &QPushButton::clicked, this, &MainWindow::toggleOperatorEditor);
        sl->addWidget(m_operatorEditor);

        // ---- INTERFACES inline editor (below the row) ----
        m_ifaceEditor = new QWidget(sc);
        m_ifaceEditor->setVisible(false);
        m_ifaceEditor->setStyleSheet("background-color: #1e1e1e; border: 1px solid #444; border-radius: 8px;");
        QVBoxLayout *iel = new QVBoxLayout(m_ifaceEditor);
        iel->setContentsMargins(14, 14, 14, 14);
        iel->setSpacing(10);

        QLabel *rl = new QLabel("Select Radio", m_ifaceEditor);
        rl->setStyleSheet("color: #888; font-size: 12px;");
        iel->addWidget(rl);

        m_radioCombo = new QComboBox(m_ifaceEditor);
        m_radioCombo->setMinimumHeight(50);
        m_radioCombo->setStyleSheet("background: #2d2d2d; color: #e0e0e0; border: 1px solid #444; border-radius: 6px; padding: 6px; font-size: 16px;");
        iel->addWidget(m_radioCombo);

        QHBoxLayout *ifBtnRow = new QHBoxLayout();
        QPushButton *ifApply  = new QPushButton("Apply",  m_ifaceEditor);
        QPushButton *ifCancel = new QPushButton("Cancel", m_ifaceEditor);
        ifApply->setMinimumHeight(52);
        ifCancel->setMinimumHeight(52);
        ifApply->setStyleSheet("background: #56691a; color: #fff; border-radius: 6px; font-size: 16px; font-weight: bold;");
        ifCancel->setStyleSheet("background: #444; color: #e0e0e0; border-radius: 6px; font-size: 16px;");
        ifBtnRow->addWidget(ifApply);
        ifBtnRow->addWidget(ifCancel);
        iel->addLayout(ifBtnRow);

        connect(ifApply,  &QPushButton::clicked, this, &MainWindow::applyRadio);
        connect(ifCancel, &QPushButton::clicked, this, &MainWindow::toggleIfaceEditor);
        sl->addWidget(m_ifaceEditor);
    }

    // addCard — simple mode card, captured by value in slot
    auto addCard = [&](QHBoxLayout *row, const QString &modeId, const QString &label) {
        QPushButton *btn = new QPushButton(label, sc);
        btn->setMinimumHeight(80);
        btn->setStyleSheet(cardSS);
        connect(btn, &QPushButton::clicked, this, [this, modeId]() { onModeButtonClicked(modeId); });
        m_modeButtons[modeId] = btn;
        row->addWidget(btn, 1);
    };

    // --- RECENT MODES (touch) ---
    {
        QVBoxLayout *cl = addTouchSection((m_language == "fr" ? "⭐ RÉCENTS" : "⭐ RECENT"), true);
        QWidget *cw = qobject_cast<QWidget*>(cl->parent());

        // (the message line is created under the mode bar, outside the
        // sections: inside RECENT it was hidden as soon as another section opened)

        QHBoxLayout *row = makeRow(cl, cw);
        m_recentTouchLayout = new QHBoxLayout();
        m_recentTouchLayout->setSpacing(8);
        row->addLayout(m_recentTouchLayout, 1);
        // [x] at the right end of the row: empties the list (after a confirmation).
        m_recentClearTouch = new QPushButton(cw);
        m_recentClearTouch->setIcon(crossIcon(22, QColor("#cccccc"), 2.6, devicePixelRatioF()));
        m_recentClearTouch->setIconSize(QSize(22, 22));
        m_recentClearTouch->setFixedWidth(56);
        m_recentClearTouch->setMinimumHeight(80);
        m_recentClearTouch->setFocusPolicy(Qt::NoFocus);
        m_recentClearTouch->setStyleSheet(
            "QPushButton { background-color: #2a2a2a; color: #aaaaaa; border: 1px solid #555555;"
            "  border-radius: 8px; padding: 0; margin: 0; text-align: center; }"
            "QPushButton:pressed { background-color: #444444; }");
        connect(m_recentClearTouch, &QPushButton::clicked, this, &MainWindow::clearRecentModes);
        row->addWidget(m_recentClearTouch);
        refreshRecentModes();
    }

    // --- JSON-driven groups (system default + user overrides merged by MenuLoader) ---
    // Cards distribute 3-per-row inside each section, matching today's layout.
    const int CARDS_PER_ROW = 3;
    for (const MenuLoader::Group &g : m_menu->menu()) {
        const QString title = (m_language == "fr" && !g.titleFr.isEmpty()) ? g.titleFr : g.titleEn;
        QVBoxLayout *cl = addTouchSection(title);
        QWidget *cw = qobject_cast<QWidget*>(cl->parent());

        // One picker per section, shared by all multi/param items in this group.
        // Created lazily so groups with only simple modes don't get an empty picker widget.
        QWidget       *pw  = nullptr;
        QLabel        *lbl = nullptr;
        QHBoxLayout   *phl = nullptr;
        auto ensurePicker = [&]() {
            if (!pw) { auto t = makePicker(cl, cw); pw = std::get<0>(t); lbl = std::get<1>(t); phl = std::get<2>(t); }
        };

        QHBoxLayout *row = nullptr;
        int colsInRow = 0;
        auto nextRow = [&]() {
            if (row && colsInRow > 0 && colsInRow < CARDS_PER_ROW)
                row->addStretch(CARDS_PER_ROW - colsInRow);
            row = makeRow(cl, cw);
            colsInRow = 0;
        };

        for (const MenuLoader::Item &it : g.items) {
            if (colsInRow >= CARDS_PER_ROW || !row) nextRow();
            const QString itemLabel = MenuLoader::labelFor(it.label, it.labelTouch, /*touch*/ true);

            switch (it.type) {
            case MenuLoader::ItemType::Mode:
                addCard(row, it.id, itemLabel);
                break;

            case MenuLoader::ItemType::Multi: {
                ensurePicker();
                QPushButton *btn = new QPushButton(itemLabel, cw);
                btn->setMinimumHeight(80);
                btn->setStyleSheet(cardSS);
                // Capture modes by value so the lambda owns its own copy
                QList<QPair<QString,QString>> ml;
                for (const MenuLoader::ModeRef &m : it.modes) {
                    const QString mlbl = MenuLoader::labelFor(m.label, m.labelTouch, true);
                    if (!m.paramKey.isEmpty() && !m.options.isEmpty()) {
                        // One entry per speed option; composite id carries it.
                        for (const MenuLoader::ParamOption &o : m.options)
                            ml.append({m.id + ":" + o.value,
                                       mlbl + " " + MenuLoader::labelFor(o.label, o.labelTouch, true)});
                    } else {
                        ml.append({m.id, mlbl});
                    }
                }
                connect(btn, &QPushButton::clicked, this,
                        [this, pw, lbl, phl, modemBtnSS, ml, itemLabel]() {
                    const bool open = pw->isVisible() && pw->property("owner").toString() == itemLabel;   // open FOR THIS item
                    pw->setProperty("owner", itemLabel);
                    QLayoutItem *qi; while ((qi=phl->takeAt(0))) { if(qi->widget()) qi->widget()->deleteLater(); delete qi; }
                    pw->setVisible(!open);
                    if (!open) {
                        lbl->setText("— " + itemLabel + " —");
                        for (const auto &m : ml) {
                            QPushButton *mb = new QPushButton(m.second, pw);
                            mb->setMinimumHeight(68); mb->setStyleSheet(modemBtnSS);
                            QString mid = m.first;
                            connect(mb, &QPushButton::clicked, this, [this, mid, pw](){
                                onModeButtonClicked(mid); pw->setVisible(false);
                            });
                            phl->addWidget(mb, 1);
                        }
                        phl->addStretch();
                    }
                });
                row->addWidget(btn, 1);
                break;
            }

            case MenuLoader::ItemType::Param: {
                ensurePicker();
                QPushButton *btn = new QPushButton(itemLabel, cw);
                btn->setMinimumHeight(80);
                btn->setStyleSheet(cardSS);
                const QString modeId   = it.id;
                const QString paramKey = it.paramKey.isEmpty() ? "modem" : it.paramKey;
                QList<QPair<QString,QString>> ol;
                for (const MenuLoader::ParamOption &o : it.options) {
                    ol.append({o.value, MenuLoader::labelFor(o.label, o.labelTouch, true)});
                }
                connect(btn, &QPushButton::clicked, this,
                        [this, pw, lbl, phl, modemBtnSS, ol, itemLabel, modeId, paramKey]() {
                    const bool open = pw->isVisible() && pw->property("owner").toString() == itemLabel;   // open FOR THIS item
                    pw->setProperty("owner", itemLabel);
                    QLayoutItem *qi; while ((qi=phl->takeAt(0))) { if(qi->widget()) qi->widget()->deleteLater(); delete qi; }
                    pw->setVisible(!open);
                    if (!open) {
                        lbl->setText("— " + itemLabel + " —");
                        for (const auto &o : ol) {
                            QPushButton *mb = new QPushButton(o.second, pw);
                            mb->setMinimumHeight(68); mb->setStyleSheet(modemBtnSS);
                            QString k = o.first;
                            connect(mb, &QPushButton::clicked, this,
                                    [this, modeId, paramKey, k, pw]() {
                                pw->setVisible(false);
                                if (tryStartPool(modeId, k)) return;   // multi-rig: modem drives band+chain
                                if (!canStartNewMode()) return;
                                if (!resolveAndSelectRig(modeId)) return;
                                QJsonObject p; p[paramKey] = k;
                                m_supervisor->startMode(modeId, p);
                                setActiveMode(modeId, m_modeLoader->nameForId(modeId, m_language), k);
                                fastPoll();
                            });
                            phl->addWidget(mb, 1);
                        }
                        phl->addStretch();
                    }
                });
                row->addWidget(btn, 1);
                break;
            }
            case MenuLoader::ItemType::Toggle: {
                QPushButton *tb = makeToggleBtn(it, cw, /*touch*/ true);
                tb->setMinimumHeight(80);
                row->addWidget(tb, 1);
                break;
            }
            case MenuLoader::ItemType::Auto: {
                QPushButton *btn = new QPushButton(itemLabel, cw);
                btn->setMinimumHeight(80);
                btn->setStyleSheet(cardSS);
                QMap<QString,QString> amap = it.autoMap;
                for (const QString &mid : amap.values()) m_modeButtons[mid] = btn;
                if (!it.paramKey.isEmpty() && !it.options.isEmpty()) {
                    // Auto row with a speed choice: picker shows the options,
                    // the variant is still resolved from the active radio at
                    // click (hardware-TNC variants ignore the param).
                    ensurePicker();
                    QList<QPair<QString,QString>> ol;
                    for (const MenuLoader::ParamOption &o : it.options)
                        ol.append({o.value, MenuLoader::labelFor(o.label, o.labelTouch, true)});
                    connect(btn, &QPushButton::clicked, this,
                            [this, pw, lbl, phl, modemBtnSS, ol, itemLabel, amap]() {
                        const bool open = pw->isVisible() && pw->property("owner").toString() == itemLabel;   // open FOR THIS item
                    pw->setProperty("owner", itemLabel);
                        QLayoutItem *qi; while ((qi=phl->takeAt(0))) { if(qi->widget()) qi->widget()->deleteLater(); delete qi; }
                        pw->setVisible(!open);
                        if (!open) {
                            lbl->setText("— " + itemLabel + " —");
                            for (const auto &o : ol) {
                                QPushButton *mb = new QPushButton(o.second, pw);
                                mb->setMinimumHeight(68); mb->setStyleSheet(modemBtnSS);
                                QString k = o.first;
                                connect(mb, &QPushButton::clicked, this, [this, amap, k, pw]() {
                                    pw->setVisible(false);
                                    const QString modeId = resolveAutoMode(amap);
                                    if (!modeId.isEmpty()) onModeButtonClicked(modeId + ":" + k);
                                });
                                phl->addWidget(mb, 1);
                            }
                            phl->addStretch();
                        }
                    });
                } else {
                    connect(btn, &QPushButton::clicked, this, [this, amap]() {
                        const QString modeId = resolveAutoMode(amap);
                        if (!modeId.isEmpty()) onModeButtonClicked(modeId);
                    });
                }
                row->addWidget(btn, 1);
                break;
            }
            }
            ++colsInRow;
        }
        // Fill the last row to keep card sizing consistent (matches old hardcoded `row1->addStretch(1)`)
        if (row && colsInRow > 0 && colsInRow < CARDS_PER_ROW)
            row->addStretch(CARDS_PER_ROW - colsInRow);
    }

    sl->addStretch();
    scroll->setWidget(sc);
    root->addWidget(scroll, 1);

    // A mode of the old single-rig engine that is running keeps its bar and
    // STOP across a rebuild (the Desktop and Strip layouts already did this).
    if (!m_activeMode.isEmpty()) {
        if (m_activeModeLabel) {
            m_activeModeLabel->setText(m_activeModeName.isEmpty()
                ? m_modeLoader->nameForId(m_activeMode, m_language) : m_activeModeName);
            m_activeModeLabel->setVisible(true);
        }
        if (m_stopBtn) m_stopBtn->setVisible(true);
        modeBar->setVisible(true);
    }

    refreshOperator();
    reThemeInlineStyles();
}

// ---------------------------------------------------------------------------
// Strip UI — 80px collapsed sidebar (Desktop mode only)
// ---------------------------------------------------------------------------

void MainWindow::buildStripUI()
{
    clearUI();
    setWindowOpacity(0.92);
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);

    const int STRIP_W = 80;
    const int TILE_H  = 50;

    QWidget *central = new QWidget(this);
    central->setStyleSheet(
        "QWidget         { background: #0d0d0d; color: #e0e0e0; }"
        "QPushButton     { background: #000000; color: #e0e0e0; border: 1px solid #2a2a2a; border-radius: 4px; }"
        "QPushButton:hover { background: #2a2a2a; }"
        "QLabel#tile_label { color: #888; font-size: 9px; }"
        "QLabel#tile_value { color: #e0e0e0; font-size: 11px; font-weight: bold; }"
    );
    setCentralWidget(central);

    QVBoxLayout *col = new QVBoxLayout(central);
    col->setContentsMargins(4, 4, 4, 4);
    col->setSpacing(4);

    // Helper: build a stacked tile (small label on top, big value below)
    auto makeTile = [&](QLabel *&valueOut, const QString &labelText) {
        QFrame *frame = new QFrame(central);
        frame->setFixedHeight(TILE_H);
        frame->setStyleSheet("QFrame { background: #131313; border-radius: 4px; }");
        QVBoxLayout *vl = new QVBoxLayout(frame);
        vl->setContentsMargins(4, 2, 4, 2);
        vl->setSpacing(0);
        if (!labelText.isEmpty()) {
            QLabel *lbl = new QLabel(labelText, frame);
            lbl->setObjectName("tile_label");
            lbl->setAlignment(Qt::AlignCenter);
            vl->addWidget(lbl);
        }
        valueOut = new QLabel(frame);
        valueOut->setObjectName("tile_value");
        valueOut->setAlignment(Qt::AlignCenter);
        vl->addWidget(valueOut, 1);
        col->addWidget(frame);
    };

    // Clock (HH:MM only — smaller font to fit at 80px)
    makeTile(m_clockLabel, "");
    m_clockLabel->setStyleSheet("color: #b9ce34; font-size: 13px; font-weight: bold;");

    // GPS state — no sub-label, the colored text already says "GPS"
    makeTile(m_gpsLabel, "");

    // Operator tile — callsign in yellow on top, grid below in dim
    {
        QFrame *frame = new QFrame(central);
        frame->setFixedHeight(TILE_H);
        frame->setStyleSheet("QFrame { background: #131313; border-radius: 4px; }");
        QVBoxLayout *vl = new QVBoxLayout(frame);
        vl->setContentsMargins(4, 2, 4, 2);
        vl->setSpacing(0);
        m_callsignLabel = new QLabel(m_userConfig->callsign(), frame);
        m_callsignLabel->setAlignment(Qt::AlignCenter);
        m_callsignLabel->setStyleSheet("color: #b9ce34; font-size: 12px; font-weight: bold;");
        vl->addWidget(m_callsignLabel);
        m_gridLabel = new QLabel(m_userConfig->gridSquare(), frame);
        m_gridLabel->setAlignment(Qt::AlignCenter);
        m_gridLabel->setStyleSheet("color: #888; font-size: 10px;");
        vl->addWidget(m_gridLabel);
        col->addWidget(frame);
    }

    // Active mode + Stop button — appears only when a mode is running
    QFrame *modeFrame = new QFrame(central);
    modeFrame->setFixedHeight(TILE_H + 4);
    modeFrame->setStyleSheet("QFrame { background: #131313; border-radius: 4px; }");
    QVBoxLayout *modeVL = new QVBoxLayout(modeFrame);
    modeVL->setContentsMargins(4, 2, 4, 2);
    modeVL->setSpacing(2);
    m_activeModeLabel = new QLabel(modeFrame);
    m_activeModeLabel->setObjectName("tile_value");
    m_activeModeLabel->setAlignment(Qt::AlignCenter);
    // Same green as the desktop UI's #activeModeLabel selector for consistency
    m_activeModeLabel->setStyleSheet("color: #b9ce34; font-size: 11px; font-weight: bold;");
    m_activeModeLabel->setVisible(false);
    modeVL->addWidget(m_activeModeLabel);

    // Square stop button — width = height
    QHBoxLayout *btnRow = new QHBoxLayout();
    btnRow->setContentsMargins(0, 0, 0, 0);
    m_stopBtn = new QPushButton("■", modeFrame);
    m_stopBtn->setObjectName("stopBtn");
    m_stopBtn->setToolTip(tr("Stop"));
    m_stopBtn->setFixedSize(24, 24);
    m_stopBtn->setStyleSheet("background: transparent; color: #e53935; border: none; font-size: 15px; font-weight: bold;");
    m_stopBtn->setVisible(false);
    connect(m_stopBtn, &QPushButton::clicked, this, &MainWindow::onStopClicked);
    btnRow->addStretch();
    btnRow->addWidget(m_stopBtn);
    btnRow->addStretch();
    modeVL->addLayout(btnRow);
    col->addWidget(modeFrame);

    // Recent modes — populated by refreshRecentModes() using m_recentStripLayout
    {
        QFrame *frame = new QFrame(central);
        frame->setStyleSheet("QFrame { background: #131313; border-radius: 4px; }");
        m_recentStripLayout = new QVBoxLayout(frame);
        m_recentStripLayout->setContentsMargins(4, 6, 4, 6);
        m_recentStripLayout->setSpacing(6);  // breathing room between square buttons
        col->addWidget(frame);
    }

    col->addStretch();

    // Expand button at bottom
    QPushButton *expandBtn = new QPushButton("⮜", central);
    expandBtn->setFixedHeight(32);
    expandBtn->setStyleSheet("background: #2f3a14; color: #cfe07a; border: 1px solid #404e18; border-radius: 4px; font-size: 16px; font-weight: bold;");
    expandBtn->setToolTip("Expand dashboard");
    connect(expandBtn, &QPushButton::clicked, this, [this]() { setStripMode(false); });
    col->addWidget(expandBtn);

    // Snap to right edge at strip width
    QRect geo = QApplication::primaryScreen()->availableGeometry();
    setFixedSize(STRIP_W, geo.height());
    move(geo.right() - STRIP_W + 1, geo.top());
    show();

    // Trigger initial population of dynamic fields
    updateClock();
    refreshInterfaces();
    refreshRecentModes();
    if (!m_activeMode.isEmpty()) {
        QString fallback = m_activeModeName.split(' ').first().toUpper();
        m_activeModeLabel->setText(
            m_menu ? m_menu->stripLabelFor(m_activeMode, fallback) : fallback);
        m_activeModeLabel->setVisible(true);
        m_stopBtn->setVisible(true);
    }
    reThemeInlineStyles();
}

// ---------------------------------------------------------------------------
// Interfaces inline editor
// ---------------------------------------------------------------------------

static QList<QJsonObject> loadRadios()
{
    QList<QJsonObject> radios;
    QDir dir("/opt/liaisonos/conf/radios.d");
    for (const QString &fn : dir.entryList({"*.json"}, QDir::Files, QDir::Name)) {
        if (fn == "active-radio.json") continue;
        QFile f(dir.filePath(fn));
        if (!f.open(QIODevice::ReadOnly)) continue;
        QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        // Record the real file stem (e.g. "kenwood-thd75.bt") — BT profiles are
        // named "<id>.bt.json", not "<id>.json", so the JSON "id" alone can't
        // map back to the file. Callers link/select by this stem.
        obj["__file"] = QFileInfo(fn).completeBaseName();
        radios.append(obj);
    }
    return radios;
}

static QString activeRadioId()
{
    QFileInfo fi("/opt/liaisonos/conf/radios.d/active-radio.json");
    if (fi.isSymLink())
        return QFileInfo(fi.symLinkTarget()).completeBaseName();
    return QString();
}

void MainWindow::toggleIfaceEditor()
{
    // LiaisonOS 3.0 rig pool: there is no single "active radio" to select any
    // more. Radios are bound, switched on/off in Radio Config and chosen per
    // mode by the pool, so this inline selector never opens.
    return;
    if (!m_ifaceEditor || !m_radioCombo) return;

    bool opening = !m_ifaceEditor->isVisible();
    if (opening) {
        m_radioCombo->clear();
        m_radioCombo->addItem("— No Radio —", QString());
        QString active = activeRadioId();
        int activeIdx = 0;
        for (const QJsonObject &r : loadRadios()) {
            // Use the file stem (handles "<id>.bt.json") so Apply links the
            // correct file and the active radio pre-selects. Falls back to id.
            QString id       = r.value("__file").toString(r.value("id").toString());
            QString vendor   = r.value("vendor").toString(r.value("manufacturer").toString());
            QString model    = r.value("model").toString();
            QString label    = vendor.isEmpty() ? model : vendor + " " + model;
            // Build notes string
            QStringList notes;
            for (const QJsonValue &n : r.value("notes").toArray())
                notes << n.toString();
            m_radioCombo->addItem(label, id);
            m_radioCombo->setItemData(m_radioCombo->count()-1, notes.join('\n'), Qt::UserRole + 1);
            if (!active.isEmpty() && id == active)
                activeIdx = m_radioCombo->count()-1;
        }
        m_radioCombo->setCurrentIndex(activeIdx);
    }
    m_ifaceEditor->setVisible(opening);
}

void MainWindow::applyRadio()
{
    // Retired with the single-radio model: this wrote the "active radio" link
    // and RESTARTED the shared rig daemon - which must never happen under a
    // radio the pool is running. Nothing reaches it; it does nothing if called.
    return;
    if (!m_radioCombo) return;

    QString radioId = m_radioCombo->currentData(Qt::DisplayRole).isNull()
                          ? m_radioCombo->currentData().toString()
                          : m_radioCombo->currentData().toString();

    // Set active-radio symlink
    QString linkPath = "/opt/liaisonos/conf/radios.d/active-radio.json";
    QFile::remove(linkPath);
    m_rigAutoSelected = false;   // operator picked manually → keep it across stops
    bool kissUsb = false;
    if (!radioId.isEmpty()) {
        QString target = "/opt/liaisonos/conf/radios.d/" + radioId + ".json";
        QFile::link(target, linkPath);

        // Remember the choice on the persistence USB right away: the boot
        // restore sets the active radio from active-radio.txt, so without
        // this a reboot silently brings back whatever radio was last SAVED
        // (e.g. an HT), and the rig comes up with no CAT/PTT.
        QProcess detect;
        detect.start(QStringLiteral("/opt/liaisonos/bin/li-persistence/li-persistence-detect"), QStringList());
        if (detect.waitForFinished(3000)) {
            const QString store = QString::fromUtf8(detect.readAllStandardOutput()).trimmed();
            if (!store.isEmpty() && QDir(store).exists()) {
                QFile f(store + "/active-radio.txt");
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
                    f.write((radioId + ".json\n").toUtf8());
                    f.close();
                }
            }
        }

        // Is this a USB serial KISS TNC profile (e.g. TH-D72)? It has a
        // "kiss_usb" block and no CAT. Then we capture its adapter instead of
        // starting rigctld.
        QFile pf(target);
        if (pf.open(QIODevice::ReadOnly)) {
            QJsonObject o = QJsonDocument::fromJson(pf.readAll()).object();
            kissUsb = o.contains("kiss_usb");
            pf.close();
        }
    }

    if (kissUsb) {
        // USB KISS TNC: record THIS adapter's CP210x serial into a per-station
        // udev rule -> /dev/et-kiss (and NO rigctld — it's a TNC, not a CAT
        // radio). et-kiss-detect also stops any rigctld the DigiRig rule may
        // have started on the same CP210x. sudoers permits it passwordless.
        QProcess::startDetached("sudo",
            {"/opt/liaisonos/sbin/et-kiss-detect"});
    } else if (!radioId.isEmpty()) {
        // Restart rigctld so it re-reads active-radio.json and starts in the
        // right mode for the selected radio (Dummy for cat:false radios, full
        // CAT otherwise). Without this, the user has to unplug/replug the USB
        // to get rigctld to pick up the new config — easy to forget and the
        // next mode start fails with a cryptic "Rig Control Error" from the
        // app (rigctld is still pinned to the previous radio's serial port).
        // sudoers already permits this command without password.
        // First drop any USB-KISS claim left from a KISS radio used before
        // (et-kiss-detect --clear, a no-op if there is none): otherwise a rig
        // on the same kind of CP210x interface (DigiRig...) stays claimed as a
        // TNC - no /dev/et-cat, no CAT/PTT. In order, in the background.
        QProcess::startDetached("sh", {"-c",
            "sudo /opt/liaisonos/sbin/et-kiss-detect --clear; "
            "sudo systemctl restart rigctld"});
    }

    // Build config notes for dialog + document
    QString notes = m_radioCombo->currentData(Qt::UserRole + 1).toString();
    QString label = m_radioCombo->currentText();

    // Save document to ~/Documents
    if (!radioId.isEmpty() && !notes.isEmpty()) {
        QString docsPath = QDir::homePath() + "/Documents";
        QDir().mkpath(docsPath);
        QString safeName = label.replace(' ', '_').replace('/', '-');
        QString docFile  = docsPath + "/liaisonos-radio-" + safeName + ".txt";
        QFile doc(docFile);
        if (doc.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream s(&doc);
            s << "LiaisonOS — Radio Configuration\n";
            s << QString(60, '=') + "\n";
            s << "Radio: " + label + "\n\n";
            s << "Configuration Notes:\n";
            for (const QString &line : notes.split('\n'))
                s << "  • " + line + "\n";
            s << "\n" + QString(60, '=') + "\n";
            doc.close();
        }
    }

    m_ifaceEditor->setVisible(false);
    refreshInterfaces();

    // Show config notes dialog
    if (!notes.isEmpty()) {
        QDialog *dlg = new QDialog(this);
        dlg->setWindowTitle("Radio Configuration — " + label);
        dlg->setMinimumWidth(420);
        QVBoxLayout *dl = new QVBoxLayout(dlg);
        dl->setSpacing(10);
        dl->setContentsMargins(16, 16, 16, 16);

        QLabel *title = new QLabel("<b>Apply these settings on your radio:</b>", dlg);
        title->setStyleSheet("color: #e0e0e0;");
        dl->addWidget(title);

        QLabel *body = new QLabel(dlg);
        body->setStyleSheet("color: #bbbf8d; font-family: monospace; font-size: 11px; background: #111; padding: 8px; border-radius: 4px;");
        QStringList lines = notes.split('\n');
        QStringList html;
        for (const QString &l : lines)
            html << "• " + l.toHtmlEscaped();
        body->setText(html.join("<br>"));
        body->setWordWrap(true);
        dl->addWidget(body);

        if (!radioId.isEmpty()) {
            QLabel *saved = new QLabel("📄 Saved to ~/Documents/liaisonos-radio-" +
                                       label.replace(' ', '_').replace('/', '-') + ".txt", dlg);
            saved->setStyleSheet("color: #666; font-size: 10px;");
            saved->setWordWrap(true);
            dl->addWidget(saved);
        }

        QPushButton *ok = new QPushButton("OK — I've configured my radio", dlg);
        ok->setStyleSheet(themed("background: #56691a; color: #fff; padding: 8px; border-radius: 4px;"));
        connect(ok, &QPushButton::clicked, dlg, &QDialog::accept);
        dl->addWidget(ok);

        dlg->setStyleSheet("background-color: #000000; color: #e0e0e0;");
        dlg->exec();
        dlg->deleteLater();
    }
}

// ---------------------------------------------------------------------------
// Event filter
// ---------------------------------------------------------------------------

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    if ((event->type() == QEvent::ShowToParent || event->type() == QEvent::HideToParent)
        && (obj == m_ifaceSection || obj == m_activeModeLabel || obj == m_processBox)) {
        QTimer::singleShot(0, this, &MainWindow::syncSeparators);
    }
    if (event->type() == QEvent::MouseButtonPress) {
        QWidget *w = qobject_cast<QWidget*>(obj);
        if (w) {
            QString action = w->property("action").toString();
            if (action == "operator-edit") {
                toggleOperatorEditor();
                return true;
            } else if (action == "iface-edit") {
                toggleIfaceEditor();
                return true;
            }
            // Strip-mode recent-mode card click → launch the mode
            QString recentId = w->property("liaisonos_mode_id").toString();
            if (!recentId.isEmpty()) {
                onModeButtonClicked(recentId);
                return true;
            }
        }
    }
    return QMainWindow::eventFilter(obj, event);
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void MainWindow::onTouchModeChanged(bool enabled)
{
    // Strip mode is a Desktop sub-mode; entering Touch mode clears it so
    // that toggling Touch off later returns to full Desktop, not Strip.
    m_stripMode = false;
    if (enabled) buildTouchUI();
    else         buildDesktopUI();
}

void MainWindow::onToggleTouchMode()
{
    m_userConfig->setTouchMode(!m_userConfig->touchMode());
}

QString MainWindow::resolveAutoMode(const QMap<QString, QString> &map) const
{
    // Pick the transport-specific mode from the active radio profile: a
    // "kiss_usb" block -> USB KISS, a "bluetooth" block -> KISS BT, otherwise
    // the "default" (soundcard/Direwolf). So one button follows the rig the
    // operator selected — no second choice needed.
    QString key = "default";
    // The "active radio" file is gone (rig pool): the pool picks the transport
    // for the radio the operator chooses, so the default entry is always used.
    QFile rf{QString()};
    if (rf.open(QIODevice::ReadOnly)) {
        QJsonObject o = QJsonDocument::fromJson(rf.readAll()).object();
        rf.close();
        if (o.contains("kiss_usb"))      key = "kiss_usb";
        else if (o.contains("bluetooth")) key = "bluetooth";
    }
    if (map.contains(key))       return map.value(key);
    return map.value("default");
}

void MainWindow::onModeButtonClicked(const QString &modeId)
{
    // Guard FIRST — if another mode is running, abort. Operator must
    // explicitly Stop or close the running mode before launching another.
    // Prevents the chained side effects (Recent reorder, fake highlight on
    // the new button) that used to happen when supervisor rejected the
    // duplicate launch downstream.
    if (!canStartNewMode()) return;

    // modeId may be a composite "id:modem" stored by addParamMode
    QString baseId = modeId;
    QString modem;
    int sep = modeId.indexOf(':');
    if (sep >= 0) {
        baseId = modeId.left(sep);
        modem  = modeId.mid(sep + 1);
    }

    // (Recent is updated where the start is really sent - a start that is
    // refused or cancelled no longer moves the mode to the top of Recent.)

    // Compose the active-mode display name from menu labels, in the same
    // shape as the Recent buttons so the header and Recent match.
    auto composeDisplay = [&](const QString &id, const QString &modem) {
        QString lbl = m_menu ? m_menu->menuLabelFor(id, id, false) : id;
        QString parent = m_menu ? m_menu->multiParentLabelFor(id, false) : QString();
        if (!parent.isEmpty()) lbl = parent + " - " + lbl;
        if (!modem.isEmpty()) {
            QString modemLbl = m_menu ? m_menu->modemLabelFor(id, modem, modem) : modem;
            lbl += " - " + modemLbl;
        }
        return lbl;
    };

    // The modem / speed choice goes with it: without it a Recent entry such as
    // "LinBPQ - VARA HF" was started as 1200 baud packet.
    if (tryStartPool(baseId, modem)) return;   // multi-rig pool engine handled it

    if (!resolveAndSelectRig(baseId)) return;

    m_userConfig->addToRecent(modeId);
    refreshRecentModes();

    if (!modem.isEmpty()) {
        QJsonObject params;
        params["modem"] = modem;
        m_supervisor->startMode(baseId, params);
        setActiveMode(baseId, composeDisplay(baseId, modem), modem);
    } else {
        m_supervisor->startMode(baseId);
        setActiveMode(baseId, composeDisplay(baseId, QString()), QString());
    }
    fastPoll();
}

void MainWindow::openGpsSync()
{
    // One GPS tool at a time. A second copy (it runs as root) closing later
    // told the dashboard "GPS closed" and could stop the GPS service under
    // the first one.
    if (QProcess::execute("pgrep", {"-x", "QtGpsSync"}) == 0) {
        QProcess::startDetached("wmctrl", {"-x", "-a", "QtGpsSync"});   // bring it forward
        showRecentToast((m_language == "fr")
            ? QStringLiteral("La synchro GPS est d\u00e9j\u00e0 ouverte.")
            : QStringLiteral("GPS Sync is already open."), 4000);
        return;
    }
    QProcess::execute("xhost", {"+local:root"});
    QProcess::startDetached("sudo", {"-E", "QtGpsSync"});
}

void MainWindow::fastPoll()
{
    // Poll a few times after a mode action to get quick feedback
    m_statusTimer->stop();
    int *count = new int(0);
    QTimer *t = new QTimer(this);
    connect(t, &QTimer::timeout, this, [this, t, count]() {
        m_supervisor->requestStatus();
        if (++(*count) >= 3) {
            t->stop();
            t->deleteLater();
            delete count;
            m_statusTimer->start(5000);
        }
    });
    t->start(2000);
}

void MainWindow::onStopClicked()
{
    // Stop every pooled rig via the existing stop-pool IPC (covers pool modes
    // with no window to close, e.g. standalone Mercury / headless TNCs), then
    // the legacy engine. Works regardless of the supervisor's _cmd_stop.
    const QJsonObject pool = m_supervisor->poolStatusSync(1500);
    for (auto it = pool.constBegin(); it != pool.constEnd(); ++it)
        m_supervisor->stopPool(it.key());
    m_supervisor->stopAll();
    setActiveMode(QString());
    fastPoll();
}

void MainWindow::onStatusReceived(const QJsonObject &status)
{
    QString st = status.value("status").toString();
    if (st != "ok") {
        QString msg = status.value("message").toString();
        if (msg.isEmpty())
            msg = (m_language == "fr") ? "li-supervisor n'est pas en cours."
                                       : "li-supervisor is not running.";
        // Don't clear the active mode: statusReceived fires for command
        // responses too, and an error here (e.g. duplicate launch) doesn't
        // mean the running mode stopped.
        // Inline toast above Recent — replaces the modal alert box; the
        // operator gets a brief, glanceable warning instead of a blocking
        // dialog they have to dismiss.
        m_startInFlight.clear();           // a start (or stop) was answered with an error: nothing is "starting"
        showRecentToast(msg, 8000);
        return;
    }

    // The answer to a rig-pool start (it carries "pool" and a "message"): the
    // start has ended, so no mode is "still starting" any more.
    if (status.contains("pool") && status.contains("message"))
        m_startInFlight.clear();

    QString mode     = status.value("mode").toString();
    QString modeName = status.value("mode_name").toString();
    if (modeName.isEmpty())
        modeName = m_modeLoader->nameForId(mode, m_language);
    setActiveMode(mode, modeName);

    // ---- multi-rig pool: reflect running pool modes as "mode ▸ rig" ----
    const QJsonObject pool = m_supervisor->poolStatusSync(1500);
    {
        // What runs in the rig pool, by mode: for the TNC / VARA / Mercury
        // address line, and to end "still starting" once a mode is up.
        QSet<QString> now;
        for (auto it = pool.constBegin(); it != pool.constEnd(); ++it) {
            const QString m = it.value().toObject().value("mode").toString();
            if (!m.isEmpty()) { now.insert(m); m_startInFlight.remove(m); }
        }
        if (now != m_poolModes) { m_poolModes = now; refreshInterfaces(); }
    }
    if (!pool.isEmpty() && m_activeModeLabel) {
        QStringList lines;                 // one mode per line, real app name
        for (auto it = pool.constBegin(); it != pool.constEnd(); ++it) {
            const QJsonObject r = it.value().toObject();
            QString app = r.value("app").toString();
            if (app.isEmpty()) app = r.value("mode").toString();
            QString mdl = r.value("model").toString();
            if (mdl.isEmpty()) mdl = it.key();
            lines << QString("● %1 ▸ %2").arg(app.toHtmlEscaped(), mdl.toHtmlEscaped());
        }
        m_activeModeLabel->setTextFormat(Qt::RichText);
        m_activeModeLabel->setText(lines.join("<br>"));
        m_activeModeLabel->setVisible(true);
        // Pool modes never set m_activeMode, so setActiveMode() never shows the
        // STOP button for them — show it (and the touch mode bar that holds it)
        // here, so a mode with no window to close (standalone Mercury, headless
        // TNCs) can still be stopped. STOP tears down all pool rigs supervisor-
        // side.
        if (m_stopBtn) m_stopBtn->setVisible(true);
        if (centralWidget()) {
            QWidget *mbar = centralWidget()->property("touchModeBar").value<QWidget*>();
            if (mbar) mbar->setVisible(true);
        }
    } else if (pool.isEmpty() && mode.isEmpty() && m_activeModeLabel) {
        // Pool drained AND no legacy mode → clear the stale "● … ▸ …" line.
        // setActiveMode("") can't do this: m_activeMode never leaves "" for
        // pool modes, so its no-change early-return never touches the label.
        m_activeModeLabel->setText("");
        m_activeModeLabel->setVisible(false);
        if (m_stopBtn) m_stopBtn->setVisible(false);
        if (centralWidget()) {
            QWidget *mbar = centralWidget()->property("touchModeBar").value<QWidget*>();
            if (mbar) mbar->setVisible(false);
        }
    }

    // A program of the running mode that crashed is announced in EVERY
    // layout - before any look at the process list, which the Strip does not
    // have and the Touch layout builds differently.
    QJsonArray processes = status.value("processes").toArray();
    {
        QString crashed;
        for (const QJsonValue &v : processes) {
            const QString state = v.toObject().value("state").toString();
            if (state == "CRASHED" || state == "FAILED") crashed = v.toObject().value("name").toString();
        }
        if (!crashed.isEmpty() && crashed != m_lastCrash) {
            m_lastCrash = crashed;
            QProcess::startDetached("notify-send", {"-u", "critical", "-i", "dialog-error",
                                                    "LiaisonOS", "Process crashed: " + crashed});
        } else if (crashed.isEmpty()) {
            m_lastCrash.clear();
        }
    }

    // Update process list
    if (!m_processBox) return;

    // Clear old entries
    qDeleteAll(m_processBox->findChildren<QLabel*>(QString(), Qt::FindDirectChildrenOnly));
    QBoxLayout *procLayout = qobject_cast<QBoxLayout*>(m_processBox->layout());   // vertical (Desktop) or horizontal (Touch)

    bool hasProcs = !processes.isEmpty() && !mode.isEmpty();
    m_processBox->setVisible(hasProcs);

    if (!hasProcs || !procLayout) return;

    QString lastCrash;
    for (const QJsonValue &v : processes) {
        QJsonObject p   = v.toObject();
        QString name    = p.value("name").toString();
        QString state   = p.value("state").toString();
        QString pid     = p.value("pid").toVariant().toString();

        QString color, symbol;
        if (state == "RUNNING")              { color = m_accent; symbol = "●"; }
        else if (state == "CRASHED" ||
                 state == "FAILED")          { color = "#f87171"; symbol = "✗"; lastCrash = name; }
        else                                 { color = "#666666"; symbol = "○"; }

        QString text = QString("<span style='color:%1;'>%2</span>"
                               " <span style='color:#888;'>%3</span>")
                           .arg(color, symbol, name.toHtmlEscaped());
        if (!pid.isEmpty() && state == "RUNNING")
            text += QString(" <span style='color:#555;'>(%1)</span>").arg(pid);

        QLabel *lbl = new QLabel(m_processBox);
        lbl->setTextFormat(Qt::RichText);
        lbl->setText(text);
        lbl->setStyleSheet("font-size: 11px;");
        procLayout->addWidget(lbl);
    }

    Q_UNUSED(lastCrash);                   // (announced above, for every layout)
}

void MainWindow::refreshStatus()
{
    m_supervisor->requestStatus();
    refreshInterfaces();
}

void MainWindow::onScreenGeometryChanged()
{
    if (m_userConfig->touchMode())
        buildTouchUI();
    else if (m_stripMode)
        buildStripUI();
    else
        buildDesktopUI();
}

void MainWindow::onMenuChanged()
{
    // The dashboard-menu JSON (system default or user overrides) changed on
    // disk; rebuild the UI so the new menu structure is reflected. Reuses
    // the same full-rebuild path as a touch-mode toggle.
    if (m_userConfig->touchMode())
        buildTouchUI();
    else if (m_stripMode)
        buildStripUI();
    else
        buildDesktopUI();
}

void MainWindow::setStripMode(bool enabled)
{
    // No-op in touch mode (touch has its own fullscreen layout)
    if (m_userConfig->touchMode()) return;
    if (m_stripMode == enabled) return;
    m_stripMode = enabled;

    const int DESKTOP_W = 380;
    const int STRIP_W   = 80;
    const int targetW   = enabled ? STRIP_W : DESKTOP_W;
    const QRect geo     = QApplication::primaryScreen()->availableGeometry();

    QRect endRect(geo.right() - targetW + 1, geo.top(), targetW, geo.height());

    // Animate window width — right-anchored, so the LEFT edge moves while
    // the right edge stays put. 250ms InOutCubic per design.
    QPropertyAnimation *a = new QPropertyAnimation(this, "geometry", this);
    a->setDuration(250);
    a->setEasingCurve(QEasingCurve::InOutCubic);
    a->setStartValue(geometry());
    a->setEndValue(endRect);

    // Rebuild only AFTER the animation finishes, so the user sees a smooth
    // width shrink/grow of the OLD widget tree, then a clean swap to the
    // new tree once the target geometry is reached.
    connect(a, &QAbstractAnimation::finished, this, [this, enabled]() {
        if (enabled) buildStripUI();
        else         buildDesktopUI();
    });
    a->start(QAbstractAnimation::DeleteWhenStopped);
}

// ---------------------------------------------------------------------------
// setActiveMode
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// canStartNewMode
// ---------------------------------------------------------------------------
//
// Pre-launch guard. Returns true if no mode is currently active. If a mode
// IS active, shows the inline Recent toast and returns false — caller must
// abort. Operator clears the active mode by pressing Stop or by closing the
// mode's own application window (supervisor reports back, m_activeMode clears).
//
bool MainWindow::canStartNewMode()
{
    if (m_activeMode.isEmpty()) return true;

    QString currentName = m_activeModeName.isEmpty() ? m_activeMode : m_activeModeName;
    QString msg = (m_language == "fr")
            ? "Mode actif : " + currentName + " — arrêtez-le d'abord (Stop)."
            : "Mode active: "  + currentName + " — stop it first (Stop button).";
    showRecentToast(msg);
    return false;
}

// ---------------------------------------------------------------------------
// showRecentToast
// ---------------------------------------------------------------------------
//
// Brief inline warning above the Recent section. Used for soft errors
// (e.g. "mode already running") that don't justify a modal box.
//
void MainWindow::showRecentToast(const QString &msg, int durationMs)
{
    QLabel *labels[] = { m_recentToast.data(), m_recentToastTouch.data() };
    bool shown = false;
    for (QLabel *lbl : labels) {
        if (!lbl) continue;
        lbl->setText(msg);
        lbl->setVisible(true);
        shown = true;
    }
    if (!shown) {
        // The Strip layout has no message line: the message is still said,
        // as a desktop notice, never dropped.
        QProcess::startDetached("notify-send",
            {"-i", "dialog-warning", "LiaisonOS Dashboard", msg});
        return;
    }
    // ONE timer, restarted by every message: an earlier message's timer can no
    // longer hide a later one (an error arriving after "Starting on ..." was
    // wiped by that first notice's 4 seconds).
    if (!m_toastTimer) {
        m_toastTimer = new QTimer(this);
        m_toastTimer->setSingleShot(true);
        connect(m_toastTimer, &QTimer::timeout, this, [this]() {
            if (m_recentToast)      m_recentToast->setVisible(false);
            if (m_recentToastTouch) m_recentToastTouch->setVisible(false);
        });
    }
    m_toastTimer->start(durationMs);
}

void MainWindow::onSupervisorLink(bool up)
{
    if (!up) {
        showRecentToast((m_language == "fr")
            ? QStringLiteral("Le superviseur ne r\u00e9pond pas : aucun mode ne peut \u00eatre d\u00e9marr\u00e9 ni arr\u00eat\u00e9 d'ici.")
            : QStringLiteral("The supervisor is not answering: no mode can be started or stopped from here."),
            24 * 3600 * 1000);
    } else {
        showRecentToast((m_language == "fr") ? QStringLiteral("Le superviseur r\u00e9pond de nouveau.")
                                             : QStringLiteral("The supervisor is answering again."), 4000);
    }
}

void MainWindow::onCommandDropped(const QString &what)
{
    showRecentToast((m_language == "fr")
        ? QStringLiteral("NON envoy\u00e9 (%1) : le superviseur ne r\u00e9pond pas.").arg(what)
        : QStringLiteral("NOT sent (%1): the supervisor is not answering.").arg(what), 8000);
}

// ---------------------------------------------------------------------------

void MainWindow::setActiveRadioFile(const QString &rigId)
{
    // Retired: the "active radio" link is no longer written (rig pool).
    Q_UNUSED(rigId);
    return;
    // Point active-radio.json at the chosen rig (same mechanism as the radio
    // selector); the supervisor reads it when it starts the mode.
    const QString linkPath = "/opt/liaisonos/conf/radios.d/active-radio.json";
    QFile::remove(linkPath);
    if (!rigId.isEmpty())
        QFile::link("/opt/liaisonos/conf/radios.d/" + rigId + ".json", linkPath);
}

bool MainWindow::tryStartPool(const QString &baseId, const QString &modem)
{
    // A start already sent for this mode and not yet up: a second tap is told
    // so. (It used to send a second start - which answered "already running"
    // although the first had started fine, or put a second copy on the other
    // radio.) A start can take much longer than its 4-second notice.
    {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        for (auto it = m_startInFlight.begin(); it != m_startInFlight.end(); )
            it = (nowMs - it.value() > 90000) ? m_startInFlight.erase(it) : it + 1;
        if (m_startInFlight.contains(baseId)) {
            showRecentToast((m_language == "fr")
                ? QStringLiteral("%1 est encore en d\u00e9marrage - patientez.").arg(baseId)
                : QStringLiteral("%1 is still starting - please wait.").arg(baseId), 4000);
            return true;
        }
    }
    const QJsonObject r = m_supervisor->poolResolveSync(baseId, 3000, modem);
    if (r.isEmpty()) {
        // No answer from the rig pool. Never start the old single-rig mode on
        // a guess (it uses the shared /dev/et-cat, which may be the wrong rig).
        QMessageBox::warning(this, tr("Rig pool not answering"),
            tr("The supervisor did not answer the rig request.\n\n"
               "Nothing was started. Try again in a few seconds."));
        return true;                       // handled (do not start legacy)
    }
    if (!r.value("poolable").toBool())     return false;  // not a pool mode → legacy

    // Rigs bound in Radio Config whose USB adapter is not connected right now.
    QStringList unplugged;
    for (const QJsonValue &v : r.value("unplugged").toArray()) {
        const QJsonObject o = v.toObject();
        unplugged << QString("%1  [%2]").arg(o.value("model").toString(),
                                             o.value("id").toString());
    }

    if (r.value("pool").toArray().isEmpty()) {
        if (unplugged.isEmpty()) {
            // No radio is bound, enabled and connected for this mode. The old
            // single-radio start is closed: say so, start nothing.
            QMessageBox::warning(this, tr("No radio available"),
                tr("No radio is available for this mode.\n\n"
                   "Open Radio Config, bind a radio, switch it on and connect "
                   "it, then start the mode again."));
            return true;                   // handled (never the old start)
        }
        // Rigs ARE bound but none is connected: refuse, never fall back.
        QMessageBox::warning(this, tr("Rig not connected"),
            tr("No bound rig is connected:\n%1\n\n"
               "Connect its USB cable, then start the mode again.")
                .arg(unplugged.join("\n")));
        return true;                       // handled (do not start legacy)
    }

    const QJsonArray freeRigs = r.value("free").toArray();
    if (freeRigs.isEmpty()) {              // none free: diagnose, don't fall back
        const QJsonArray cap = r.value("capable").toArray();
        QString msg;
        if (cap.isEmpty()) {
            QStringList bl;
            for (const QJsonValue &b : r.value("requires_bands").toArray())
                bl << b.toString();
            msg = bl.isEmpty()
                ? tr("No bound rig is available for this mode.")
                : tr("No bound rig can run this mode (needs %1).").arg(bl.join("/"));
            // The radio for this mode may simply be unplugged: say which.
            if (!unplugged.isEmpty())
                msg += tr("\n\nNot connected:\n%1\n\nConnect its USB cable, then start the mode again.")
                           .arg(unplugged.join("\n"));
        } else {
            QStringList busy;
            for (const QJsonValue &v : r.value("busy").toArray()) {
                const QJsonObject o = v.toObject();
                busy << QString("%1 — %2").arg(o.value("model").toString(),
                                               o.value("running_mode").toString());
            }
            msg = tr("All capable rigs are busy:\n%1\n\nClose one of its apps to free it.")
                      .arg(busy.join("\n"));
        }
        QMessageBox::warning(this, tr("No free rig"), msg);
        return true;                       // handled (do not start legacy)
    }

    QString rigId, rigModel;
    if (freeRigs.size() == 1) {
        const QJsonObject o = freeRigs.first().toObject();
        rigId = o.value("id").toString();
        rigModel = o.value("model").toString();
        if (!unplugged.isEmpty()) {
            // A bound rig is missing, so this "only free rig" may not be the
            // one the operator expects for this mode. Ask; default is No.
            const QMessageBox::StandardButton ans = QMessageBox::question(
                this, tr("A bound rig is not connected"),
                tr("Not connected:\n%1\n\nStart %2 on %3 instead?")
                    .arg(unplugged.join("\n"), baseId, rigModel),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (ans != QMessageBox::Yes) return true;   // declined → handled
        }
    } else {                               // 2+ free: operator always chooses
        QStringList items, ids, models;
        for (const QJsonValue &v : freeRigs) {
            const QJsonObject o = v.toObject();
            items  << QString("%1  [%2]").arg(o.value("model").toString(),
                                              o.value("id").toString());
            ids    << o.value("id").toString();
            models << o.value("model").toString();
        }
        bool ok = false;
        QString prompt = tr("Start %1 on which rig?").arg(baseId);
        if (!unplugged.isEmpty())
            prompt += tr("\n\nNot connected (not offered):\n%1").arg(unplugged.join("\n"));
        const QString pick = QInputDialog::getItem(
            this, tr("Choose rig"), prompt,
            items, 0, false, &ok);
        const int i = (ok ? items.indexOf(pick) : -1);
        if (i < 0) return true;            // cancelled → handled
        rigId = ids.at(i);
        rigModel = models.at(i);
    }

    m_supervisor->startPool(baseId, rigId, modem);
    m_startInFlight.insert(baseId, QDateTime::currentMSecsSinceEpoch());
    showRecentToast(tr("Starting on %1").arg(rigModel), 4000);
    // The start was sent: now it belongs in Recent (with its modem choice).
    m_userConfig->addToRecent(modem.isEmpty() ? baseId : baseId + ":" + modem);
    refreshRecentModes();
    return true;
}

bool MainWindow::resolveAndSelectRig(const QString &baseId)
{
    const QJsonObject r = m_supervisor->resolveRigSync(baseId, 2000);
    if (r.isEmpty())
        return true;                      // resolver unavailable → legacy: proceed

    const QJsonArray pool = r.value("pool").toArray();
    if (pool.isEmpty())
        return true;                      // no bound rigs → legacy active-radio flow

    const QJsonArray freeRigs = r.value("free").toArray();
    if (freeRigs.isEmpty()) {             // none_free
        const QJsonArray cap = r.value("capable").toArray();
        QString msg;
        if (cap.isEmpty()) {
            QStringList bl;
            for (const QJsonValue &b : r.value("requires_bands").toArray())
                bl << b.toString();
            msg = tr("No bound rig can run this mode (needs %1).").arg(bl.join("/"));
        } else {
            QStringList busy;
            for (const QJsonValue &v : r.value("busy").toArray()) {
                const QJsonObject o = v.toObject();
                busy << QString("%1 — %2").arg(o.value("model").toString(),
                                               o.value("running_mode").toString());
            }
            msg = tr("All capable rigs are busy:\n%1\n\nStop one first.")
                      .arg(busy.join("\n"));
        }
        QMessageBox::warning(this, tr("No free rig"), msg);
        return false;
    }

    // A mode outside the rig pool runs on the shared radio device: the
    // supervisor takes no rig for it. Asking "which rig?" and then showing the
    // chosen rig beside the mode name promised something that is not done -
    // so no question is asked and no rig is shown for such a mode.
    m_activeRigModel.clear();
    m_rigAutoSelected = false;
    return true;
}

void MainWindow::setActiveMode(const QString &modeId, const QString &modeName,
                               const QString &modem)
{
    // Modem tracking rule:
    //   - empty modeId            → clear modem (stop)
    //   - different base id       → adopt incoming modem (may be "")
    //   - same base id + non-empty modem → update (re-launch w/ diff modem)
    //   - same base id + empty modem    → KEEP previous modem (status poll
    //                                     from supervisor only returns base id)
    QString newModem = m_activeModem;
    if (modeId.isEmpty()) {
        newModem = QString();
    } else if (modeId != m_activeMode) {
        newModem = modem;
    } else if (!modem.isEmpty()) {
        newModem = modem;
    }

    if (m_activeMode == modeId
            && m_activeModeName == modeName
            && m_activeModem == newModem)
        return;

    if (!m_activeMode.isEmpty() && m_modeButtons.contains(m_activeMode))
        m_modeButtons[m_activeMode]->setProperty("active", false);

    m_activeMode     = modeId;
    m_activeModeName = modeName.isEmpty() ? modeId : modeName;
    m_activeModem    = newModem;
    if (modeId.isEmpty())
        m_activeRigModel.clear();        // mode stopped → drop the rig tag only
        // NOTE: do NOT clear active-radio.json here — today's shared rigctld
        // REQUIRES it to exist (clearing it breaks "No active radio defined").
        // "idle = free" belongs in the per-rig rigctld model (no active-radio).

    if (!modeId.isEmpty() && m_modeButtons.contains(modeId))
        m_modeButtons[modeId]->setProperty("active", true);

    for (QPushButton *btn : m_modeButtons) {
        btn->style()->unpolish(btn);
        btn->style()->polish(btn);
    }

    bool active = !modeId.isEmpty();
    if (m_activeModeLabel) {
        QString display;
        if (active) {
            if (m_stripMode) {
                // Strip mode: prefer dashboard-menu.json's label_touch; fall back
                // to first word of label (or m_activeModeName if mode isn't in the
                // menu at all). Group name is never prefixed.
                QString fallback = m_activeModeName.split(' ').first().toUpper();
                display = m_menu ? m_menu->stripLabelFor(modeId, fallback) : fallback;
            } else {
                display = "● " + m_activeModeName;
                if (!m_activeRigModel.isEmpty())
                    display += " - " + m_activeRigModel;   // MODE - RIG
            }
        }
        m_activeModeLabel->setText(display);
        m_activeModeLabel->setVisible(active);
    }
    if (m_stopBtn)
        m_stopBtn->setVisible(active);

    // Touch mode bar (parent widget stored as property on centralWidget)
    if (centralWidget()) {
        QWidget *modeBar = centralWidget()->property("touchModeBar").value<QWidget*>();
        if (modeBar) modeBar->setVisible(active);
    }

    // Refresh recent buttons so their "active" highlight tracks the current
    // mode. Recent buttons live in their own layouts (desktop / touch / strip)
    // and aren't part of m_modeButtons, so they don't get the polish() above —
    // a fresh rebuild is the simplest way to keep their visual state in sync.
    refreshRecentModes();
}

// ---------------------------------------------------------------------------
// Clock
// ---------------------------------------------------------------------------

void MainWindow::updateClock()
{
    if (!m_clockLabel) return;
    if (m_stripMode) {
        // Strip mode: HH:MM only, no UTC prefix — saves horizontal space
        m_clockLabel->setText(QDateTime::currentDateTimeUtc().toString("HH:mm"));
    } else {
        m_clockLabel->setText("UTC " + QDateTime::currentDateTimeUtc().toString("HH:mm:ss"));
    }
}

void MainWindow::startClockTimer()
{
    int msToNext = 1000 - QDateTime::currentDateTimeUtc().time().msec();
    QTimer::singleShot(msToNext, this, [this]() {
        updateClock();
        m_clockTimer->start(1000);
    });
}

// ---------------------------------------------------------------------------
// GPS notify — receives JSON from QtGpsSync over /tmp/et-gps-notify.sock
// ---------------------------------------------------------------------------

void MainWindow::onGpsNotify()
{
    while (m_gpsNotifySocket->hasPendingDatagrams()) {
        QByteArray data;
        data.resize(m_gpsNotifySocket->pendingDatagramSize());
        m_gpsNotifySocket->readDatagram(data.data(), data.size());

        QJsonDocument doc = QJsonDocument::fromJson(data);
        if (doc.isObject()) {
            QJsonObject obj = doc.object();
            if (obj.contains("grid")) {
                // Save grid/lat/lon to user.json via UserConfig
                QString grid = obj.value("grid").toString();
                double  lat  = obj.value("lat").toDouble();
                double  lon  = obj.value("lon").toDouble();
                m_gpsActive = true;
                m_gpsLastWordMs = QDateTime::currentMSecsSinceEpoch();
                m_userConfig->updateGpsPosition(grid, lat, lon);
                if (m_gridLabel) {
                    m_gridLabel->setText(grid);
                    m_gridLabel->setStyleSheet(themed("font-size: 12px; font-weight: bold; color: #b9ce34;"));
                }
                refreshInterfaces();   // flip GPS dot to green now, not at next poll tick
                return;
            }
        }

        // Plain text messages from GpsMonitor (continuous-mode lifecycle):
        //   gps:start    — gpsd just came up
        //   gps:running  — periodic pulse, fix is active
        //   gps:warn     — periodic pulse, fix LOST (signal dropped)
        //   gps:stop     — gpsd shutting down
        //   gps:closed   — socket / connection closed
        // The JSON-with-grid path above only fires on the one-shot Sync flow.
        QString msg = QString::fromUtf8(data).trimmed();
        if (msg == "gps:start" || msg == "gps:running") {
            m_gpsLastWordMs = QDateTime::currentMSecsSinceEpoch();
            if (!m_gpsActive) {
                m_gpsActive = true;
                refreshInterfaces();   // → GREEN
            }
        } else if (msg == "gps:warn") {
            // Signal lost while gpsd is still up — flip to yellow
            if (m_gpsActive) {
                m_gpsActive = false;
                refreshInterfaces();   // → YELLOW
            }
        } else if (msg == "gps:closed" || msg == "gps:stop") {
            m_gpsActive = false;
            if (m_gridLabel) {
                m_gridLabel->setStyleSheet(themed(m_userConfig->tracking()
                    ? "font-size: 12px; font-weight: bold; color: #b9ce34;"
                    : "font-size: 12px; color: #9e9e9e;"));
            }
            refreshInterfaces();   // → YELLOW (or RED if device also gone)
        }
    }
}

// ---------------------------------------------------------------------------
// Operator refresh — callsign, grid (green when tracking)
// ---------------------------------------------------------------------------

void MainWindow::refreshOperator()
{
    if (m_callsignLabel)
        m_callsignLabel->setText(m_userConfig->callsign());

    if (m_gridLabel) {
        QString gs = m_userConfig->gridSquare();
        m_gridLabel->setText(gs.isEmpty() ? "—" : gs);
        m_gridLabel->setStyleSheet(themed(m_userConfig->tracking()
            ? "font-size: 12px; font-weight: bold; color: #b9ce34;"
            : "font-size: 12px; color: #9e9e9e;"));
    }
}

// ---------------------------------------------------------------------------
// A drawn X (two lines), not a font character: a character comes from
// whatever font has it, blurred and off-centre. Sharp at any screen scale.
// ---------------------------------------------------------------------------
static QIcon crossIcon(int side, const QColor &color, qreal pen, qreal dpr)
{
    QPixmap pm(qRound(side * dpr), qRound(side * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter g(&pm);
    g.setRenderHint(QPainter::Antialiasing, true);
    g.setPen(QPen(color, pen, Qt::SolidLine, Qt::RoundCap));
    const qreal m = pen / 2.0 + 0.5;
    g.drawLine(QPointF(m, m), QPointF(side - m, side - m));
    g.drawLine(QPointF(side - m, m), QPointF(m, side - m));
    g.end();
    return QIcon(pm);
}

// ---------------------------------------------------------------------------
// Desktop view: the line under INTERFACES shows only while that card shows,
// the line under the running mode only while a mode (or its process list)
// shows. Idle with no interface to report = one line above RECENT, not three.
// ---------------------------------------------------------------------------
void MainWindow::syncSeparators()
{
    if (m_sepIface)
        m_sepIface->setVisible(m_ifaceSection && !m_ifaceSection->isHidden());
    if (m_sepActive)
        m_sepActive->setVisible((m_activeModeLabel && !m_activeModeLabel->isHidden())
                                || (m_processBox && !m_processBox->isHidden()));
}

// ---------------------------------------------------------------------------
// Clear the Recent list — the [x] beside RECENT. Asks first; "Cancel" is the
// default. Only the list of shortcuts is emptied: a running mode is not touched.
// ---------------------------------------------------------------------------
void MainWindow::clearRecentModes()
{
    const int n = m_userConfig->recentModes().size();
    if (n == 0) return;
    const bool fr = (m_language == "fr");
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(fr ? QStringLiteral("Vider les r\u00e9cents") : QStringLiteral("Clear Recent"));
    box.setText(fr ? QStringLiteral("Vider la liste des modes r\u00e9cents (%1) ?").arg(n)
                   : QStringLiteral("Clear the list of recent modes (%1)?").arg(n));
    box.setInformativeText(fr
        ? QStringLiteral("Seuls les raccourcis sont retir\u00e9s. Un mode en marche continue.")
        : QStringLiteral("Only the shortcuts are removed. A running mode keeps running."));
    QPushButton *yes = box.addButton(fr ? QStringLiteral("Vider") : QStringLiteral("Clear"),
                                     QMessageBox::AcceptRole);
    QPushButton *no  = box.addButton(fr ? QStringLiteral("Annuler") : QStringLiteral("Cancel"),
                                     QMessageBox::RejectRole);
    box.setDefaultButton(no);
    box.setEscapeButton(no);
    box.exec();
    if (box.clickedButton() != yes) return;
    m_userConfig->clearRecent();
    refreshRecentModes();
}

// ---------------------------------------------------------------------------
// Recent modes refresh — called after every mode launch and on configChanged
// ---------------------------------------------------------------------------

void MainWindow::refreshRecentModes()
{
    QStringList recents = m_userConfig->recentModes();

    // Nothing to clear: no [x].
    if (m_recentClear)      m_recentClear->setVisible(!recents.isEmpty());
    if (m_recentClearTouch) m_recentClearTouch->setVisible(!recents.isEmpty());

    // Desktop
    if (m_recentLayout) {
        QLayoutItem *item;
        while ((item = m_recentLayout->takeAt(0))) {
            if (item->widget()) item->widget()->deleteLater();
            delete item;
        }
        for (const QString &rid : recents) {
            QString baseId = rid;
            QString modem;
            int sep = rid.indexOf(':');
            if (sep >= 0) { baseId = rid.left(sep); modem = rid.mid(sep + 1); }
            // Label rule (strictly from menu JSON, never altered):
            //   - plain mode               → "<mode label>"          (e.g. "VarAC")
            //   - multi child              → "<wrapper> - <child>"   (e.g. "Winlink - Mercury")
            //   - param mode w/ modem      → "<mode label> - <modem label>"
            //   - multi child + (no modems here, multi children aren't param)
            QString rname = m_menu ? m_menu->menuLabelFor(baseId, baseId, false) : baseId;
            if (rname.isEmpty()) continue;
            QString parent = m_menu ? m_menu->multiParentLabelFor(baseId, false) : QString();
            if (!parent.isEmpty()) rname = parent + " - " + rname;
            if (!modem.isEmpty()) {
                QString modemLbl = m_menu
                        ? m_menu->modemLabelFor(baseId, modem, modem)
                        : modem;
                rname += " - " + modemLbl;
            }
            QPushButton *rbtn = new QPushButton(rname);
            // Highlight only the recent entry whose base+modem matches the
            // active mode. For non-param modes (modem == ""), base id alone.
            bool active = (m_activeMode == baseId)
                       && (modem.isEmpty() || modem == m_activeModem);
            rbtn->setProperty("active", active);
            connect(rbtn, &QPushButton::clicked, this, [this, rid]() {
                onModeButtonClicked(rid);
            });
            m_recentLayout->addWidget(rbtn);
        }
    }

    // Strip
    if (m_recentStripLayout) {
        QLayoutItem *item;
        while ((item = m_recentStripLayout->takeAt(0))) {
            if (item->widget()) item->widget()->deleteLater();
            delete item;
        }
        // Cap at 6 — matches the normal (desktop) Recent section count
        int shown = 0;
        for (const QString &rid : recents) {
            if (shown >= 6) break;
            QString baseId = rid;
            QString modem;
            int sep = rid.indexOf(':');
            if (sep >= 0) { baseId = rid.left(sep); modem = rid.mid(sep + 1); }

            // stripLabelFor handles the abbr-or-truncate logic; we just use its result.
            QString fallback = m_modeLoader->nameForId(baseId, m_language).toUpper();
            QString tag = m_menu ? m_menu->stripLabelFor(baseId, fallback) : fallback;
            if (tag.isEmpty()) continue;

            QString icon = m_menu ? m_menu->stripIconFor(baseId) : QString();

            // Use a QFrame with stacked QLabels — lets us size the icon big
            // and the text small on the same "button" (QPushButton text uses
            // a single font size for all lines, which doesn't suit icon+label).
            QFrame *card = new QFrame();
            card->setFixedSize(60, 60);
            card->setCursor(Qt::PointingHandCursor);
            // Match base AND modem (param modes); base only for non-param.
            const bool isActive = (m_activeMode == baseId)
                               && (modem.isEmpty() || modem == m_activeModem);
            card->setProperty("active", isActive);
            card->setStyleSheet(themed(
                "QFrame { background: #000000; border: 1px solid #2a2a2a; border-radius: 6px; }"
                "QFrame[active=\"true\"] { background: #2a3310; border: 1px solid #b9ce34; }"
            ));

            QVBoxLayout *cl = new QVBoxLayout(card);
            cl->setContentsMargins(2, 2, 2, 2);
            cl->setSpacing(0);

            if (!icon.isEmpty()) {
                QLabel *iconLbl = new QLabel(icon, card);
                iconLbl->setAlignment(Qt::AlignCenter);
                iconLbl->setStyleSheet("background: transparent; border: none; font-size: 22px;");
                cl->addWidget(iconLbl, 2);
            }

            // Bottom label — show short tag, plus modem suffix (truncated) for param modes
            QString text = tag;
            if (!modem.isEmpty()) {
                QString mt = modem.toUpper();
                mt.remove(' ').remove('-');
                text += " " + mt.left(4);
            }
            QLabel *txtLbl = new QLabel(text, card);
            txtLbl->setAlignment(Qt::AlignCenter);
            txtLbl->setStyleSheet(themed(QString(
                "background: transparent; border: none; font-size: 10px; font-weight: bold;"
                "color: %1;").arg(isActive ? "#b9ce34" : "#e0e0e0")));
            cl->addWidget(txtLbl, 1);

            // Click handling — install an event filter on the frame to trigger
            // the existing mode-launch path
            card->installEventFilter(this);
            card->setProperty("liaisonos_mode_id", rid);

            m_recentStripLayout->addWidget(card, 0, Qt::AlignHCenter);
            ++shown;
        }
    }

    // Touch
    if (m_recentTouchLayout) {
        QLayoutItem *item;
        while ((item = m_recentTouchLayout->takeAt(0))) {
            if (item->widget()) item->widget()->deleteLater();
            delete item;
        }
        const QString cardSS =
            "QPushButton { background: #1e3a1e; color: #e8e8e8; border: 1px solid #4e5e1c;"
            "  border-radius: 10px; font-size: 15px; font-weight: bold;"
            "  text-align: center; }"
            "QPushButton:pressed { background: #2d5a2d; }";
        for (const QString &rid : recents) {
            QString baseId = rid;
            QString modem;
            int sep = rid.indexOf(':');
            if (sep >= 0) { baseId = rid.left(sep); modem = rid.mid(sep + 1); }
            QString rname = m_menu ? m_menu->menuLabelFor(baseId, baseId, true) : baseId;
            if (rname.isEmpty()) continue;
            QString parent = m_menu ? m_menu->multiParentLabelFor(baseId, true) : QString();
            if (!parent.isEmpty()) rname = parent + " - " + rname;
            if (!modem.isEmpty()) {
                QString modemLbl = m_menu
                        ? m_menu->modemLabelFor(baseId, modem, modem)
                        : modem;
                rname += " - " + modemLbl;
            }
            QPushButton *rbtn = new QPushButton(rname);
            rbtn->setMinimumHeight(80);
            rbtn->setStyleSheet(themed(cardSS));
            bool active = (m_activeMode == baseId)
                       && (modem.isEmpty() || modem == m_activeModem);
            rbtn->setProperty("active", active);
            connect(rbtn, &QPushButton::clicked, this, [this, rid]() {
                onModeButtonClicked(rid);
            });
            m_recentTouchLayout->addWidget(rbtn, 1);
        }
    }
}

// ---------------------------------------------------------------------------
// Operator inline editor
// ---------------------------------------------------------------------------

void MainWindow::toggleOperatorEditor()
{
    if (!m_operatorEditor) return;

    bool opening = !m_operatorEditor->isVisible();
    if (opening) {
        // Populate fields from current config
        loadCallsignsIntoCombo();
        m_editGrid->setText(m_userConfig->gridSquare());

        QFile f(QDir::homePath() + "/.config/liaisonos/user.json");
        if (f.open(QIODevice::ReadOnly)) {
            QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
            f.close();
            m_editName->setText(obj.value("name").toString());
            // Precise coordinates (optional). Blank if not set.
            // The first-boot wizard, the logger and the repeater app call the
            // position latitude / longitude; this dashboard and the supervisor
            // call it lat / lon. Either pair is read; both are written.
            auto coord = [&obj](const char *a, const char *b) {
                const QJsonValue v = obj.contains(QLatin1String(a)) ? obj.value(QLatin1String(a)) : obj.value(QLatin1String(b));
                bool ok = false;
                const double d = v.isString() ? v.toString().trimmed().replace(',', '.').toDouble(&ok) : (ok = v.isDouble(), v.toDouble());
                return ok ? QString::number(d, 'f', 5) : QString();
            };
            m_editLat->setText(coord("lat", "latitude"));
            m_editLon->setText(coord("lon", "longitude"));
            m_editLat->setStyleSheet(QString()); m_editLon->setStyleSheet(QString());
            // Don't pre-fill password — security
        }
        int langIdx = m_editLang->findData(m_userConfig->language());
        if (langIdx >= 0) m_editLang->setCurrentIndex(langIdx);
    }
    m_operatorEditor->setVisible(opening);
}

void MainWindow::buildCallsignRow(QVBoxLayout *lay, bool touch)
{
    // Callsign as a LIST: pick the active one, add (+) or remove (-). The
    // selected entry is written to user.json "callsign" on save (what every
    // mode reads); the full list is stored as "callsigns".
    QLabel *l = new QLabel("Callsign", m_operatorEditor);
    l->setStyleSheet(touch ? "color:#9e9e9e; font-size:13px;"
                           : "color:#888; font-size:10px;");
    lay->addWidget(l);

    QWidget *row = new QWidget(m_operatorEditor);
    QHBoxLayout *rl = new QHBoxLayout(row);
    rl->setContentsMargins(0, 0, 0, 0);
    rl->setSpacing(6);

    m_callsignCombo = new QComboBox(row);
    if (touch) m_callsignCombo->setMinimumHeight(46);
    m_callsignCombo->setStyleSheet(
        "QComboBox { background:#2d2d2d; color:#e0e0e0; border:1px solid #444;"
        " border-radius:3px; padding:4px; }"
        "QComboBox QAbstractItemView { background:#2d2d2d; color:#e0e0e0;"
        " selection-background-color:#FFA500; selection-color:#000; }");
    rl->addWidget(m_callsignCombo, 1);

    QPushButton *addBtn = new QPushButton("+", row);
    QPushButton *delBtn = new QPushButton("-", row);
    // The GLOBAL QPushButton rule sets padding:9px 14px + text-align:left,
    // which squeezed the single glyph into a "dot". Override padding + align
    // and set font-size INLINE (a widget stylesheet beats the app stylesheet).
    const QString btnSS = QString(
        "QPushButton { background:#444; color:#ffffff; border:1px solid #666;"
        " border-radius:3px; padding:0px; margin:0px; text-align:center;"
        " font-size:%1px; font-weight:bold; }"
        "QPushButton:hover { background:#555; }").arg(touch ? 22 : 17);
    for (QPushButton *b : {addBtn, delBtn}) {
        b->setFixedSize(touch ? 40 : 26, touch ? 44 : 26);   // small square
        b->setStyleSheet(btnSS);
    }
    addBtn->setToolTip(tr("Add a callsign"));
    delBtn->setToolTip(tr("Remove the selected callsign"));
    rl->addWidget(addBtn);
    rl->addWidget(delBtn);
    lay->addWidget(row);

    connect(addBtn, &QPushButton::clicked, this, [this]() {
        bool ok = false;
        QString c = QInputDialog::getText(this, tr("Add callsign"),
                        tr("New callsign:"), QLineEdit::Normal, QString(), &ok)
                        .trimmed().toUpper();
        if (ok && !c.isEmpty() && m_callsignCombo->findText(c) < 0) {
            m_callsignCombo->addItem(c);
            m_callsignCombo->setCurrentText(c);   // newly added becomes active
        }
    });
    connect(delBtn, &QPushButton::clicked, this, [this]() {
        if (m_callsignCombo->count() > 1)
            m_callsignCombo->removeItem(m_callsignCombo->currentIndex());
    });
}

void MainWindow::loadCallsignsIntoCombo()
{
    if (!m_callsignCombo) return;
    m_callsignCombo->clear();
    const QString active = m_userConfig->callsign().trimmed().toUpper();
    QStringList list;
    QFile f(QDir::homePath() + "/.config/liaisonos/user.json");
    if (f.open(QIODevice::ReadOnly)) {
        const QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        for (const QJsonValue &v : obj.value("callsigns").toArray()) {
            const QString c = v.toString().trimmed().toUpper();
            if (!c.isEmpty() && !list.contains(c)) list << c;
        }
    }
    if (!active.isEmpty() && !list.contains(active)) list.prepend(active);
    m_callsignCombo->addItems(list);
    if (!active.isEmpty()) m_callsignCombo->setCurrentText(active);
}

void MainWindow::saveOperator()
{
    if (!m_operatorEditor) return;

    QString callsign = m_callsignCombo ? m_callsignCombo->currentText().trimmed().toUpper()
                                        : QString();
    QString grid     = m_editGrid->text().trimmed().toUpper();
    QString name     = m_editName->text().trimmed();
    QString password = m_editPassword->text().trimmed();
    QString lang     = m_editLang->currentData().toString();

    if (callsign.isEmpty()) {
        if (m_callsignCombo)
            m_callsignCombo->setStyleSheet("background:#3a1a1a; color:#f87171; border:1px solid #f87171; border-radius:3px; padding:4px;");
        return;
    }

    // Read, update, write user.json
    QString configPath = QDir::homePath() + "/.config/liaisonos/user.json";
    QFile f(configPath);
    QJsonObject obj;
    if (f.open(QIODevice::ReadOnly)) {
        obj = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
    }
    obj["callsign"] = callsign;   // the SELECTED callsign — what every mode reads
    // Persist the full list so the picker remembers all of them next time.
    if (m_callsignCombo) {
        QJsonArray calls;
        for (int i = 0; i < m_callsignCombo->count(); ++i) {
            const QString c = m_callsignCombo->itemText(i).trimmed().toUpper();
            if (!c.isEmpty() && !calls.contains(QJsonValue(c))) calls.append(c);
        }
        if (!calls.contains(QJsonValue(callsign))) calls.append(callsign);
        obj["callsigns"] = calls;
    }
    obj["grid"]     = grid;
    obj["name"]     = name;
    obj["language"] = lang;
    if (!password.isEmpty())
        obj["winlinkPasswd"] = password;

    // Precise coordinates (optional). Blank fields clear them so apps fall back
    // to the grid; valid numbers in range are stored for apps that want a
    // precise fixed-station position (e.g. QtChattervox beacons/map).
    // A comma is accepted as the decimal mark (45,5017).
    const QString latTxt = m_editLat->text().trimmed().replace(',', '.');
    const QString lonTxt = m_editLon->text().trimmed().replace(',', '.');
    bool latOk = false, lonOk = false;
    const double lat = latTxt.toDouble(&latOk);
    const double lon = lonTxt.toDouble(&lonOk);
    if (latTxt.isEmpty() && lonTxt.isEmpty()) {
        for (const char *k : {"lat", "lon", "latitude", "longitude"}) obj.remove(QLatin1String(k));
    } else if (latOk && lonOk && lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0) {
        obj["lat"] = lat;       obj["lon"] = lon;
        obj["latitude"] = lat;  obj["longitude"] = lon;    // the name the wizard, logger and repeater app read
    } else {
        // Only one of the two, not a number, or out of range: said on the
        // fields, the editor stays open, and NOTHING is saved.
        const QString bad = "background:#3a1a1a; color:#f87171; border:1px solid #f87171; border-radius:3px; padding:4px;";
        const bool latBad = latTxt.isEmpty() || !latOk || lat < -90.0 || lat > 90.0;
        const bool lonBad = lonTxt.isEmpty() || !lonOk || lon < -180.0 || lon > 180.0;
        m_editLat->setStyleSheet(latBad ? bad : QString());
        m_editLon->setStyleSheet(lonBad ? bad : QString());
        showRecentToast((m_language == "fr")
            ? QStringLiteral("Position non enregistr\u00e9e : latitude -90 \u00e0 90 et longitude -180 \u00e0 180, les deux ou aucune.")
            : QStringLiteral("Position not saved: latitude -90 to 90 and longitude -180 to 180, both or neither."), 8000);
        return;
    }

    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        f.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
        f.close();
    }

    m_editPassword->clear();
    m_operatorEditor->setVisible(false);
    // UserConfig watcher will pick up the change and emit configChanged
}

// ---------------------------------------------------------------------------
// Interface refresh
// ---------------------------------------------------------------------------

// Ask rigctld for the frequency, asynchronously, at most every 5 s. The
// result drives the CAT tile: digits > 0 back = the radio answered (green);
// an error, empty output or a 3 s hang = rigctld is up but DEAF (red "no
// answer") — wrong profile, swapped twin port or wrong baud, the states the
// old "symlink exists = green" check could never see.
void MainWindow::startCatProbe()
{
    // Retired: this polled the shared rig daemon on port 4532. Each radio has
    // its own daemon now; nothing calls this and it does nothing if called.
    return;
    if (m_catProbe) return;                                     // one in flight
    if (m_catProbeAge.isValid() && m_catProbeAge.elapsed() < 5000) return;
    m_catProbeAge.start();
    m_catProbe = new QProcess(this);
    QTimer::singleShot(3000, m_catProbe, [this] {               // a hung probe IS a deaf CAT
        if (m_catProbe) m_catProbe->kill();
    });
    connect(m_catProbe,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int code, QProcess::ExitStatus st) {
        const QString out = QString::fromUtf8(m_catProbe->readAllStandardOutput()).trimmed();
        m_catProbe->deleteLater();
        m_catProbe = nullptr;
        bool num = false;
        const double f = out.section('\n', 0, 0).toDouble(&num);
        const CatState now = (st == QProcess::NormalExit && code == 0 && num && f > 0)
                                 ? CatAnswered : CatDeaf;
        if (now != m_catState) {
            m_catState = now;
            refreshInterfaces();                                // repaint the tile
        }
    });
    m_catProbe->start("rigctl", {"-m", "2", "-r", "localhost:4532", "f"});
}

void MainWindow::refreshInterfaces()
{
    if (m_gpsLabel) {
        bool gpsOk = QFile::exists("/dev/et-gps");
        // Three-state GPS — based on fix activity, not the Track toggle:
        //   red    — no GPS source (/dev/et-gps missing)
        //   yellow — GPS source exists but no fix yet (waiting / stale)
        //   green  — GPS source exists AND receiving fixes (m_gpsActive)
        // A fix is "active" only while the GPS tool keeps saying so (it pulses
        // every 15 s). No word for 45 s - the tool was killed or crashed - and
        // the mark goes back to yellow instead of staying green for ever.
        if (m_gpsActive && m_gpsLastWordMs > 0
                && QDateTime::currentMSecsSinceEpoch() - m_gpsLastWordMs > 45000)
            m_gpsActive = false;
        QString color, mark;
        if (!gpsOk) {
            color = "#cc0000"; mark = "✗";
        } else if (m_gpsActive) {
            color = m_accent; mark = "✓";   // fix active
        } else {
            color = "#fcc419"; mark = "●";   // gps available, no fix yet
        }
        m_gpsLabel->setText("GPS: " + mark);
        m_gpsLabel->setStyleSheet("color: " + color + ";");
        // Track can always be switched OFF, GPS plugged in or not.
        if (m_trackBtn)
            m_trackBtn->setEnabled(gpsOk || m_trackBtn->isChecked());
    }

    // Radio config drives CAT logic (rigId == 1 means no rig control).
    // Load it even in Strip mode, where m_radioLabel doesn't exist, so we
    // can still compute CAT N/A vs ✓/✗ correctly for the CAT tile.
    const QString ACTIVE_RADIO;   // no single "active radio" any more (rig pool): nothing is read
    QString radioName = "Not configured";
    int rigId = -1;
    bool radioFileExists = false;
    bool radioHasCat = true;   // default: assume CAT unless JSON says otherwise
    bool radioIsKissTnc = false;   // KISS TNC profile (USB serial or Bluetooth)
    QString kissDev;               // device that signals the TNC link is up
    bool kissIsUsb = false;        // USB: red when unplugged; BT: binds on use
    QFile rf(ACTIVE_RADIO);
    if (rf.exists() && rf.open(QIODevice::ReadOnly)) {
        radioFileExists = true;
        QJsonDocument doc = QJsonDocument::fromJson(rf.readAll());
        rf.close();
        if (doc.isObject()) {
            radioName = doc.object().value("model").toString(radioName);
            rigId = doc.object().value("rigctrl").toObject().value("id").toInt(-1);
            if (rigId < 0)   // some profiles store the id as a string ("3081")
                rigId = doc.object().value("rigctrl").toObject().value("id").toString().toInt();
            radioHasCat = doc.object().value("cat").toBool(true);
            m_catPttOnly = doc.object().value("rigctrl").toObject()
                               .value("pttOnly").toBool(false);
            if (doc.object().contains("kiss_usb")) {
                radioIsKissTnc = true; kissDev = "/dev/et-kiss"; kissIsUsb = true;
            } else if (doc.object().contains("bluetooth")) {
                radioIsKissTnc = true; kissDev = "/dev/rfcomm0";
            }
        }
    }
    if (m_radioLabel) {
        if (m_stripMode) {
            // Strip mode: drop the parenthetical (e.g. "FT-897D (Digirig)" → "FT-897D")
            // so the model fits in the 80px column.
            QString shortName = radioName;
            int paren = shortName.indexOf('(');
            if (paren > 0) shortName = shortName.left(paren).trimmed();
            m_radioLabel->setText(shortName);
        } else {
            m_radioLabel->setText("Radio: " + radioName);
        }
    }

    // TNC / VARA / Mercury IP:PORT label — shown only for relevant active modes
    if (m_tncLabel) {
        // These are rig-pool modes: they never set m_activeMode. What runs is
        // read from the pool status (m_poolModes).
        auto runs = [this](const char *m) { return m_activeMode == QLatin1String(m) || m_poolModes.contains(QLatin1String(m)); };
        bool isTnc     = runs("direwolf-tnc");
        bool isVaraFm  = runs("vara-fm");
        bool isVara    = runs("vara-hf") || isVaraFm;
        bool isMercury = runs("mercury") || runs("winlink-mercury");
        if (isTnc || isVara || isMercury) {
            QString ip = "?";
            QProcess p;
            p.start("hostname", {"-I"});
            p.waitForFinished(2000);
            QString out = QString::fromUtf8(p.readAllStandardOutput()).trimmed();
            if (!out.isEmpty())
                ip = out.split(' ').first();

            if (isTnc) {
                // The TNC takes the first free packet port pair: 8001, or the
                // next one when another radio holds it.
                QString port = "8001";
                bool up = false;
                for (const char *cand : {"8001", "8201", "8211", "8221", "8231", "8241"}) {
                    QProcess chk;
                    chk.start("ss", {"-H", "-tln", QString("sport = :%1").arg(cand)});
                    chk.waitForFinished(2000);
                    if (!chk.readAllStandardOutput().trimmed().isEmpty()) { port = cand; up = true; if (QLatin1String(cand) != QLatin1String("8001")) break; }
                }
                m_tncLabel->setText(QString("TNC: %1 %2:%3").arg(up ? "✓" : "✗").arg(ip).arg(port));
                m_tncLabel->setStyleSheet(themed(up ? "color: #b9ce34;" : "color: #cc0000;"));
            } else if (isMercury) {
                m_tncLabel->setText(QString("Mercury: %1:8300").arg(ip));
                m_tncLabel->setStyleSheet(themed("color: #b9ce34;"));
            } else {
                m_tncLabel->setText(QString("VARA: %1:%2").arg(ip, isVaraFm && !runs("vara-hf") ? "8400" : "8300"));
                m_tncLabel->setStyleSheet(themed("color: #b9ce34;"));
            }
            m_tncLabel->setVisible(true);
        } else {
            m_tncLabel->setVisible(false);
        }
    }

    // Hide the whole INTERFACES section when it has nothing to show — its only
    // content now is the TNC/VARA/Mercury IP line.
    if (m_ifaceSection)
        m_ifaceSection->setVisible(m_tncLabel && m_tncLabel->isVisible());
}

// ---------------------------------------------------------------------------
// Toggle items (TOOLS → AUTOMATION). File-backed state — touch the file to
// turn the toggle OFF (when off_when_file_exists=true), remove the file to
// turn it ON. Watched via QFileSystemWatcher so the daemon's auto-pause
// reflects in the UI within a frame.
// ---------------------------------------------------------------------------

QString MainWindow::expandHome(const QString &path)
{
    if (path.startsWith("~/"))
        return QDir::homePath() + path.mid(1);
    if (path == "~")
        return QDir::homePath();
    return path;
}

bool MainWindow::isFileToggleOn(const QString &path, bool offWhenExists)
{
    const bool exists = QFileInfo::exists(path);
    return offWhenExists ? !exists : exists;
}

QPushButton *MainWindow::makeToggleBtn(const MenuLoader::Item &it,
                                       QWidget *parent, bool touchMode)
{
    const QString label = MenuLoader::labelFor(it.label, it.labelTouch, touchMode);
    const QString resolvedPath = expandHome(it.stateFile);

    m_toggleStateFiles[it.id] = resolvedPath;
    m_toggleOffWhenExists[it.id] = it.offWhenFileExists;

    QPushButton *btn = new QPushButton(label, parent);
    btn->setProperty("toggleId", it.id);
    btn->setCheckable(false);   // visual-only; we manage state via file
    btn->setCursor(Qt::PointingHandCursor);
    connect(btn, &QPushButton::clicked, this, [this, id = it.id]() {
        onToggleClicked(id);
    });

    // Track this button so style updates can find it on watcher events.
    m_toggleButtons[it.id].append(btn);

    // Watch the directory the state file lives in — file may not exist yet
    // (toggle ON = absent), and QFileSystemWatcher won't observe a missing
    // path directly. Watching the parent dir catches create/delete cleanly.
    if (!m_toggleWatcher) {
        m_toggleWatcher = new QFileSystemWatcher(this);
        connect(m_toggleWatcher, &QFileSystemWatcher::directoryChanged,
                this, &MainWindow::onToggleStateChanged);
        connect(m_toggleWatcher, &QFileSystemWatcher::fileChanged,
                this, &MainWindow::onToggleStateChanged);
    }
    const QString parentDir = QFileInfo(resolvedPath).absolutePath();
    QDir().mkpath(parentDir);
    if (!m_toggleWatcher->directories().contains(parentDir))
        m_toggleWatcher->addPath(parentDir);
    if (QFileInfo::exists(resolvedPath)
        && !m_toggleWatcher->files().contains(resolvedPath))
        m_toggleWatcher->addPath(resolvedPath);

    updateToggleVisual(it.id);
    return btn;
}

void MainWindow::updateToggleVisual(const QString &id)
{
    const QString path = m_toggleStateFiles.value(id);
    const bool offWhenExists = m_toggleOffWhenExists.value(id, true);
    const bool on = isFileToggleOn(path, offWhenExists);

    // Orange (#b9ce34) when ON, muted gray when OFF — matches LiaisonOS
    // accent palette. Rebuild the stylesheet on each call so subsequent
    // state changes pick up immediately.
    static const char *onSS =
        "QPushButton { background: #b9ce34; color: #000000; "
        "  border: 1px solid #b9ce34; border-radius: 4px; font-weight: bold; "
        "  padding: 8px; }"
        "QPushButton:hover { background: #cfe07a; }";
    static const char *offSS =
        "QPushButton { background: #2a2a2a; color: #888; "
        "  border: 1px solid #444; border-radius: 4px; padding: 8px; }"
        "QPushButton:hover { background: #333; color: #aaa; }";

    const QList<QPushButton*> &btns = m_toggleButtons.value(id);
    for (QPushButton *b : btns) {
        if (!b) continue;
        b->setStyleSheet(themed(QString(on ? onSS : offSS)));
        // Append " ON" / " OFF" to the label so state is unambiguous in
        // both rendering modes (Desktop sidebar AND Touch card).
        QString base = b->text();
        // Strip prior suffix if present
        const QStringList suffixes = {" ON", " OFF"};
        for (const QString &s : suffixes) {
            if (base.endsWith(s)) { base.chop(s.size()); break; }
        }
        b->setText(base + (on ? " ON" : " OFF"));
        b->setToolTip(on
            ? "Automation ON — daemon is firing scheduled missions."
            : QString("Automation OFF — paused.\nFlag: %1").arg(path));
    }
}

void MainWindow::onToggleClicked(const QString &id)
{
    const QString path = m_toggleStateFiles.value(id);
    if (path.isEmpty()) return;
    const bool offWhenExists = m_toggleOffWhenExists.value(id, true);
    const bool on = isFileToggleOn(path, offWhenExists);
    // Flip: if currently ON and offWhenExists → create file (turn OFF).
    // If currently OFF and offWhenExists → remove file (turn ON).
    const bool needCreate = offWhenExists ? on : !on;
    if (needCreate) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        if (f.open(QFile::WriteOnly | QFile::Truncate)) {
            f.write(QString("paused-by-operator %1\n")
                        .arg(QDateTime::currentDateTime().toString(Qt::ISODate))
                        .toUtf8());
            f.close();
        }
        if (m_toggleWatcher && !m_toggleWatcher->files().contains(path))
            m_toggleWatcher->addPath(path);
    } else {
        QFile::remove(path);
    }
    // Visual updates via watcher signal; force one update in case the
    // watcher event lands after the next user click.
    updateToggleVisual(id);
}

void MainWindow::onToggleStateChanged(const QString &changedPath)
{
    Q_UNUSED(changedPath)
    // We don't know exactly which toggle was affected (dir watch covers
    // all toggles sharing that dir). Refresh every registered toggle.
    for (auto it = m_toggleButtons.constBegin();
         it != m_toggleButtons.constEnd(); ++it) {
        updateToggleVisual(it.key());
    }
}
