#include "mainwindow.h"

#include "portowner.h"
#include "wfweb_version.h"

#include <QApplication>
#include <QAudioDeviceInfo>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QComboBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGridLayout>
#include <QGroupBox>
#include <QButtonGroup>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTimer>
#include <QListWidget>
#include <QProcess>
#include <QTabWidget>
#include <QTableWidget>
#include <QTreeWidget>
#include <QHeaderView>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QSerialPortInfo>
#include <QSettings>
#include <QSpinBox>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTcpSocket>
#include <QThread>
#include <QTime>
#include <QUrl>
#include <QVBoxLayout>

#include "webauth.h"

#include <cstring>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

const char kCertHintKey[] = "certHintShown";
const char kAutostartValue[] = "wfweb-launcher";
#ifdef Q_OS_WIN
const char kRunKey[] = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const char kServerExe[] = "wfweb.exe";
#else
const char kServerExe[] = "wfweb";
#endif

const char kColorMuted[] = "#808080";
const char kColorWarning[] = "#b26a00";
const char kColorError[] = "#c62828";
const char kColorLauncher[] = "#1565c0";
const char kColorOk[] = "#2e7d32";

QString escaped(const QString &text)
{
    return text.toHtmlEscaped();
}

QString now()
{
    return QTime::currentTime().toString("hh:mm:ss");
}

} // namespace

void RefreshingComboBox::showPopup()
{
    emit aboutToShowPopup();
    QComboBox::showPopup();
}

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("FlexWeb ") + FLEXWEB_VERSION);
    setWindowIcon(QIcon(":/wfweb.png"));

    m_exePath = QDir(QCoreApplication::applicationDirPath()).filePath(kServerExe);
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    m_logPath = QDir(dataDir).filePath("wfweb-server.log");

    buildUi();
    buildTray();
    loadConfig();
    applyConfigToForm();
    updateButtons();

    connect(&m_server, &ServerProcess::stateChanged, this, &MainWindow::onServerState);
    connect(&m_server, &ServerProcess::finished, this, &MainWindow::onServerFinished);
    connect(&m_server, &ServerProcess::failedToStart, this, &MainWindow::onServerFailedToStart);
    connect(&m_tail, &LogTail::line, this, &MainWindow::onLogLine);
    connect(&m_poller, &StatusPoller::listening, this, &MainWindow::onListening);
    connect(&m_poller, &StatusPoller::status, this, &MainWindow::onStatus);
    connect(&m_poller, &StatusPoller::timedOut, this, &MainWindow::onProbeTimeout);

    setWebStatus("stopped", true);
    setRigStatus(QString(), true);
    appendLauncherLine(QStringLiteral("Server binary: %1").arg(QDir::toNativeSeparators(m_exePath)));
    if (!QFileInfo::exists(m_exePath))
        appendLine(now(), QStringLiteral("%1 was not found next to the launcher.").arg(kServerExe), LogLine::Warning);
}

MainWindow::~MainWindow()
{
    if (m_rigGroup->isEnabled())
        applyFormToConfig();
    saveConfig();
}

// --- UI --------------------------------------------------------------------

void MainWindow::buildUi()
{
    auto *central = new QWidget(this);
    auto *root = new QVBoxLayout(central);

    root->setSpacing(6);

    // Radios: one list. Each radio's own settings are in its Add / Edit
    // window; what is here is the station's. Kept short: on a 200 % display
    // a 1080p screen is only 540 logical pixels tall.
    m_rigGroup = new QWidget(central);
    auto *rig = new QVBoxLayout(m_rigGroup);
    rig->setContentsMargins(8, 6, 8, 6);
    rig->setSpacing(6);

    auto *listRow = new QHBoxLayout;
    m_radioTree = new QTreeWidget(m_rigGroup);
    m_radioTree->setHeaderLabels({"Name", "Where", "Address / radio", "Devices", "Who can use it", "Status"});
    m_radioTree->setRootIsDecorated(false);
    m_radioTree->setItemsExpandable(false);
    m_radioTree->setIndentation(10);
    m_radioTree->setUniformRowHeights(true);
    m_radioTree->setMinimumHeight(96);
    m_radioAddButton = new QPushButton("Add…", m_rigGroup);
    m_radioEditButton = new QPushButton("Edit…", m_rigGroup);
    m_radioRemoveButton = new QPushButton("Remove", m_rigGroup);
    m_radioUpButton = new QPushButton("Up", m_rigGroup);
    m_radioDownButton = new QPushButton("Down", m_rigGroup);
    auto *radioButtons = new QVBoxLayout;
    radioButtons->setSpacing(3);
    for (QPushButton *b : {m_radioAddButton, m_radioEditButton, m_radioRemoveButton, m_radioUpButton, m_radioDownButton})
        radioButtons->addWidget(b);
    radioButtons->addStretch(1);
    listRow->addWidget(m_radioTree, 1);
    listRow->addLayout(radioButtons);
    rig->addLayout(listRow, 1);
    m_radioNote = new QLabel(m_rigGroup);
    m_radioNote->setWordWrap(true);
    rig->addWidget(m_radioNote);

    // Station devices: one amplifier, one tuner; ticked per radio in its Edit window.
    auto *devices = new QGroupBox("Station devices", m_rigGroup);
    auto *dev = new QGridLayout(devices);
    dev->setContentsMargins(8, 4, 8, 6);
    dev->setVerticalSpacing(4);
    dev->setColumnStretch(1, 2);
    dev->setColumnStretch(3, 3);
    m_ampEdit = new QLineEdit(devices);
    m_ampEdit->setPlaceholderText("RF-KIT RF2K-S address (none)");
    m_ampUsedLabel = new QLabel(devices);
    m_tunerEdit = new QLineEdit(devices);
    m_tunerEdit->setPlaceholderText("MFJ-998: COM12, or radio = the Flex's USB port (none)");
    m_tunerTuneCheck = new QCheckBox("TUNE button", devices);
    m_tunerTuneCheck->setToolTip("Lets the page start a tune on the carrier being sent.");
    m_tunerControlCheck = new QCheckBox("Controls", devices);
    m_tunerControlCheck->setToolTip("Set L / C, antenna, amp relay, tuning mode and store memory from the page. "
                                    "Refused while transmitting or with RF on the line.");
    m_tunerUsedLabel = new QLabel(devices);
    auto *tunerChecks = new QHBoxLayout;
    tunerChecks->addWidget(m_tunerTuneCheck);
    tunerChecks->addWidget(m_tunerControlCheck);
    dev->addWidget(new QLabel("Amplifier", devices), 0, 0);
    dev->addWidget(m_ampEdit, 0, 1);
    dev->addWidget(m_ampUsedLabel, 0, 3);
    dev->addWidget(new QLabel("Tuner", devices), 1, 0);
    dev->addWidget(m_tunerEdit, 1, 1);
    dev->addLayout(tunerChecks, 1, 2);
    dev->addWidget(m_tunerUsedLabel, 1, 3);
    rig->addWidget(devices);

    // SmartLink account, the page's start screen, the connection.
    auto *opts = new QGridLayout;
    opts->setVerticalSpacing(4);
    opts->setColumnStretch(1, 1);
    opts->setColumnStretch(3, 1);
    m_smartSignInButton = new QPushButton("Sign in…", m_rigGroup);
    m_smartSignOutButton = new QPushButton("Sign out", m_rigGroup);
    m_smartStatusLabel = new QLabel(m_rigGroup);
    auto *smartRowLay = new QHBoxLayout;
    smartRowLay->addWidget(m_smartStatusLabel, 1);
    smartRowLay->addWidget(m_smartSignInButton);
    smartRowLay->addWidget(m_smartSignOutButton);
    opts->addWidget(new QLabel("SmartLink account", m_rigGroup), 0, 0);
    opts->addLayout(smartRowLay, 0, 1, 1, 3);
    m_listStyleCombo = new QComboBox(m_rigGroup);
    m_listStyleCombo->addItem("Side by side", QString());
    m_listStyleCombo->addItem("One per line, Flex and Icom grouped", "stacked");
    m_listStyleCombo->setToolTip("How the page's start screen lists the radios when there are several.");
    m_onDemandSpin = new QSpinBox(m_rigGroup);
    m_onDemandSpin->setRange(0, 3600);
    m_onDemandSpin->setSuffix(" s after the last browser closes");
    m_onDemandSpin->setSpecialValueText("never (stay connected)");
    m_onDemandSpin->setToolTip("Connect to the radio only while a browser has the page open, and let it go this long "
                               "after the last one closes, so other programs can use it. With several radios the "
                               "server always lets go (30 s unless set here).");
    opts->addWidget(new QLabel("Radios on the start screen", m_rigGroup), 1, 0);
    opts->addWidget(m_listStyleCombo, 1, 1);
    opts->addWidget(new QLabel("Let go of the radio", m_rigGroup), 1, 2);
    opts->addWidget(m_onDemandSpin, 1, 3);
    m_flexAudioCombo = new QComboBox(m_rigGroup);
    m_flexAudioCombo->addItem("Auto", "auto");
    m_flexAudioCombo->addItem("Opus (~50 kbit/s)", "opus");
    m_flexAudioCombo->addItem("Uncompressed (~1.5 Mbit/s)", "none");
    m_flexAudioCombo->setToolTip("Receive audio from a FlexRadio. Auto: uncompressed on the network, Opus over SmartLink.");
    m_noAutoConnectCheck = new QCheckBox("Don't connect at start (one Icom on the network)", m_rigGroup);
    m_noAutoConnectCheck->setToolTip("The page's Reconnect button connects it.");
    opts->addWidget(new QLabel("Flex receive audio", m_rigGroup), 2, 0);
    opts->addWidget(m_flexAudioCombo, 2, 1);
    opts->addWidget(m_noAutoConnectCheck, 2, 2, 1, 2);
    rig->addLayout(opts);

    // Server
    m_serverGroup = new QGroupBox("Server", central);
    auto *srv = new QGridLayout(m_serverGroup);
    srv->setContentsMargins(8, 4, 8, 6);
    srv->setVerticalSpacing(4);
    srv->setColumnStretch(1, 1);
    srv->setColumnStretch(3, 1);

    m_portSpin = new QSpinBox(m_serverGroup);
    m_portSpin->setRange(1, 65535);
    m_portSpin->setValue(LaunchConfig::defaultWebPort);
    m_portSpin->setToolTip("The browser connects here (HTTPS). The REST API for scripts is on the next port up.");
    m_settingsEdit = new QLineEdit(m_serverGroup);
    m_settingsEdit->setPlaceholderText("default location");
    m_settingsEdit->setToolTip("Optional: FlexWeb's own settings file (-s). Leave empty to keep using its default location.");
    m_browseButton = new QPushButton("Browse…", m_serverGroup);
    m_extraEdit = new QLineEdit(m_serverGroup);
    m_extraEdit->setPlaceholderText("anything else from wfweb --help (FlexWeb's server), e.g. --rigctld-port 4532");
    m_startOnOpenCheck = new QCheckBox("Start the server when the launcher opens", m_serverGroup);
    m_openBrowserCheck = new QCheckBox("Open the browser once it is up", m_serverGroup);
    m_autostartCheck = new QCheckBox("Start the launcher with Windows, in the tray", m_serverGroup);

    int row = 0;
    srv->addWidget(new QLabel("Web port", m_serverGroup), row, 0);
    srv->addWidget(m_portSpin, row, 1, Qt::AlignLeft);
    ++row;
    srv->addWidget(new QLabel("Settings file", m_serverGroup), row, 0);
    srv->addWidget(m_settingsEdit, row, 1, 1, 3);
    srv->addWidget(m_browseButton, row, 4);
    ++row;
    srv->addWidget(new QLabel("Extra arguments", m_serverGroup), row, 0);
    srv->addWidget(m_extraEdit, row, 1, 1, 4);
    ++row;
    auto *checks = new QHBoxLayout;
    checks->addWidget(m_startOnOpenCheck);
    checks->addWidget(m_openBrowserCheck);
    checks->addWidget(m_autostartCheck);
    checks->addStretch(1);
    srv->addLayout(checks, row, 0, 1, 5);
    ++row;
    m_restLanCheck = new QCheckBox(QStringLiteral("Open the REST API for scripts to this network (next port up; needs a web user's name and password when users exist)"), m_serverGroup);
    m_restLanCheck->setToolTip("Off: the REST port answers on this computer only (127.0.0.1). Never forward it on the router.");
    srv->addWidget(m_restLanCheck, row, 0, 1, 5);
    ++row;
    m_guestViewCheck = new QCheckBox(QStringLiteral("Offer \"View only (no password)\" on the sign-in page"), m_serverGroup);
    m_guestViewCheck->setToolTip("Guests see the scope and meters and hear the audio, but cannot change or key the radio, use the amplifier or talk on the intercom (--guest-view).");
    srv->addWidget(m_guestViewCheck, row, 0, 1, 5);
    ++row;
    m_guestTuneCheck = new QCheckBox(QStringLiteral("Guests may also tune (receive only) while no signed-in user is on"), m_serverGroup);
    m_guestTuneCheck->setToolTip("Guests can change frequency, mode, filters, band and receive settings but never transmit. "
                                 "When the last guest leaves, or a signed-in user connects, the radio is put back as it was (--guest-tune).");
    srv->addWidget(m_guestTuneCheck, row, 0, 1, 5);
    connect(m_guestViewCheck, &QCheckBox::toggled, m_guestTuneCheck, &QCheckBox::setEnabled);
    ++row;
    m_allowRequestsCheck = new QCheckBox(QStringLiteral("Offer \"Request access\" on the sign-in page"), m_serverGroup);
    m_allowRequestsCheck->setToolTip("Hams can ask for an account with their callsign; you approve each one under Web users "
                                     "or FUNC > USERS. Approved users start as listeners (--allow-requests).");
    srv->addWidget(m_allowRequestsCheck, row, 0, 1, 2);
    m_ntfyTopicEdit = new QLineEdit(m_serverGroup);
    m_ntfyTopicEdit->setPlaceholderText("ntfy topic (optional)");
    m_ntfyTopicEdit->setToolTip("New requests are pushed to https://ntfy.sh/<topic>: subscribe to the same topic in the ntfy "
                                "phone app. Pick a long, private name: anyone who knows it can read it (--ntfy-topic).");
    srv->addWidget(m_ntfyTopicEdit, row, 2, 1, 3);
#ifndef Q_OS_WIN
    m_autostartCheck->hide();
#endif
    m_serverGroup->setTitle(QString());
    m_serverGroup->setFlat(true);

    // Web users: with one user, the page asks to sign in.
    auto *usersPage = new QWidget(central);
    auto *users = new QGridLayout(usersPage);
    users->setContentsMargins(8, 6, 8, 6);
    m_loginLabel = new QLabel(usersPage);
    m_loginLabel->setWordWrap(true);
    m_userList = new QListWidget(usersPage);
    m_userAddButton = new QPushButton("Add…", usersPage);
    m_userPasswdButton = new QPushButton("Change password…", usersPage);
    m_userRemoveButton = new QPushButton("Remove", usersPage);
    m_userRoleButton = new QPushButton("Role…", usersPage);
    m_userRoleButton->setToolTip("Admin: everything, manages users. Operator: full access. "
                                 "Listener: receive only, tunes while no operator is on. Suspended: cannot sign in.");
    auto *userButtons = new QVBoxLayout;
    userButtons->addWidget(m_userAddButton);
    userButtons->addWidget(m_userPasswdButton);
    userButtons->addWidget(m_userRoleButton);
    userButtons->addWidget(m_userRemoveButton);
    userButtons->addStretch(1);
    // Who may use which radio: a tick per user and radio (admins: always all).
    m_accessLabel = new QLabel("Radios each user may use:", usersPage);
    m_accessTable = new QTableWidget(usersPage);
    m_accessTable->setSelectionMode(QAbstractItemView::NoSelection);
    m_accessTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_accessTable->verticalHeader()->setDefaultSectionSize(22);
    m_accessTable->setToolTip("Untick a radio for a user and the page neither shows it to them nor lets them use it. "
                              "Admins can always use every radio. Applies the next time the server starts.");
    auto *accessBox = new QVBoxLayout;
    accessBox->addWidget(m_accessLabel);
    accessBox->addWidget(m_accessTable, 1);
    users->setColumnStretch(0, 2);
    users->setColumnStretch(2, 3);
    users->addWidget(m_loginLabel, 0, 0, 1, 3);
    users->addWidget(m_userList, 1, 0);
    users->addLayout(userButtons, 1, 1);
    users->addLayout(accessBox, 1, 2, 3, 1);
    // Access requests from the sign-in page (punch list 41).
    m_requestLabel = new QLabel(usersPage);
    m_requestLabel->setWordWrap(true);
    m_requestList = new QListWidget(usersPage);
    m_requestList->setWordWrap(true);
    m_reqListenerButton = new QPushButton("Approve as listener", usersPage);
    m_reqOperatorButton = new QPushButton("Approve as operator", usersPage);
    m_reqRejectButton = new QPushButton("Reject", usersPage);
    auto *reqButtons = new QVBoxLayout;
    reqButtons->addWidget(m_reqListenerButton);
    reqButtons->addWidget(m_reqOperatorButton);
    reqButtons->addWidget(m_reqRejectButton);
    reqButtons->addStretch(1);
    users->addWidget(m_requestLabel, 2, 0, 1, 2);
    users->addWidget(m_requestList, 3, 0, 1, 1);
    users->addLayout(reqButtons, 3, 1);
    {
        auto *t = new QTimer(this);
        t->setInterval(10000);
        connect(t, &QTimer::timeout, this, &MainWindow::refreshRequests);
        t->start();
    }

    m_tabs = new QTabWidget(central);
    m_tabs->addTab(m_rigGroup, "Radios");
    m_tabs->addTab(m_serverGroup, "Server");
    m_tabs->addTab(usersPage, "Web users");
    root->addWidget(m_tabs);

    // Controls
    auto *buttons = new QHBoxLayout;
    m_startStopButton = new QPushButton("Start", central);
    m_startStopButton->setMinimumWidth(110);
    m_startStopButton->setDefault(true);
    m_openBrowserButton = new QPushButton("Open browser", central);
    m_copyUrlButton = new QPushButton("Copy URL", central);
    buttons->addWidget(m_startStopButton);
    buttons->addWidget(m_openBrowserButton);
    buttons->addWidget(m_copyUrlButton);
    buttons->addStretch(1);
    root->addLayout(buttons);

    auto *status = new QHBoxLayout;
    m_webStatusLabel = new QLabel(central);
    m_rigStatusLabel = new QLabel(central);
    m_webStatusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status->addWidget(m_webStatusLabel, 3);
    status->addWidget(m_rigStatusLabel, 2);
    root->addLayout(status);

    // Log
    m_logView = new QPlainTextEdit(central);
    m_logView->setReadOnly(true);
    m_logView->setMaximumBlockCount(2000);
    m_logView->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_logView->setMinimumHeight(80);
    root->addWidget(m_logView, 1);

    auto *bottom = new QHBoxLayout;
    auto *logLabel = new QLabel(QStringLiteral("Log: %1").arg(QDir::toNativeSeparators(m_logPath)), central);
    logLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_logFolderButton = new QPushButton("Open log folder", central);
    bottom->addWidget(logLabel, 1);
    bottom->addWidget(m_logFolderButton);
    root->addLayout(bottom);

    setCentralWidget(central);
    // Fit the screen: at 150 % scaling a 1080p display is 1280x720 logical,
    // at 200 % only 960x540.
    QRect available(0, 0, 1280, 800);
    if (const QScreen *screen = QGuiApplication::primaryScreen())
        available = screen->availableGeometry();
    QSize target(qMin(760, available.width() - 40), qMin(580, available.height() - 60));
    target = target.expandedTo(minimumSizeHint());
    resize(target);
    // Centred, not where Windows cascades it: on a scaled display the
    // cascade offset alone can push the right edge off the screen.
    move(available.center() - QRect(QPoint(), target).center());

    connect(m_radioAddButton, &QPushButton::clicked, this, [this]() { addRadio(); });
    connect(m_radioEditButton, &QPushButton::clicked, this, [this]() { editSelectedRadio(); });
    connect(m_radioRemoveButton, &QPushButton::clicked, this, [this]() { removeRadio(); });
    connect(m_radioUpButton, &QPushButton::clicked, this, [this]() { moveRadio(-1); });
    connect(m_radioDownButton, &QPushButton::clicked, this, [this]() { moveRadio(1); });
    connect(m_radioTree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *, int) { editSelectedRadio(); });
    connect(m_radioTree, &QTreeWidget::currentItemChanged, this, [this]() { updateRadioButtons(); });
    for (QLineEdit *e : {m_ampEdit, m_tunerEdit})
        connect(e, &QLineEdit::textChanged, this, [this]() { updateDeviceLabels(); });
    connect(m_accessTable, &QTableWidget::itemChanged, this, &MainWindow::accessChanged);
    connect(m_guestViewCheck, &QCheckBox::toggled, this, [this](bool) { refreshAccessTable(); });
    connect(m_smartSignInButton, &QPushButton::clicked, this, [this]() { smartLinkSignIn(); });
    connect(m_smartSignOutButton, &QPushButton::clicked, this, &MainWindow::smartLinkSignOut);
    connect(m_userAddButton, &QPushButton::clicked, this, &MainWindow::addWebUser);
    connect(m_userPasswdButton, &QPushButton::clicked, this, &MainWindow::changeWebPassword);
    connect(m_userRemoveButton, &QPushButton::clicked, this, &MainWindow::removeWebUser);
    connect(m_userRoleButton, &QPushButton::clicked, this, &MainWindow::setWebUserRole);
    connect(m_userList, &QListWidget::itemSelectionChanged, this, [this]() {
        const bool sel = m_userList->currentItem() != nullptr;
        m_userPasswdButton->setEnabled(sel);
        m_userRemoveButton->setEnabled(sel);
        m_userRoleButton->setEnabled(sel);
    });
    connect(m_reqListenerButton, &QPushButton::clicked, this, [this]() { decideRequest("listener"); });
    connect(m_reqOperatorButton, &QPushButton::clicked, this, [this]() { decideRequest("operator"); });
    connect(m_reqRejectButton, &QPushButton::clicked, this, [this]() { decideRequest(QString()); });
    connect(m_requestList, &QListWidget::itemSelectionChanged, this, [this]() {
        const bool sel = m_requestList->currentItem() != nullptr;
        m_reqListenerButton->setEnabled(sel);
        m_reqOperatorButton->setEnabled(sel);
        m_reqRejectButton->setEnabled(sel);
    });
    connect(m_browseButton, &QPushButton::clicked, this, &MainWindow::browseSettingsFile);
    connect(m_autostartCheck, &QCheckBox::toggled, this, &MainWindow::setAutostart);
    connect(m_startStopButton, &QPushButton::clicked, this, &MainWindow::onStartStop);
    connect(m_openBrowserButton, &QPushButton::clicked, this, &MainWindow::openBrowser);
    connect(m_copyUrlButton, &QPushButton::clicked, this, &MainWindow::copyUrl);
    connect(m_logFolderButton, &QPushButton::clicked, this, &MainWindow::openLogFolder);
}

void MainWindow::buildTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;
    m_tray = new QSystemTrayIcon(windowIcon(), this);
    auto *menu = new QMenu(this);
    m_trayStartStop = menu->addAction("Start", this, &MainWindow::onStartStop);
    m_trayOpenBrowser = menu->addAction("Open browser", this, &MainWindow::openBrowser);
    menu->addAction("Show window", this, &MainWindow::showAndRaise);
    menu->addSeparator();
    menu->addAction("Quit", this, &MainWindow::quitAfterStop);
    m_tray->setContextMenu(menu);
    m_tray->setToolTip("FlexWeb");
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            showAndRaise();
    });
    m_tray->show();
}

void MainWindow::showAndRaise()
{
    show();
    setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    raise();
    activateWindow();
}

// --- Config <-> form -------------------------------------------------------

void MainWindow::loadConfig()
{
    QSettings s;
    m_cfg.load(s);
}

void MainWindow::saveConfig()
{
    QSettings s;
    m_cfg.save(s);
    s.sync();          // on disk now: the launcher may be ended from the tray or by Windows
}

void MainWindow::applyConfigToForm()
{
    m_flexAudioCombo->setCurrentIndex(qMax(0, m_flexAudioCombo->findData(m_cfg.flexAudio)));
    m_listStyleCombo->setCurrentIndex(qMax(0, m_listStyleCombo->findData(m_cfg.radioListStyle)));
    m_ampEdit->setText(m_cfg.stationAmp);
    m_tunerEdit->setText(m_cfg.tunerPort);
    m_tunerTuneCheck->setChecked(m_cfg.tunerTune);
    m_tunerControlCheck->setChecked(m_cfg.tunerControl);
    m_onDemandSpin->setValue(m_cfg.onDemandSeconds);
    m_restLanCheck->setChecked(m_cfg.restLan);
    m_guestViewCheck->setChecked(m_cfg.guestView);
    m_guestTuneCheck->setChecked(m_cfg.guestTune);
    m_allowRequestsCheck->setChecked(m_cfg.allowRequests);
    m_ntfyTopicEdit->setText(m_cfg.ntfyTopic);
    m_guestTuneCheck->setEnabled(m_cfg.guestView);
    updateSmartLinkStatus();
    refreshUsers();
    m_noAutoConnectCheck->setChecked(m_cfg.noAutoConnect);
    m_portSpin->setValue(m_cfg.webPort);
    m_settingsEdit->setText(m_cfg.settingsFile);
    m_extraEdit->setText(m_cfg.extraArguments);
    m_startOnOpenCheck->setChecked(m_cfg.startServerOnOpen);
    m_openBrowserCheck->setChecked(m_cfg.openBrowserOnStart);
    m_autostartCheck->setChecked(autostartEnabled());
    refreshRadioList();
}

void MainWindow::applyFormToConfig()
{
    // The radios themselves are changed in their own window, straight into m_cfg.
    m_cfg.flexAudio = m_flexAudioCombo->currentData().toString();
    m_cfg.radioListStyle = m_listStyleCombo->currentData().toString();
    m_cfg.stationAmp = m_ampEdit->text().trimmed();
    m_cfg.tunerPort = m_tunerEdit->text().trimmed();
    m_cfg.tunerTune = m_tunerTuneCheck->isChecked();
    m_cfg.tunerControl = m_tunerControlCheck->isChecked();
    m_cfg.onDemandSeconds = m_onDemandSpin->value();
    m_cfg.restLan = m_restLanCheck->isChecked();
    m_cfg.guestView = m_guestViewCheck->isChecked();
    m_cfg.guestTune = m_guestTuneCheck->isChecked();
    m_cfg.allowRequests = m_allowRequestsCheck->isChecked();
    m_cfg.ntfyTopic = m_ntfyTopicEdit->text().trimmed();
    m_cfg.noAutoConnect = m_noAutoConnectCheck->isChecked();
    m_cfg.webPort = m_portSpin->value();
    const QString settings = m_settingsEdit->text().trimmed();
    // The server resolves -s against its working directory; hand it an
    // absolute path so the file is where the user expects.
    m_cfg.settingsFile = settings.isEmpty()
        ? QString()
        : QDir::toNativeSeparators(QFileInfo(settings).absoluteFilePath());
    m_cfg.extraArguments = m_extraEdit->text();
    m_cfg.startServerOnOpen = m_startOnOpenCheck->isChecked();
    m_cfg.openBrowserOnStart = m_openBrowserCheck->isChecked();
}

void MainWindow::refreshSerialPorts(QComboBox *combo)
{
    const QString current = combo->currentData().toString();
    combo->clear();
    combo->addItem("Auto (first Icom found)", QString());
    for (const QSerialPortInfo &info : QSerialPortInfo::availablePorts()) {
        QString label = info.portName();
        if (!info.description().isEmpty())
            label += QStringLiteral(" — ") + info.description();
        if (!info.serialNumber().isEmpty())
            label += QStringLiteral(" (%1)").arg(info.serialNumber());
        combo->addItem(label, info.portName());
    }
    selectByData(combo, current, "%1 (not present)");
}

void MainWindow::refreshAudioDevices(QComboBox *combo)
{
    const QString current = combo->currentData().toString();
    combo->clear();
    combo->addItem("Default (USB Audio CODEC when present)", QString());
    QStringList seen;
    // The same list the server prints for --audio-device list.
    for (const QAudioDeviceInfo &device : QAudioDeviceInfo::availableDevices(QAudio::AudioInput)) {
        const QString name = device.deviceName();
        if (name.isEmpty() || seen.contains(name))
            continue;
        seen << name;
        combo->addItem(name, name);
    }
    selectByData(combo, current, "%1 (not present)");
}

void MainWindow::selectByData(QComboBox *combo, const QString &data, const QString &missingLabel)
{
    int index = combo->findData(data);
    if (index < 0 && !data.isEmpty()) {
        // Keep a saved choice visible even when the device is unplugged.
        combo->addItem(missingLabel.arg(data), data);
        index = combo->count() - 1;
    }
    combo->setCurrentIndex(qMax(0, index));
}

void MainWindow::setFormEnabled(bool enabled)
{
    m_rigGroup->setEnabled(enabled);
    m_serverGroup->setEnabled(enabled);
}

void MainWindow::updateButtons()
{
    QString label;
    bool enabled = true;
    switch (m_server.state()) {
    case ServerProcess::Stopped:  label = "Start"; break;
    case ServerProcess::Starting:
    case ServerProcess::Running:  label = "Stop"; break;
    case ServerProcess::Stopping: label = "Stopping…"; enabled = false; break;
    }
    m_startStopButton->setText(label);
    m_startStopButton->setEnabled(enabled);
    const bool up = m_server.isRunning() && !m_url.isEmpty();
    m_openBrowserButton->setEnabled(up);
    m_copyUrlButton->setEnabled(up);
    if (m_trayStartStop) {
        m_trayStartStop->setText(label);
        m_trayStartStop->setEnabled(enabled);
    }
    if (m_trayOpenBrowser)
        m_trayOpenBrowser->setEnabled(up);
}

// --- Actions ---------------------------------------------------------------

void MainWindow::onStartStop()
{
    if (m_server.isRunning())
        stopServer();
    else if (m_server.state() == ServerProcess::Stopped)
        startServer();
}

void MainWindow::startServer()
{
    if (m_server.state() != ServerProcess::Stopped)
        return;
    applyFormToConfig();
    saveConfig();

    {
        const QVector<LaunchConfig::Radio> list = m_cfg.usableRadios();
        const char *why = nullptr;
        bool smart = false;
        for (const LaunchConfig::Radio &r : list) smart = smart || r.type == QLatin1String("smartlink");
        if (list.isEmpty()) why = "Add a radio first (Radios tab, Add…).";
        else if (list.size() == 1 && list.first().type == QLatin1String("icomlan") && list.first().host.isEmpty())
            why = "Enter the radio's address first (Radios tab, Edit…).";
        else if (smart && !QSettings("wfweb", "smartlink").contains("refreshToken"))
            why = "Sign in to SmartLink first (Radios tab, Sign in…).";
        if (why) {
            showAndRaise();
            QMessageBox::warning(this, "FlexWeb", why);
            return;
        }
    }
    if (!QFileInfo::exists(m_exePath)) {
        showAndRaise();
        QMessageBox::critical(this, "FlexWeb",
            QStringLiteral("%1 was not found next to the launcher:\n%2")
                .arg(kServerExe, QDir::toNativeSeparators(m_exePath)));
        return;
    }
    if (portInUse(m_cfg.webPort) && !resolvePortConflict(m_cfg.webPort))
        return;

    // A fresh file, so nothing from the previous run shows up in the pane
    // before the server truncates it.
    QDir().mkpath(QFileInfo(m_logPath).absolutePath());
    QFile::remove(m_logPath);

    m_url.clear();
    m_rigHint.clear();
    m_rigConnected = false;
    setRigStatus(QString(), true);

    const QStringList args = m_cfg.toArguments(QDir::toNativeSeparators(m_logPath));
    m_server.start(m_exePath, args);
    appendLauncherLine(QStringLiteral("Starting: %1").arg(m_server.commandLine()));
    m_tail.follow(m_logPath);
    m_poller.begin(m_cfg.restProbeUrls());
}

void MainWindow::stopServer()
{
    if (!m_server.isRunning())
        return;
    appendLauncherLine("Stopping FlexWeb (q on its stdin)…");
    m_server.stop();
}

void MainWindow::quitAfterStop()
{
    m_quitWhenStopped = true;
    hide();
    if (m_server.isRunning())
        stopServer();
    else if (m_server.state() == ServerProcess::Stopped)
        qApp->quit();
    // Stopping: onServerFinished quits.
}

void MainWindow::openBrowser()
{
    if (m_url.isEmpty())
        return;
    QSettings s;
    if (m_url.startsWith("https") && !s.value(kCertHintKey, false).toBool()) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Information);
        box.setWindowTitle("FlexWeb");
        box.setText("Your browser will warn about the certificate.");
        box.setInformativeText(
            "FlexWeb serves the web UI over HTTPS with a certificate it made on this computer, "
            "so the browser cannot verify it. The warning is expected: choose Advanced, then "
            "Proceed (or Accept the risk). The browser remembers the choice.");
        auto *dontShow = new QCheckBox("Don't show this again", &box);
        box.setCheckBox(dontShow);
        box.exec();
        if (dontShow->isChecked())
            s.setValue(kCertHintKey, true);
    }
    QDesktopServices::openUrl(QUrl(m_url));
}

void MainWindow::copyUrl()
{
    if (!m_url.isEmpty())
        QApplication::clipboard()->setText(m_url);
}

void MainWindow::browseSettingsFile()
{
    const QString current = m_settingsEdit->text().trimmed();
    const QString startDir = current.isEmpty()
        ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
        : QFileInfo(current).absolutePath();
    const QString file = QFileDialog::getSaveFileName(this, "FlexWeb settings file", startDir,
                                                      "Settings (*.ini);;All files (*)", nullptr,
                                                      QFileDialog::DontConfirmOverwrite);
    if (!file.isEmpty())
        m_settingsEdit->setText(QDir::toNativeSeparators(file));
}

void MainWindow::openLogFolder()
{
    const QString dir = QFileInfo(m_logPath).absolutePath();
    QDir().mkpath(dir);
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}

bool MainWindow::portInUse(int port) const
{
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, quint16(port));
    const bool open = socket.waitForConnected(300);
    socket.abort();
    return open;
}

bool MainWindow::resolvePortConflict(int port)
{
    const PortOwner owner = PortOwner::lookup(quint16(port), m_logPath);

    QString who;
    if (owner.found)
        who = owner.image.isEmpty() ? QStringLiteral("PID %1").arg(owner.pid)
                                    : QStringLiteral("%1 (PID %2)").arg(owner.image).arg(owner.pid);
    setWebStatus(who.isEmpty() ? QStringLiteral("port %1 is already in use").arg(port)
                               : QStringLiteral("port %1 is in use by %2").arg(port).arg(who), false);
    appendLauncherLine(who.isEmpty()
        ? QStringLiteral("Port %1 is already in use, not starting.").arg(port)
        : QStringLiteral("Port %1 is in use by %2, not starting.").arg(port).arg(who));
    if (!owner.commandLine.isEmpty())
        appendLauncherLine(QStringLiteral("Its command line: %1").arg(PortOwner::masked(owner.commandLine)));
    showAndRaise();

    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle("FlexWeb");
    box.setText(QStringLiteral("Port %1 is already in use.").arg(port));

    if (!owner.isWfweb) {
        box.setInformativeText(owner.found
            ? QStringLiteral("It is held by %1, which is not FlexWeb. Stop that program, or choose a different web port.").arg(who)
            : QStringLiteral("Is another FlexWeb running? Stop it, or choose a different web port."));
        box.addButton(QMessageBox::Ok);
        box.exec();
        return false;
    }

    QString info = QStringLiteral("Another FlexWeb is running as PID %1").arg(owner.pid);
    if (!owner.commandLine.isEmpty()) {
        // One flag per line: a message box grows to fit its longest line,
        // and a full command line would push the buttons off the screen.
        QString shown = PortOwner::masked(owner.commandLine);
        shown.replace(QRegularExpression("\\s+(?=-)"), QStringLiteral("\n    "));
        // A zero-width space after each separator lets the exe path wrap
        // instead of dictating the dialog's width.
        shown.replace(QRegularExpression("([\\\\/])"), QStringLiteral("\\1") + QChar(0x200B));
        info += QStringLiteral(":\n%1").arg(shown);
    }
    info += "\n\n";
    if (owner.fromLauncher)
        info += "It was started by an earlier launcher and can be stopped from here.";
    else
        info += "If it has a console window, press q there for a clean shutdown. "
                "Stopping it from here ends it at once.";
    if (owner.isLan)
        info += "\n\nIt is connected to a LAN rig: stopping it here skips the logout, "
                "and the radio may refuse new connections for a few minutes.";
    box.setInformativeText(info);
    QPushButton *stopButton = box.addButton("Stop it and start", QMessageBox::AcceptRole);
    QPushButton *cancelButton = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(cancelButton);
    box.exec();
    if (box.clickedButton() != stopButton)
        return false;

    QString error;
    if (!PortOwner::terminate(owner.pid, &error)) {
        appendLine(now(), QStringLiteral("Could not stop PID %1: %2").arg(owner.pid).arg(error), LogLine::Critical);
        QMessageBox::critical(this, "FlexWeb", QStringLiteral("Could not stop FlexWeb (PID %1):\n%2").arg(owner.pid).arg(error));
        return false;
    }
    appendLauncherLine(QStringLiteral("Stopped FlexWeb (PID %1), which held port %2.").arg(owner.pid).arg(port));

    // The listening socket closes a moment after the process; allow a few seconds.
    QElapsedTimer waited;
    waited.start();
    while (portInUse(port) && waited.elapsed() < 5000)
        QThread::msleep(100);
    if (portInUse(port)) {
        setWebStatus(QStringLiteral("port %1 is still in use").arg(port), false);
        appendLauncherLine(QStringLiteral("Port %1 is still in use after stopping PID %2.").arg(port).arg(owner.pid));
        return false;
    }
    return true;
}

// --- Server events ---------------------------------------------------------

void MainWindow::onServerState(ServerProcess::State state)
{
    switch (state) {
    case ServerProcess::Starting:
        setFormEnabled(false);
        setWebStatus(QStringLiteral("starting on port %1…").arg(m_cfg.webPort), true);
        break;
    case ServerProcess::Stopping:
        setWebStatus("stopping…", true);
        break;
    case ServerProcess::Running:
        break;
    case ServerProcess::Stopped:
        m_liveRadios = QJsonArray();
        m_liveIndex = -1;
        break;
    }
    updateButtons();
    updateRadioStatus();
}

void MainWindow::onServerFinished(int exitCode, bool crashed)
{
    m_tail.stop();
    m_poller.stop();
    appendLauncherLine(crashed ? QStringLiteral("FlexWeb crashed.")
                               : QStringLiteral("FlexWeb exited with code %1.").arg(exitCode));
    m_url.clear();
    m_rigConnected = false;
    setFormEnabled(true);
    setWebStatus("stopped", true);
    setRigStatus(QString(), true);
    updateButtons();
    if (m_tray)
        m_tray->setToolTip("FlexWeb");
    if (m_quitWhenStopped)
        qApp->quit();
}

void MainWindow::onServerFailedToStart(const QString &error)
{
    m_tail.stop();
    m_poller.stop();
    appendLine(now(), QStringLiteral("Could not start %1: %2").arg(kServerExe, error), LogLine::Critical);
    setFormEnabled(true);
    setWebStatus("failed to start", false);
    updateButtons();
    if (m_quitWhenStopped) {
        qApp->quit();
        return;
    }
    showAndRaise();
    QMessageBox::critical(this, "FlexWeb", QStringLiteral("Could not start %1:\n%2").arg(kServerExe, error));
}

void MainWindow::onLogLine(const QString &text)
{
    LogLine line;
    if (!LogParser::parse(text, line)) {
        appendLine(QString(), text, LogLine::Info);
        return;
    }
    appendLine(line.timestamp.toString("hh:mm:ss"), LogParser::tidy(line.message), line.level);

    const LogEvent e = LogParser::classify(line.message);
    switch (e.kind) {
    case LogEvent::WebListening:
        if (!m_poller.isListening())
            setWebStatus(QStringLiteral("port %1 open, waiting for the API…").arg(e.detail), true);
        break;
    case LogEvent::WebFailed:
        setWebStatus(QStringLiteral("failed: port %1 could not be opened").arg(e.detail), false);
        m_poller.stop();
        appendLauncherLine("Stop the server, then pick another web port or stop whatever holds this one.");
        updateButtons();
        break;
    case LogEvent::WebPlainHttp:
        appendLauncherLine("TLS is unavailable, so the web UI is plain HTTP. The microphone only works when the page is opened as localhost.");
        break;
    case LogEvent::SerialOpened:
        setRigHint(QStringLiteral("%1 open, identifying the rig").arg(e.detail), true);
        break;
    case LogEvent::SerialFailed:
        setRigHint(QStringLiteral("%1 could not be opened").arg(e.detail), false);
        break;
    case LogEvent::SerialAutoDetected:
        setRigHint(QStringLiteral("found %1").arg(e.detail), true);
        break;
    case LogEvent::SerialFallback:
        setRigHint("no Icom port found, trying the OS default port", false);
        break;
    case LogEvent::RigModel:
        setRigHint(e.detail, true);
        break;
    case LogEvent::LanLoginFailed:
        setRigHint("LAN login failed: check the user name and password", false);
        break;
    case LogEvent::LanFailed:
        setRigHint(QStringLiteral("LAN: %1").arg(e.detail), false);
        break;
    case LogEvent::RigOnDemand:
        setRigHint("on demand: connects when a browser opens the page", true);
        break;
    case LogEvent::RigReleased:
        // Punch list 29: the status used to stay on "<rig> connected".
        m_rigConnected = false;
        setRigHint("released, waiting for a browser", true);
        break;
    case LogEvent::RigReconnecting:
        setRigHint("a browser opened the page, connecting", true);
        break;
    case LogEvent::Plain:
    case LogEvent::AudioWarning:
    case LogEvent::Note:
        break;
    }
}

void MainWindow::onListening(bool https)
{
    m_url = m_cfg.webUrl(https);
    setWebStatus(QStringLiteral("listening at %1").arg(m_url), true);

    QStringList lanUrls;
    for (const QHostAddress &address : QNetworkInterface::allAddresses()) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback())
            lanUrls << QStringLiteral("%1://%2:%3/").arg(https ? "https" : "http", address.toString()).arg(m_cfg.webPort);
    }
    m_copyUrlButton->setToolTip(lanUrls.isEmpty() ? QString()
                                                  : "From another device on the LAN:\n" + lanUrls.join('\n'));
    if (m_tray)
        m_tray->setToolTip(QStringLiteral("FlexWeb — %1").arg(m_url));
    updateButtons();
    if (m_cfg.openBrowserOnStart)
        openBrowser();
}

void MainWindow::onStatus(const QJsonObject &info)
{
    // A LAN rig's capabilities stay loaded after its session is released
    // (--on-demand, Disconnect), so "connected" alone is not enough.
    const bool lanDown = info.value(QStringLiteral("isLan")).toBool()
                         && !info.value(QStringLiteral("lanConnected")).toBool();
    const bool connected = info.value(QStringLiteral("connected")).toBool() && !lanDown;
    const QString model = info.value(QStringLiteral("model")).toString();
    m_liveRadios = info.value(QStringLiteral("radios")).toArray();
    m_liveIndex = info.value(QStringLiteral("radioIndex")).toInt(-1);
    struct StatusAfter { MainWindow *w; ~StatusAfter() { w->updateRadioStatus(); } } after{this};
    if (connected) {
        m_rigConnected = true;
        setRigStatus(model.isEmpty() ? QStringLiteral("connected") : model + " connected", true);
        return;
    }
    const bool was = m_rigConnected;
    m_rigConnected = false;
    if (m_rigHint.isEmpty())
        setRigStatus("waiting for the rig", true);
    else if (was)
        setRigStatus(m_rigHint, m_rigHintOk);
}

void MainWindow::onProbeTimeout()
{
    setWebStatus(QStringLiteral("no answer on port %1 after %2 s, see the log")
                     .arg(m_cfg.webPort).arg(StatusPoller::deadlineMs / 1000), false);
}

// --- Status and log pane ---------------------------------------------------

void MainWindow::appendLauncherLine(const QString &text)
{
    appendLine(now(), text, LogLine::Info, kColorLauncher);
}

void MainWindow::appendLine(const QString &stamp, const QString &text, LogLine::Level level, const QString &color)
{
    QString tint = color;
    QString tag;
    if (tint.isEmpty()) {
        switch (level) {
        case LogLine::Warning:  tint = kColorWarning; tag = "WRN "; break;
        case LogLine::Critical:
        case LogLine::Fatal:    tint = kColorError; tag = "CRT "; break;
        case LogLine::Debug:    tint = kColorMuted; break;
        case LogLine::Info:     break;
        }
    }
    QString html;
    if (!stamp.isEmpty())
        html += QStringLiteral("<span style=\"color:%1\">%2</span> ").arg(kColorMuted, escaped(stamp));
    const QString body = escaped(tag + text);
    html += tint.isEmpty() ? body : QStringLiteral("<span style=\"color:%1\">%2</span>").arg(tint, body);

    // Keep following the tail unless the user scrolled up. The block cap
    // drops old lines from the top, which defeats the view's own heuristic.
    QScrollBar *bar = m_logView->verticalScrollBar();
    const bool atBottom = bar->value() >= bar->maximum() - 2;
    m_logView->appendHtml(html);
    if (atBottom)
        bar->setValue(bar->maximum());
}

void MainWindow::setWebStatus(const QString &text, bool ok)
{
    m_webStatusLabel->setText(QStringLiteral("<b>Web:</b> <span style=\"color:%1\">%2</span>")
                                  .arg(ok ? kColorOk : kColorError, escaped(text)));
}

void MainWindow::setRigStatus(const QString &text, bool ok)
{
    if (text.isEmpty()) {
        m_rigStatusLabel->clear();
        return;
    }
    m_rigStatusLabel->setText(QStringLiteral("<b>Rig:</b> <span style=\"color:%1\">%2</span>")
                                  .arg(ok ? kColorOk : kColorError, escaped(text)));
}

void MainWindow::setRigHint(const QString &text, bool ok)
{
    m_rigHint = text;
    m_rigHintOk = ok;
    if (!m_rigConnected)
        setRigStatus(text, ok);
}

// --- Autostart (Windows Run key) ------------------------------------------

bool MainWindow::autostartEnabled() const
{
#ifdef Q_OS_WIN
    QSettings run(kRunKey, QSettings::NativeFormat);
    return run.contains(kAutostartValue);
#else
    return false;
#endif
}

void MainWindow::setAutostart(bool enabled)
{
#ifdef Q_OS_WIN
    QSettings run(kRunKey, QSettings::NativeFormat);
    if (enabled)
        run.setValue(kAutostartValue, QStringLiteral("\"%1\" --tray")
                         .arg(QDir::toNativeSeparators(QCoreApplication::applicationFilePath())));
    else
        run.remove(kAutostartValue);
#else
    Q_UNUSED(enabled);
#endif
}

// --- Closing ---------------------------------------------------------------

// --- FlexRadio / SmartLink -------------------------------------------------

// The amplifier and name fields show the chosen kind of radio's own values:
// switching USB / Icom LAN / Flex keeps what was typed for the one left and
// shows the one picked.
// --- Radios ----------------------------------------------------------------

namespace {

// "*guest" and "*admins" are the server's words; the list says them plainly.
QString whoText(const QStringList &users)
{
    if (users.isEmpty()) return QStringLiteral("Everyone");
    QStringList shown;
    for (const QString &u : users) {
        if (u == QLatin1String("*admins")) continue;
        shown << (u == QLatin1String("*guest") ? QStringLiteral("guests") : u);
    }
    return shown.isEmpty() ? QStringLiteral("Admins only") : shown.join(", ");
}

QString shownName(const LaunchConfig::Radio &r, bool many)
{
    const QString n = r.name.trimmed();
    if (!n.isEmpty()) return n;
    return many ? r.defaultName() : QStringLiteral("(the rig's model)");
}

} // namespace

int MainWindow::selectedRadio() const
{
    QTreeWidgetItem *it = m_radioTree->currentItem();
    return it && it->parent() ? it->data(0, Qt::UserRole).toInt() : -1;
}

void MainWindow::refreshRadioList(int select)
{
    if (select == -2) select = selectedRadio();
    m_radioTree->clear();
    QStringList why;
    m_cfg.usableOrder(&why);
    const bool many = m_cfg.radios.size() > 1;
    static const char *const heads[3] = {"FLEX", "ICOM", "USB"};
    QTreeWidgetItem *pick = nullptr;
    for (int k = 0; k < 3; ++k) {
        QTreeWidgetItem *head = nullptr;
        for (int i = 0; i < m_cfg.radios.size(); ++i) {
            const LaunchConfig::Radio &r = m_cfg.radios.at(i);
            if (r.kind() != k) continue;
            if (!head) {
                head = new QTreeWidgetItem(m_radioTree, QStringList(heads[k]));
                head->setFlags(Qt::ItemIsEnabled);
                QFont f = head->font(0);
                f.setBold(true);
                head->setFont(0, f);
                head->setFirstColumnSpanned(true);
            }
            auto *it = new QTreeWidgetItem(head);
            it->setData(0, Qt::UserRole, i);
            it->setData(0, Qt::UserRole + 1, why.value(i));
            it->setText(0, shownName(r, many));
            QString where, address;
            if (r.type == QLatin1String("smartlink")) {
                where = "SmartLink";
                address = r.host.trimmed().isEmpty() || r.host.trimmed() == "auto" ? QStringLiteral("the account's only radio") : r.host.trimmed();
            } else if (r.type == QLatin1String("icomlan")) {
                where = "On the network";
                address = r.host.trimmed().isEmpty() ? QStringLiteral("no address yet") : r.host.trimmed();
                if (!r.radio.trimmed().isEmpty()) address += QStringLiteral(" \u00b7 ") + r.radio.trimmed();
            } else if (r.isUsb()) {
                where = "USB";
                address = r.serialPort.isEmpty() ? QStringLiteral("found automatically") : r.serialPort;
            } else {
                where = "On my network";
                address = r.host.trimmed().isEmpty() || r.host.trimmed() == "auto" ? QStringLiteral("found automatically") : r.host.trimmed();
            }
            it->setText(1, where);
            it->setText(2, address);
            QStringList devs;
            if (r.amp) devs << "Amp";
            if (r.tuner) devs << "Tuner";
            it->setText(3, devs.isEmpty() ? QStringLiteral("\u2014") : devs.join(", "));
            it->setText(4, r.isUsb() ? QStringLiteral("Everyone") : whoText(r.users));
            if (i == select) pick = it;
        }
    }
    m_radioTree->expandAll();
    for (int c = 0; c < 5; ++c) m_radioTree->resizeColumnToContents(c);
    if (pick) m_radioTree->setCurrentItem(pick);
    m_radioNote->setText(m_cfg.radios.isEmpty() ? QStringLiteral("No radio yet. Press Add\u2026 to set one up.")
        : many ? QStringLiteral("The page's start screen offers these radios; one is used at a time.")
               : QStringLiteral("One radio: the page opens it. Add more and the page's start screen offers them all."));
    // With several radios the server always lets go of the one in use.
    m_onDemandSpin->setSpecialValueText(many ? QStringLiteral("30 s after the last browser closes")
                                             : QStringLiteral("never (stay connected)"));
    updateRadioStatus();
    updateRadioButtons();
    updateDeviceLabels();
    refreshAccessTable();
}

// The Status column: why a radio is left out, else what the running server says.
void MainWindow::updateRadioStatus()
{
    const bool many = m_cfg.radios.size() > 1;
    const bool running = m_server.isRunning();
    for (int t = 0; t < m_radioTree->topLevelItemCount(); ++t) {
        QTreeWidgetItem *head = m_radioTree->topLevelItem(t);
        for (int c = 0; c < head->childCount(); ++c) {
            QTreeWidgetItem *it = head->child(c);
            const int i = it->data(0, Qt::UserRole).toInt();
            const QString why = it->data(0, Qt::UserRole + 1).toString();
            QString text;
            QColor color = palette().color(QPalette::Text);
            if (!why.isEmpty()) {
                text = why;
                color = QColor(kColorWarning);
            } else if (running && i >= 0 && i < m_cfg.radios.size()) {
                const QString name = m_cfg.radios.at(i).name.trimmed().isEmpty() ? m_cfg.radios.at(i).defaultName()
                                                                                 : m_cfg.radios.at(i).name.trimmed();
                if (m_liveRadios.isEmpty()) {
                    if (!many && m_rigConnected) { text = "connected"; color = QColor(kColorOk); }
                } else {
                    for (int n = 0; n < m_liveRadios.size(); ++n) {
                        const QJsonObject o = m_liveRadios.at(n).toObject();
                        if (o.value("name").toString().compare(name, Qt::CaseInsensitive) != 0) continue;
                        const QString reach = o.value("reach").toString();
                        if (n == m_liveIndex && m_rigConnected) { text = "in use"; color = QColor(kColorOk); }
                        else if (reach == "up") { text = "ready"; color = QColor(kColorOk); }
                        else if (reach == "down") { text = o.value("reachWhy").toString("not answering"); color = QColor(kColorError); }
                        else if (reach == "checking") text = "checking";
                        else if (n == m_liveIndex) text = "selected";
                    }
                }
            }
            it->setText(5, text);
            it->setForeground(5, color);
        }
    }
    m_radioTree->resizeColumnToContents(5);
}

void MainWindow::updateRadioButtons()
{
    const int i = selectedRadio();
    m_radioEditButton->setEnabled(i >= 0);
    m_radioRemoveButton->setEnabled(i >= 0);
    bool up = false, down = false;
    if (i >= 0) {
        for (int n = 0; n < m_cfg.radios.size(); ++n) {
            if (n == i || m_cfg.radios.at(n).kind() != m_cfg.radios.at(i).kind()) continue;
            (n < i ? up : down) = true;
        }
    }
    m_radioUpButton->setEnabled(up);
    m_radioDownButton->setEnabled(down);
}

// Under Station devices: which radios the amplifier and the tuner are ticked on.
void MainWindow::updateDeviceLabels()
{
    const bool many = m_cfg.radios.size() > 1;
    auto text = [&](bool LaunchConfig::Radio::*flag, const QString &address) {
        QStringList on;
        for (const LaunchConfig::Radio &r : m_cfg.radios)
            if (r.*flag) on << shownName(r, many);
        if (address.trimmed().isEmpty()) return on.isEmpty() ? QString() : QStringLiteral("Ticked on %1, but not set here").arg(on.join(", "));
        if (on.isEmpty()) return QStringLiteral("Not on any radio: tick it in a radio's Edit\u2026 window");
        return many ? QStringLiteral("Used with: %1").arg(on.join(", ")) : QString();
    };
    m_ampUsedLabel->setText(text(&LaunchConfig::Radio::amp, m_ampEdit->text()));
    m_tunerUsedLabel->setText(text(&LaunchConfig::Radio::tuner, m_tunerEdit->text()));
}

void MainWindow::radiosChanged(int select)
{
    refreshRadioList(select);
    applyFormToConfig();
    saveConfig();
    if (m_server.isRunning())
        appendLauncherLine("Radios: saved. Stop and start the server to use the change.");
}

void MainWindow::addRadio()
{
    LaunchConfig::Radio r;
    // The first radio gets the station's devices; a later one is asked.
    r.amp = r.tuner = m_cfg.radios.isEmpty();
    if (!editRadio(&r, -1)) return;
    m_cfg.radios << r;
    radiosChanged(m_cfg.radios.size() - 1);
}

void MainWindow::editSelectedRadio()
{
    const int i = selectedRadio();
    if (i < 0 || i >= m_cfg.radios.size()) return;
    if (editRadio(&m_cfg.radios[i], i)) radiosChanged(i);
}

void MainWindow::removeRadio()
{
    const int i = selectedRadio();
    if (i < 0 || i >= m_cfg.radios.size()) return;
    if (QMessageBox::question(this, "FlexWeb", QStringLiteral("Remove %1 from the list?")
                                  .arg(shownName(m_cfg.radios.at(i), true))) != QMessageBox::Yes)
        return;
    m_cfg.radios.remove(i);
    radiosChanged(-1);
}

// Up / Down within its own group: the page lists Flex radios, then Icoms.
void MainWindow::moveRadio(int dir)
{
    const int i = selectedRadio();
    if (i < 0 || i >= m_cfg.radios.size()) return;
    for (int n = i + dir; n >= 0 && n < m_cfg.radios.size(); n += dir) {
        if (m_cfg.radios.at(n).kind() != m_cfg.radios.at(i).kind()) continue;
        qSwap(m_cfg.radios[i], m_cfg.radios[n]);
        radiosChanged(n);
        return;
    }
}

// One radio: where it is, what is wired to it, who may use it.
bool MainWindow::editRadio(LaunchConfig::Radio *r, int index)
{
    QStringList taken;
    for (int i = 0; i < m_cfg.radios.size(); ++i)
        if (i != index) taken << shownName(m_cfg.radios.at(i), true);
    const bool alone = taken.isEmpty();

    QDialog d(this);
    d.setWindowTitle(index < 0 ? "Add a radio" : "Edit radio");
    auto *form = new QFormLayout(&d);
    auto *kind = new QComboBox(&d);
    kind->addItem("FlexRadio on my network", "flex");
    kind->addItem("FlexRadio somewhere else (SmartLink)", "smartlink");
    kind->addItem("Icom on the network", "icomlan");
    // A USB radio is the server's only radio: it cannot be one of several.
    if (alone || r->isUsb()) kind->addItem("Radio on USB (this computer)", "usb");
    kind->setCurrentIndex(qMax(0, kind->findData(r->type)));
    auto *name = new QLineEdit(r->name, &d);
    name->setPlaceholderText(alone ? "optional: shown on the page instead of the rig's model" : "what the page calls it");
    auto *host = new QLineEdit(r->type == "smartlink" || r->host == "auto" ? QString() : r->host, &d);

    // SmartLink: the radios of the signed-in account.
    auto *smart = new QComboBox(&d);
    smart->setEditable(true);
    smart->setMinimumWidth(340);
    auto *smartFind = new QPushButton(&d);
    auto *smartRow = new QWidget(&d);
    auto *smartLay = new QHBoxLayout(smartRow);
    smartLay->setContentsMargins(0, 0, 0, 0);
    smartLay->addWidget(smart, 1);
    smartLay->addWidget(smartFind);
    auto *smartNote = new QLabel(&d);
    smartNote->setWordWrap(true);
    auto fillSmart = [=](const QString &keep) {
        smart->clear();
        for (const SmartRadio &sr : m_smartRadios) {
            smart->addItem(sr.label, sr.serial);
            smart->setItemData(smart->count() - 1, sr.name, Qt::UserRole + 1);
        }
        const int i = smart->findData(keep);
        if (i >= 0) smart->setCurrentIndex(i);
        else if (keep.isEmpty() && smart->count() == 1) smart->setCurrentIndex(0);
        else { smart->setCurrentIndex(-1); smart->setEditText(keep); }
        QSettings sl("wfweb", "smartlink");
        const bool in = sl.contains("refreshToken");
        smartFind->setText(in ? "Find radios" : "Sign in…");
        smartNote->setText(!in ? "Sign in with the FlexRadio account the radio is on, then pick it from the list."
            : smart->count() ? QStringLiteral("Signed in as %1. Pick the radio from the list.").arg(sl.value("email").toString())
            : QStringLiteral("Signed in as %1. Press Find radios to list the radios that are online.").arg(sl.value("email").toString()));
    };
    fillSmart(r->type == "smartlink" && r->host != "auto" ? r->host : QString());
    connect(smartFind, &QPushButton::clicked, &d, [=]() {
        const QString keep = smart->currentIndex() >= 0 ? smart->currentData().toString() : smart->currentText().trimmed();
        if (QSettings("wfweb", "smartlink").contains("refreshToken")) smartLinkRefresh(); else smartLinkSignIn();
        fillSmart(keep);
    });
    // The radio's own name is a good name for the page.
    auto nameFromRadio = [=]() {
        const int i = smart->currentIndex();
        if (kind->currentData().toString() != "smartlink" || i < 0 || smart->itemText(i) != smart->currentText()) return;
        if (name->text().trimmed().isEmpty() || !name->isModified()) {
            name->setText(smart->itemData(i, Qt::UserRole + 1).toString());
            name->setModified(false);
        }
    };
    connect(smart, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [=](int) { nameFromRadio(); });

    // Icom on the network.
    auto *user = new QLineEdit(r->user, &d);
    auto *pass = new QLineEdit(r->pass, &d);
    pass->setEchoMode(QLineEdit::Password);
    auto *which = new QLineEdit(r->radio, &d);
    which->setPlaceholderText("the first (only needed on a server with several radios)");
    auto *buffer = new QSpinBox(&d);
    buffer->setRange(0, 1000);
    buffer->setSingleStep(50);
    buffer->setSuffix(" ms");
    buffer->setSpecialValueText("default (150 ms)");
    buffer->setToolTip("150 ms suits a home network; across the internet 300 ms or more stops dropouts.");
    buffer->setValue(r->bufferMs);

    // USB.
    auto *serial = new RefreshingComboBox(&d);
    auto *maker = new QComboBox(&d);
    maker->addItem("Icom", int(LaunchConfig::Icom));
    maker->addItem("Kenwood", int(LaunchConfig::Kenwood));
    maker->addItem("Yaesu", int(LaunchConfig::Yaesu));
    maker->setCurrentIndex(qMax(0, maker->findData(int(r->manufacturer))));
    auto *civ = new QLineEdit(r->civAddress, &d);
    civ->setPlaceholderText("auto (the rig's own, e.g. 0x94 for an IC-7300)");
    auto *audio = new RefreshingComboBox(&d);
    for (QComboBox *combo : {static_cast<QComboBox *>(serial), static_cast<QComboBox *>(audio)}) {
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(24);
    }
    refreshSerialPorts(serial);
    selectByData(serial, r->serialPort, "%1 (not present)");
    refreshAudioDevices(audio);
    selectByData(audio, r->audioDevice, "%1 (not present)");
    connect(serial, &RefreshingComboBox::aboutToShowPopup, &d, [=]() { refreshSerialPorts(serial); });
    connect(audio, &RefreshingComboBox::aboutToShowPopup, &d, [=]() { refreshAudioDevices(audio); });

    // What is wired to it.
    const QString ampAt = m_ampEdit->text().trimmed(), tunerAt = m_tunerEdit->text().trimmed();
    auto *amp = new QCheckBox(ampAt.isEmpty() ? QStringLiteral("Amplifier") : QStringLiteral("Amplifier (%1)").arg(ampAt), &d);
    auto *tuner = new QCheckBox(tunerAt.isEmpty() ? QStringLiteral("Tuner") : QStringLiteral("Tuner (%1)").arg(tunerAt), &d);
    amp->setChecked(r->amp);
    tuner->setChecked(r->tuner);
    auto *devRow = new QWidget(&d);
    auto *devLay = new QHBoxLayout(devRow);
    devLay->setContentsMargins(0, 0, 0, 0);
    devLay->addWidget(amp);
    devLay->addWidget(tuner);
    devLay->addStretch(1);
    auto *devNote = new QLabel(&d);
    devNote->setWordWrap(true);
    if (ampAt.isEmpty() || tunerAt.isEmpty())
        devNote->setText(QStringLiteral("The %1 set under Station devices on the Radios tab.")
            .arg(ampAt.isEmpty() && tunerAt.isEmpty() ? "amplifier's address and the tuner's port are"
                 : ampAt.isEmpty() ? "amplifier's address is" : "tuner's port is"));

    // Who may use it.
    const QStringList webUsers = webAuth::users();
    auto *who = new QComboBox(&d);
    who->addItem("Everyone who can sign in");
    who->addItem("Only the users ticked below");
    auto *whoList = new QListWidget(&d);
    whoList->setMaximumHeight(110);
    for (const QString &u : webUsers) {
        const bool admin = webAuth::role(u) == QLatin1String("admin");
        auto *it = new QListWidgetItem(admin ? QStringLiteral("%1 (admin: always)").arg(u) : u, whoList);
        it->setData(Qt::UserRole, u.toLower());
        it->setFlags(admin ? Qt::ItemIsUserCheckable : Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
        it->setCheckState(admin || r->users.isEmpty() || r->users.contains(u.toLower(), Qt::CaseInsensitive) ? Qt::Checked : Qt::Unchecked);
        it->setData(Qt::UserRole + 1, admin);
    }
    if (m_guestViewCheck->isChecked()) {
        auto *it = new QListWidgetItem("Guests (view only)", whoList);
        it->setData(Qt::UserRole, "*guest");
        it->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
        it->setCheckState(r->users.isEmpty() || r->users.contains("*guest") ? Qt::Checked : Qt::Unchecked);
        it->setData(Qt::UserRole + 1, false);
    }
    who->setCurrentIndex(r->users.isEmpty() ? 0 : 1);
    auto *whoNote = new QLabel("No web users yet, so anyone who reaches the page can use it. Add users on the Web users tab to choose.", &d);
    whoNote->setWordWrap(true);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    // Only the rows of the chosen kind are in the form: a hidden row would
    // still leave its gap.
    struct Row { const char *label; QWidget *field; const char *kinds; };   // kinds: f s i u, or * = all
    const QVector<Row> rows = {
        {"Where is it?", kind, "*"}, {"IP address", host, "fi"}, {"Radio", smartRow, "s"}, {"", smartNote, "s"},
        {"User name", user, "i"}, {"Password", pass, "i"}, {"Radio on that server", which, "i"}, {"Audio buffer", buffer, "i"},
        {"Serial port", serial, "u"}, {"Manufacturer", maker, "u"}, {"CI-V address", civ, "u"}, {"Audio device", audio, "u"},
        {"Name", name, "*"}, {"Devices on it", devRow, "*"}, {"", devNote, "*"},
        {"Who can use it", who, "fsi"}, {"", whoList, "fsi"}, {"", whoNote, "fsi"}, {"", buttons, "*"},
    };
    auto show = [=]() {
        const QString t = kind->currentData().toString();
        const char k = t == "smartlink" ? 's' : t == "icomlan" ? 'i' : t == "usb" ? 'u' : 'f';
        while (form->rowCount() > 0) {
            const QFormLayout::TakeRowResult r = form->takeRow(0);
            if (r.labelItem) { delete r.labelItem->widget(); delete r.labelItem; }
            delete r.fieldItem;
        }
        host->setPlaceholderText(k == 'f' ? "leave empty to find it, or e.g. 192.168.1.60" : "192.168.1.50 or hostname");
        for (const Row &row : rows) {
            bool on = row.kinds[0] == '*' || strchr(row.kinds, k);
            if (row.field == devNote) on = on && !devNote->text().isEmpty();
            if (row.field == who) on = on && !webUsers.isEmpty();
            if (row.field == whoList) on = on && !webUsers.isEmpty() && who->currentIndex() == 1;
            if (row.field == whoNote) on = on && webUsers.isEmpty();
            row.field->setVisible(on);
            if (!on) continue;
            if (row.label[0]) form->addRow(row.label, row.field);
            else if (row.field == buttons) form->addRow(row.field);
            else form->addRow(QString(), row.field);
        }
        if (k == 's') nameFromRadio();
    };
    connect(kind, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [&d, show](int) { show(); d.adjustSize(); });
    connect(who, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [&d, show](int) { show(); d.adjustSize(); });
    show();
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &d, [&]() {
        const QString t = kind->currentData().toString();
        const QString n = name->text().trimmed();
        QString h = host->text().trimmed();
        if (t == "smartlink") {
            const int i = smart->currentIndex();
            h = (i >= 0 && smart->itemText(i) == smart->currentText()) ? smart->itemData(i).toString() : smart->currentText().trimmed();
        }
        LaunchConfig::Radio probe;
        probe.type = t;
        const QString asName = n.isEmpty() ? probe.defaultName() : n;
        const char *why = !alone && n.isEmpty() ? "Give the radio a name: the page's start screen lists it by that."
            : !alone && taken.contains(asName, Qt::CaseInsensitive) ? "Another radio already has that name."
            : t == "icomlan" && h.isEmpty() ? "Type the radio's IP address."
            : t == "smartlink" && h.isEmpty() && !alone ? "Pick the radio from the list (Sign in… / Find radios fills it)."
            : nullptr;
        if (why) { QMessageBox::warning(&d, "Radio", why); return; }
        const bool icom = t == "icomlan", usb = t == "usb";
        r->name = n;
        r->type = t;
        r->host = usb ? QString() : h;
        r->user = icom ? user->text() : QString();
        r->pass = icom ? pass->text() : QString();
        r->radio = icom ? which->text().trimmed() : QString();
        r->bufferMs = icom ? buffer->value() : 0;
        r->serialPort = usb ? serial->currentData().toString() : QString();
        r->manufacturer = usb ? LaunchConfig::Manufacturer(maker->currentData().toInt()) : LaunchConfig::Icom;
        r->civAddress = usb ? civ->text().trimmed() : QString();
        r->audioDevice = usb ? audio->currentData().toString() : QString();
        r->amp = amp->isChecked();
        r->tuner = tuner->isChecked();
        r->users.clear();
        if (!usb && !webUsers.isEmpty() && who->currentIndex() == 1) {
            bool all = true;
            for (int i = 0; i < whoList->count(); ++i) {
                QListWidgetItem *it = whoList->item(i);
                if (it->data(Qt::UserRole + 1).toBool()) continue;          // admins: always
                if (it->checkState() == Qt::Checked) r->users << it->data(Qt::UserRole).toString();
                else all = false;
            }
            if (all) r->users.clear();                                       // everyone
            else if (r->users.isEmpty()) r->users << "*admins";              // nobody but the admins
        }
        d.accept();
    });
    return d.exec() == QDialog::Accepted;
}

// Web users tab: a tick per user and radio. All ticked = everyone, as when
// the radio's own window says "Everyone".
void MainWindow::refreshAccessTable()
{
    if (!m_accessTable) return;
    m_accessBusy = true;
    const QStringList names = webAuth::users();
    QVector<int> cols;
    for (int i = 0; i < m_cfg.radios.size(); ++i)
        if (!m_cfg.radios.at(i).isUsb()) cols << i;
    const bool many = m_cfg.radios.size() > 1;
    const bool on = !names.isEmpty() && !cols.isEmpty();
    m_accessLabel->setVisible(on);
    m_accessTable->setVisible(on);
    m_accessTable->clear();
    const bool guests = m_guestViewCheck && m_guestViewCheck->isChecked();
    m_accessTable->setRowCount(on ? names.size() + (guests ? 1 : 0) : 0);
    m_accessTable->setColumnCount(on ? cols.size() : 0);
    if (on) {
        QStringList heads, rows;
        for (int i : cols) heads << shownName(m_cfg.radios.at(i), many);
        for (const QString &n : names) rows << n;
        if (guests) rows << "Guests";
        m_accessTable->setHorizontalHeaderLabels(heads);
        m_accessTable->setVerticalHeaderLabels(rows);
        for (int row = 0; row < rows.size(); ++row) {
            const bool guest = row >= names.size();
            const QString key = guest ? QStringLiteral("*guest") : names.at(row).toLower();
            const bool admin = !guest && webAuth::role(names.at(row)) == QLatin1String("admin");
            for (int c = 0; c < cols.size(); ++c) {
                const QStringList &u = m_cfg.radios.at(cols.at(c)).users;
                auto *it = new QTableWidgetItem;
                it->setFlags(admin ? Qt::ItemIsUserCheckable : Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
                it->setCheckState(admin || u.isEmpty() || u.contains(key, Qt::CaseInsensitive) ? Qt::Checked : Qt::Unchecked);
                it->setData(Qt::UserRole, cols.at(c));
                it->setData(Qt::UserRole + 1, key);
                it->setData(Qt::UserRole + 2, admin);
                if (admin) it->setToolTip("An admin can always use every radio.");
                m_accessTable->setItem(row, c, it);
            }
        }
        m_accessTable->resizeColumnsToContents();
    }
    m_accessBusy = false;
}

void MainWindow::accessChanged(QTableWidgetItem *item)
{
    if (m_accessBusy || !item) return;
    const int radio = item->data(Qt::UserRole).toInt();
    if (radio < 0 || radio >= m_cfg.radios.size()) return;
    QStringList list;
    bool all = true;
    for (int row = 0; row < m_accessTable->rowCount(); ++row) {
        QTableWidgetItem *it = m_accessTable->item(row, item->column());
        if (!it || it->data(Qt::UserRole + 2).toBool()) continue;
        if (it->checkState() == Qt::Checked) list << it->data(Qt::UserRole + 1).toString();
        else all = false;
    }
    if (all) list.clear();
    else if (list.isEmpty()) list << "*admins";
    m_cfg.radios[radio].users = list;
    // Not from inside the table's own signal: the list is rebuilt.
    QTimer::singleShot(0, this, [this]() { radiosChanged(); });
}

int MainWindow::runServerTool(const QStringList &args, const QByteArray &input, QString *output, int timeoutMs)
{
    if (!QFileInfo::exists(m_exePath)) {
        QMessageBox::critical(this, "FlexWeb", QStringLiteral("%1 was not found next to the launcher.").arg(kServerExe));
        return -1;
    }
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.setWorkingDirectory(QFileInfo(m_exePath).absolutePath());
#ifdef Q_OS_WIN
    p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
#endif
    QApplication::setOverrideCursor(Qt::WaitCursor);
    p.start(m_exePath, args);
    if (!p.waitForStarted(5000)) {
        QApplication::restoreOverrideCursor();
        return -1;
    }
    p.write(input);
    p.closeWriteChannel();
    QElapsedTimer t;
    t.start();
    // Keep the window painting while SmartLink answers.
    while (p.state() != QProcess::NotRunning && t.elapsed() < timeoutMs) {
        p.waitForFinished(50);
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    if (p.state() != QProcess::NotRunning) {
        p.kill();
        p.waitForFinished(1000);
    }
    QApplication::restoreOverrideCursor();
    if (output) *output = QString::fromLocal8Bit(p.readAll());
    return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
}

void MainWindow::fillSmartLinkRadios(const QString &output)
{
    // "  FLEX-6400  "Nick"  serial 1234-5678  Available  (...)"
    static const QRegularExpression re(R"re(^\s+(\S+)\s+"([^"]*)"\s+serial\s+(\S+)\s+(\S+))re");
    m_smartRadios.clear();
    for (const QString &line : output.split('\n')) {
        const auto m = re.match(line);
        if (!m.hasMatch()) continue;
        SmartRadio r;
        r.label = QString("%1 %2 (%3, %4)").arg(m.captured(1), m.captured(2), m.captured(3), m.captured(4));
        r.serial = m.captured(3);
        r.name = m.captured(2).isEmpty() ? m.captured(1) : m.captured(2);
        m_smartRadios << r;
    }
}

void MainWindow::updateSmartLinkStatus()
{
    QSettings s("wfweb", "smartlink");
    const bool signedIn = s.contains("refreshToken");
    const QString email = s.value("email").toString();
    m_smartStatusLabel->setText(signedIn ? QStringLiteral("Signed in%1").arg(email.isEmpty() ? QString() : " as " + email)
                                         : QStringLiteral("Not signed in"));
    m_smartSignOutButton->setEnabled(signedIn);
}

void MainWindow::smartLinkSignIn()
{
    bool ok = false;
    const QString email = QInputDialog::getText(this, "SmartLink sign-in", "FlexRadio account e-mail:",
                                                QLineEdit::Normal, QSettings("wfweb", "smartlink").value("email").toString(), &ok).trimmed();
    if (!ok || email.isEmpty()) return;
    const QString password = QInputDialog::getText(this, "SmartLink sign-in",
                                                   "Password (sent to FlexRadio's sign-in service, never stored):",
                                                   QLineEdit::Password, QString(), &ok);
    if (!ok || password.isEmpty()) return;
    QString out;
    const int rc = runServerTool({"--smartlink-login", email}, (password + "\n").toUtf8(), &out);
    updateSmartLinkStatus();
    if (rc == 0) {
        fillSmartLinkRadios(out);
        appendLauncherLine("Signed in to SmartLink.");
    } else {
        const QString why = out.section("Sign-in failed:", 1).section('\n', 0, 0).trimmed();
        QMessageBox::warning(this, "SmartLink", why.isEmpty() ? QStringLiteral("Sign-in failed.\n\n%1").arg(out.trimmed())
                                                             : QStringLiteral("Sign-in failed: %1").arg(why));
    }
}

void MainWindow::smartLinkRefresh()
{
    QString out;
    const int rc = runServerTool({"--smartlink-radios"}, QByteArray(), &out);
    updateSmartLinkStatus();
    if (rc == 0)
        fillSmartLinkRadios(out);
    else
        QMessageBox::warning(this, "SmartLink", out.trimmed().isEmpty() ? QStringLiteral("SmartLink did not answer.") : out.trimmed());
}

void MainWindow::smartLinkSignOut()
{
    runServerTool({"--smartlink-logout"}, QByteArray(), nullptr);
    updateSmartLinkStatus();
}

// --- Web users -------------------------------------------------------------

void MainWindow::refreshUsers()
{
    m_userList->clear();
    const QStringList names = webAuth::users();
    for (const QString &n : names) {
        auto *item = new QListWidgetItem(QStringLiteral("%1  \u2014  %2").arg(n, webAuth::role(n).toUpper()), m_userList);
        item->setData(Qt::UserRole, n);
    }
    m_userRoleButton->setEnabled(false);
    m_requestsSeen.clear();
    refreshRequests();
    m_loginLabel->setText(names.isEmpty()
        ? QStringLiteral("<b>Login is off:</b> anyone who can reach the web page can use the radio. "
                         "Add a user before forwarding the web port on your router.")
        : QStringLiteral("<b>Login is on:</b> the web page asks for one of these users. "
                         "Changes apply at once, also while the server runs."));
    m_userPasswdButton->setEnabled(false);
    m_userRemoveButton->setEnabled(false);
    refreshAccessTable();
}

bool MainWindow::askNewPassword(const QString &user, QString *password)
{
    bool ok = false;
    const QString a = QInputDialog::getText(this, "Web user", QStringLiteral("New password for %1 (8 characters or more):").arg(user),
                                            QLineEdit::Password, QString(), &ok);
    if (!ok) return false;
    if (a.size() < 8) {
        QMessageBox::warning(this, "Web user", "Use at least 8 characters.");
        return false;
    }
    const QString b = QInputDialog::getText(this, "Web user", "The same password again:", QLineEdit::Password, QString(), &ok);
    if (!ok) return false;
    if (a != b) {
        QMessageBox::warning(this, "Web user", "The passwords do not match.");
        return false;
    }
    *password = a;
    return true;
}

void MainWindow::addWebUser()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, "Web user", "User name (letters, digits, . _ -):",
                                               QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || name.isEmpty()) return;
    if (!webAuth::validUserName(name)) {
        QMessageBox::warning(this, "Web user", "Use 1-32 letters, digits, '.', '_' or '-'.");
        return;
    }
    if (webAuth::userExists(name)) {
        QMessageBox::warning(this, "Web user", QStringLiteral("%1 already exists.").arg(name));
        return;
    }
    QString pw;
    if (!askNewPassword(name, &pw)) return;
    if (!webAuth::setPassword(name, pw))
        QMessageBox::warning(this, "Web user", "Could not save the user.");
    else if (webAuth::users().size() > 1) {
        // The first user is the admin; later ones get a role (punch list 41).
        const QStringList roles = {"Operator", "Listener", "Admin"};
        bool ok = false;
        const QString r = QInputDialog::getItem(this, "Web user", QStringLiteral("Role for %1:").arg(name), roles, 0, false, &ok);
        webAuth::setRole(name, ok ? r.toLower() : QStringLiteral("listener"));
    }
    refreshUsers();
}

void MainWindow::setWebUserRole()
{
    if (!m_userList->currentItem()) return;
    const QString name = m_userList->currentItem()->data(Qt::UserRole).toString();
    const QStringList roles = {"Admin", "Operator", "Listener", "Suspended"};
    const QString cur = webAuth::role(name);
    int at = 0;
    for (int i = 0; i < roles.size(); ++i) if (roles[i].toLower() == cur) at = i;
    bool ok = false;
    const QString r = QInputDialog::getItem(this, "Web user", QStringLiteral("Role for %1:").arg(name), roles, at, false, &ok).toLower();
    if (!ok || r == cur) return;
    if (cur == QLatin1String("admin") && webAuth::adminCount() <= 1) {
        QMessageBox::warning(this, "Web user", "This is the only admin. Make someone else admin first.");
        return;
    }
    if (!webAuth::setRole(name, r))
        QMessageBox::warning(this, "Web user", "Could not save the role.");
    else
        QMessageBox::information(this, "Web user", QStringLiteral("%1 is now %2. Browsers already open get it at their next "
                                                                  "sign-in (FUNC > USERS on the page applies it at once).").arg(name, r));
    refreshUsers();
}

void MainWindow::refreshRequests()
{
    if (!m_requestList) return;
    const QJsonArray reqs = webAuth::requests();
    const QString seen = QString::fromUtf8(QJsonDocument(reqs).toJson(QJsonDocument::Compact));
    if (seen == m_requestsSeen) return;
    m_requestsSeen = seen;
    m_requestList->clear();
    for (const QJsonValue &v : reqs) {
        const QJsonObject r = v.toObject();
        const QJsonObject lk = r.value("lookup").toObject();
        QString text = r.value("call").toString() + "  \u2014  " + r.value("name").toString();
        if (!r.value("email").toString().isEmpty()) text += "  <" + r.value("email").toString() + ">";
        if (lk.isEmpty()) text += "\n  Lookup pending";
        else if (lk.value("found").toBool()) {
            text += "\n  " + lk.value("source").toString() + ": " + lk.value("name").toString();
            if (!lk.value("qual").toString().isEmpty()) text += ", " + lk.value("qual").toString()
                + (lk.value("source").toString() == "ISED" ? (lk.value("hf").toBool() ? " (HF)" : " (no HF)") : QString());
            if (!lk.value("class").toString().isEmpty()) text += ", class " + lk.value("class").toString();
            const QString where = QStringList({lk.value("city").toString(), lk.value("region").toString(),
                                               lk.value("country").toString()}).filter(QRegularExpression("\\S")).join(", ");
            if (!where.isEmpty()) text += " (" + where + ")";
        } else {
            text += "\n  " + (lk.value("source").toString().isEmpty() ? QString() : lk.value("source").toString() + ": ")
                  + (lk.value("error").toString().isEmpty() ? QStringLiteral("not found") : lk.value("error").toString());
        }
        if (!r.value("note").toString().isEmpty()) text += "\n  \u201c" + r.value("note").toString() + "\u201d";
        auto *item = new QListWidgetItem(text, m_requestList);
        item->setData(Qt::UserRole, r.value("call").toString());
    }
    m_requestLabel->setText(reqs.isEmpty()
        ? QStringLiteral("<b>Access requests:</b> none waiting. Turn on \"Request access\" on the Server tab to let hams ask.")
        : QStringLiteral("<b>Access requests:</b> %1 waiting. Approved users sign in with their callsign and the password they chose.")
              .arg(reqs.size()));
    m_reqListenerButton->setEnabled(false);
    m_reqOperatorButton->setEnabled(false);
    m_reqRejectButton->setEnabled(false);
    if (!reqs.isEmpty()) m_tabs->setTabText(2, QStringLiteral("Web users (%1)").arg(reqs.size()));
    else m_tabs->setTabText(2, "Web users");
}

void MainWindow::decideRequest(const QString &role)
{
    if (!m_requestList->currentItem()) return;
    const QString call = m_requestList->currentItem()->data(Qt::UserRole).toString();
    const bool ok = role.isEmpty() ? webAuth::rejectRequest(call) : webAuth::approveRequest(call, role);
    if (!ok) QMessageBox::warning(this, "Access request", QStringLiteral("Could not update the request from %1.").arg(call));
    refreshUsers();
}

void MainWindow::changeWebPassword()
{
    if (!m_userList->currentItem()) return;
    const QString name = m_userList->currentItem()->data(Qt::UserRole).toString();
    QString pw;
    if (askNewPassword(name, &pw) && !webAuth::setPassword(name, pw))
        QMessageBox::warning(this, "Web user", "Could not save the password.");
    refreshUsers();
}

void MainWindow::removeWebUser()
{
    if (!m_userList->currentItem()) return;
    const QString name = m_userList->currentItem()->data(Qt::UserRole).toString();
    const bool last = webAuth::users().size() == 1;
    if (QMessageBox::question(this, "Web user",
            last ? QStringLiteral("Remove %1? It is the last user: login turns off and anyone who can reach "
                                  "the page can use the radio.").arg(name)
                 : QStringLiteral("Remove %1? Their browsers are signed out.").arg(name)) != QMessageBox::Yes)
        return;
    webAuth::removeUser(name);
    refreshUsers();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    // A close request that arrives while one of our dialogs is modal (UI
    // Automation can deliver one) must not quit() out from under the
    // dialog's event loop: the window would stay blocked behind a modality
    // that no longer has a dialog.
    if (QApplication::activeModalWidget()) {
        event->ignore();
        return;
    }
    if (m_server.state() == ServerProcess::Stopped) {
        applyFormToConfig();
        saveConfig();
        event->accept();
        qApp->quit();
        return;
    }

    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle("FlexWeb");
    box.setText("FlexWeb is running.");
    box.setInformativeText("Stop the server and quit, or keep it running from the tray?");
    QPushButton *stopButton = box.addButton("Stop and quit", QMessageBox::AcceptRole);
    QPushButton *trayButton = m_tray ? box.addButton("Keep running in tray", QMessageBox::ActionRole) : nullptr;
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(trayButton ? trayButton : stopButton);
    box.exec();

    event->ignore();
    if (box.clickedButton() == stopButton)
        quitAfterStop();
    else if (trayButton && box.clickedButton() == trayButton)
        hide();
}
