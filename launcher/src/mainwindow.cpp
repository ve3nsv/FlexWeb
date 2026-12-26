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

    // Rig connection. Kept to four rows: on a 200 % display a 1080p screen
    // is only 540 logical pixels tall, and the log pane must still fit.
    m_rigGroup = new QGroupBox("Rig connection", central);
    auto *rig = new QGridLayout(m_rigGroup);
    rig->setContentsMargins(8, 4, 8, 6);
    rig->setVerticalSpacing(4);
    rig->setColumnStretch(2, 3);
    rig->setColumnStretch(4, 1);
    rig->setColumnStretch(6, 1);

    m_usbRadio = new QRadioButton("USB", m_rigGroup);
    m_lanRadio = new QRadioButton("LAN", m_rigGroup);
    m_usbRadio->setChecked(true);

    m_serialCombo = new RefreshingComboBox(m_rigGroup);
    m_serialCombo->setToolTip("Auto looks for an Icom by its USB serial number, as FlexWeb does on its own.");
    m_manufacturerCombo = new QComboBox(m_rigGroup);
    m_manufacturerCombo->addItem("Icom", int(LaunchConfig::Icom));
    m_manufacturerCombo->addItem("Kenwood", int(LaunchConfig::Kenwood));
    m_manufacturerCombo->addItem("Yaesu", int(LaunchConfig::Yaesu));
    m_civEdit = new QLineEdit(m_rigGroup);
    m_civEdit->setPlaceholderText("auto");
    m_civEdit->setToolTip("CI-V address, hex or decimal (0x94 or 148 for an IC-7300). Leave empty to use the rig file's address.");
    m_civEdit->setMaximumWidth(110);
    m_audioCombo = new RefreshingComboBox(m_rigGroup);
    m_audioCombo->setToolTip("The rig's USB audio input. Default picks a USB Audio CODEC device when there is one.");

    m_lanHostEdit = new QLineEdit(m_rigGroup);
    m_lanHostEdit->setPlaceholderText("192.168.1.50 or hostname");
    m_lanUserEdit = new QLineEdit(m_rigGroup);
    m_lanPassEdit = new QLineEdit(m_rigGroup);
    m_lanPassEdit->setEchoMode(QLineEdit::Password);
    m_lanRadioEdit = new QLineEdit(m_rigGroup);
    m_lanRadioEdit->setPlaceholderText("first");
    m_lanRadioEdit->setToolTip("A server with several radios (an RS-BA1 or wfview server with an IC-7300 and an IC-9700): "
                               "part of the radio's name, or its number from 1. Empty uses the first; the log lists them.");
    m_lanBufferSpin = new QSpinBox(m_rigGroup);
    m_lanBufferSpin->setRange(0, 1000);
    m_lanBufferSpin->setSingleStep(50);
    m_lanBufferSpin->setSuffix(" ms");
    m_lanBufferSpin->setSpecialValueText("default (150 ms)");
    m_lanBufferSpin->setToolTip("Audio buffer on the link to the radio or RS-BA1 server. 150 ms suits a LAN; "
                                "across the internet (Tailscale, port forwarding) 300 ms or more stops dropouts.");
    m_multiRadioCheck = new QCheckBox("RADIO menu: offer the FlexRadio and the Icom LAN radios on the page, one at a time", m_rigGroup);
    m_multiRadioCheck->setToolTip("One server for all of them: the page's RADIO menu switches between the Flex "
                                  "(the FlexRadio / SmartLink settings) and each Icom LAN radio (the Radio field, "
                                  "e.g. \"IC-7300, IC-9700\" for an RS-BA1 server with both). No radio is connected "
                                  "until a browser opens the page. Each kind keeps its own amplifier and name.");
    m_noAutoConnectCheck = new QCheckBox("Don't connect to the rig at start (use Reconnect in the web UI)", m_rigGroup);

    auto *serialLabel = new QLabel("Serial port", m_rigGroup);
    auto *manufacturerLabel = new QLabel("Manufacturer", m_rigGroup);
    auto *civLabel = new QLabel("CI-V address", m_rigGroup);
    auto *audioLabel = new QLabel("Audio device", m_rigGroup);
    auto *hostLabel = new QLabel("Address", m_rigGroup);
    auto *userLabel = new QLabel("User name", m_rigGroup);
    auto *passLabel = new QLabel("Password", m_rigGroup);
    auto *lanRadioLabel = new QLabel("Radio", m_rigGroup);
    auto *lanBufferLabel = new QLabel("Audio buffer", m_rigGroup);

    int row = 0;
    rig->addWidget(m_usbRadio, row, 0);
    rig->addWidget(serialLabel, row, 1);
    rig->addWidget(m_serialCombo, row, 2);
    rig->addWidget(manufacturerLabel, row, 3);
    rig->addWidget(m_manufacturerCombo, row, 4);
    rig->addWidget(civLabel, row, 5);
    rig->addWidget(m_civEdit, row, 6);
    ++row;
    rig->addWidget(audioLabel, row, 1);
    rig->addWidget(m_audioCombo, row, 2, 1, 5);
    ++row;
    rig->addWidget(m_lanRadio, row, 0);
    rig->addWidget(hostLabel, row, 1);
    rig->addWidget(m_lanHostEdit, row, 2);
    rig->addWidget(userLabel, row, 3);
    rig->addWidget(m_lanUserEdit, row, 4);
    rig->addWidget(passLabel, row, 5);
    rig->addWidget(m_lanPassEdit, row, 6);
    ++row;
    rig->addWidget(lanRadioLabel, row, 1);
    rig->addWidget(m_lanRadioEdit, row, 2);
    rig->addWidget(lanBufferLabel, row, 3);
    rig->addWidget(m_lanBufferSpin, row, 4);
    ++row;
    rig->addWidget(m_noAutoConnectCheck, row, 1, 1, 6);
    ++row;
    rig->addWidget(m_multiRadioCheck, row, 0, 1, 5);
    m_extraRadiosButton = new QPushButton("More radios…", m_rigGroup);
    rig->addWidget(m_extraRadiosButton, row, 5, 1, 2);
    connect(m_extraRadiosButton, &QPushButton::clicked, this, [this]() { editExtraRadios(); });

    // FlexRadio on the LAN.
    m_flexRadio = new QRadioButton("FlexRadio", m_rigGroup);
    m_flexRadio->setToolTip("A FLEX-6000 / 8000 / Aurora on this network.");
    auto *flexHostLabel = new QLabel("Address", m_rigGroup);
    m_flexHostEdit = new QLineEdit(m_rigGroup);
    m_flexHostEdit->setPlaceholderText("auto (find it on the network) or its IP address");
    auto *flexAudioLabel = new QLabel("RX audio", m_rigGroup);
    m_flexAudioCombo = new QComboBox(m_rigGroup);
    m_flexAudioCombo->addItem("Auto", "auto");
    m_flexAudioCombo->addItem("Opus (~50 kbit/s)", "opus");
    m_flexAudioCombo->addItem("Uncompressed (~1.5 Mbit/s)", "none");
    m_flexAudioCombo->setToolTip("Receive audio from the radio. Auto: uncompressed on the LAN, Opus over SmartLink.");
    ++row;
    rig->addWidget(m_flexRadio, row, 0);
    rig->addWidget(flexHostLabel, row, 1);
    rig->addWidget(m_flexHostEdit, row, 2);
    rig->addWidget(flexAudioLabel, row, 3);
    rig->addWidget(m_flexAudioCombo, row, 4, 1, 3);

    // FlexRadio through SmartLink.
    m_smartRadio = new QRadioButton("SmartLink", m_rigGroup);
    m_smartRadio->setToolTip("A FlexRadio somewhere else, through FlexRadio's SmartLink service.");
    auto *smartLabel = new QLabel("Radio", m_rigGroup);
    m_smartRadioCombo = new QComboBox(m_rigGroup);
    m_smartRadioCombo->setEditable(true);
    m_smartRadioCombo->setToolTip("The radio's serial number or name, or auto for the only radio on the account.");
    m_smartSignInButton = new QPushButton("Sign in…", m_rigGroup);
    m_smartRefreshButton = new QPushButton("Refresh", m_rigGroup);
    m_smartSignOutButton = new QPushButton("Sign out", m_rigGroup);
    m_smartStatusLabel = new QLabel(m_rigGroup);
    auto *smartButtons = new QHBoxLayout;
    smartButtons->addWidget(m_smartSignInButton);
    smartButtons->addWidget(m_smartRefreshButton);
    smartButtons->addWidget(m_smartSignOutButton);
    smartButtons->addWidget(m_smartStatusLabel, 1);
    ++row;
    rig->addWidget(m_smartRadio, row, 0);
    rig->addWidget(smartLabel, row, 1);
    rig->addWidget(m_smartRadioCombo, row, 2);
    rig->addLayout(smartButtons, row, 3, 1, 4);

    // Station options for network rigs.
    auto *ampLabel = new QLabel("Amplifier", m_rigGroup);
    m_ampEdit = new QLineEdit(m_rigGroup);
    m_ampEdit->setPlaceholderText("RF-KIT RF2K-S address (optional)");
    m_ampEdit->setToolTip("The amplifier's address on this network (--rfkit). Shown under FUNC > AMP.");
    auto *onDemandLabel = new QLabel("On demand", m_rigGroup);
    m_onDemandSpin = new QSpinBox(m_rigGroup);
    m_onDemandSpin->setRange(0, 3600);
    m_onDemandSpin->setSuffix(" s");
    m_onDemandSpin->setSpecialValueText("off");
    m_onDemandSpin->setToolTip("Connect to the radio only while a browser has the page open, and let it go this many "
                               "seconds after the last one closes, so other programs can use it. Off = stay connected.");
    ++row;
    rig->addWidget(ampLabel, row, 1);
    rig->addWidget(m_ampEdit, row, 2);
    rig->addWidget(onDemandLabel, row, 5);
    rig->addWidget(m_onDemandSpin, row, 6);
    m_ampRadioLabel = new QLabel("Belongs to", m_rigGroup);
    m_ampRadioCombo = new QComboBox(m_rigGroup);
    m_ampRadioCombo->setToolTip("The radio the amplifier is wired to. The page shows it only with that radio.");
    rig->addWidget(m_ampRadioLabel, row, 3);
    rig->addWidget(m_ampRadioCombo, row, 4);

    // MFJ-998 IntelliTuner on a COM port (--mfj998): the TUNER panel.
    auto *tunerLabel = new QLabel("Tuner", m_rigGroup);
    m_tunerEdit = new QLineEdit(m_rigGroup);
    m_tunerEdit->setPlaceholderText("MFJ-998 COM port, e.g. COM12 (optional)");
    m_tunerEdit->setToolTip("The MFJ-998 IntelliTuner's serial port (--mfj998). Shown as the TUNER panel under the amplifier: "
                            "power, SWR, tune results, L, C and antenna.");
    m_tunerTuneCheck = new QCheckBox("TUNE button", m_rigGroup);
    m_tunerTuneCheck->setToolTip("Lets the page start a tune on the carrier being sent (--mfj998-tune).");
    m_tunerControlCheck = new QCheckBox("Controls", m_rigGroup);
    m_tunerControlCheck->setToolTip("Set L / C, C up / down, antenna, amp relay, tuning mode and store memory from the page "
                                    "(--mfj998-control). Refused while transmitting or with RF on the line.");
    auto *tunerChecks = new QHBoxLayout;
    tunerChecks->addWidget(m_tunerTuneCheck);
    tunerChecks->addWidget(m_tunerControlCheck);
    tunerChecks->addStretch(1);
    ++row;
    rig->addWidget(tunerLabel, row, 1);
    rig->addWidget(m_tunerEdit, row, 2);
    rig->addLayout(tunerChecks, row, 5, 1, 2);
    m_tunerRadioLabel = new QLabel("Belongs to", m_rigGroup);
    m_tunerRadioCombo = new QComboBox(m_rigGroup);
    m_tunerRadioCombo->setToolTip("The radio the tuner is wired to. The page shows it only with that radio.");
    rig->addWidget(m_tunerRadioLabel, row, 3);
    rig->addWidget(m_tunerRadioCombo, row, 4);

    auto *transportGroup = new QButtonGroup(m_rigGroup);
    for (QRadioButton *b : {m_usbRadio, m_lanRadio, m_flexRadio, m_smartRadio})
        transportGroup->addButton(b);

    m_usbWidgets = {serialLabel, m_serialCombo, manufacturerLabel, m_manufacturerCombo,
                    civLabel, m_civEdit, audioLabel, m_audioCombo};
    m_lanWidgets = {hostLabel, m_lanHostEdit, userLabel, m_lanUserEdit,
                    passLabel, m_lanPassEdit, lanRadioLabel, m_lanRadioEdit, lanBufferLabel, m_lanBufferSpin, m_noAutoConnectCheck};
    m_flexWidgets = {flexHostLabel, m_flexHostEdit};
    m_flexAudioWidgets = {flexAudioLabel, m_flexAudioCombo};
    m_smartWidgets = {smartLabel, m_smartRadioCombo};
    m_networkWidgets = {onDemandLabel, m_onDemandSpin};
    m_rigGroup->setTitle(QString());
    m_rigGroup->setFlat(true);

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
    m_nameEdit = new QLineEdit(m_serverGroup);
    m_nameEdit->setPlaceholderText("rig model");
    m_nameEdit->setToolTip("Shown in the web UI top bar and browser tab instead of the rig model (-n).");
    m_settingsEdit = new QLineEdit(m_serverGroup);
    m_settingsEdit->setPlaceholderText("default location");
    m_settingsEdit->setToolTip("Optional: FlexWeb's own settings file (-s). Leave empty to keep using its default location.");
    m_browseButton = new QPushButton("Browse…", m_serverGroup);
    m_extraEdit = new QLineEdit(m_serverGroup);
    m_extraEdit->setPlaceholderText("anything else from wfweb --help (FlexWeb's server), e.g. --rigctld-port 4532");
    m_startOnOpenCheck = new QCheckBox("Start the server when the launcher opens", m_serverGroup);
    m_openBrowserCheck = new QCheckBox("Open the browser once it is up", m_serverGroup);
    m_autostartCheck = new QCheckBox("Start the launcher with Windows, in the tray", m_serverGroup);

    row = 0;
    srv->addWidget(new QLabel("Web port", m_serverGroup), row, 0);
    srv->addWidget(m_portSpin, row, 1, Qt::AlignLeft);
    srv->addWidget(new QLabel("Name tag", m_serverGroup), row, 2);
    srv->addWidget(m_nameEdit, row, 3);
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
    users->addWidget(m_loginLabel, 0, 0, 1, 2);
    users->addWidget(m_userList, 1, 0);
    users->addLayout(userButtons, 1, 1);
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
    users->addWidget(m_requestList, 3, 0);
    users->addLayout(reqButtons, 3, 1);
    {
        auto *t = new QTimer(this);
        t->setInterval(10000);
        connect(t, &QTimer::timeout, this, &MainWindow::refreshRequests);
        t->start();
    }

    m_tabs = new QTabWidget(central);
    m_tabs->addTab(m_rigGroup, "Radio");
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
    // Long device names must not dictate the window's minimum width.
    for (QComboBox *combo : {static_cast<QComboBox *>(m_serialCombo), static_cast<QComboBox *>(m_audioCombo)}) {
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(18);
    }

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

    for (QRadioButton *b : {m_usbRadio, m_lanRadio, m_flexRadio, m_smartRadio})
        connect(b, &QRadioButton::toggled, this, [this](bool) { swapPerRadioFields(); updateTransportWidgets(); });
    connect(m_multiRadioCheck, &QCheckBox::toggled, this, [this](bool) { swapPerRadioFields(); updateTransportWidgets(); });
    for (QLineEdit *e : {m_lanHostEdit, m_lanRadioEdit, m_nameEdit})
        connect(e, &QLineEdit::textChanged, this, [this]() { fillOwnerCombos(); });
    connect(m_smartSignInButton, &QPushButton::clicked, this, &MainWindow::smartLinkSignIn);
    connect(m_smartRefreshButton, &QPushButton::clicked, this, &MainWindow::smartLinkRefresh);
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
    connect(m_serialCombo, &RefreshingComboBox::aboutToShowPopup, this, &MainWindow::refreshSerialPorts);
    connect(m_audioCombo, &RefreshingComboBox::aboutToShowPopup, this, &MainWindow::refreshAudioDevices);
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
}

void MainWindow::applyConfigToForm()
{
    switch (m_cfg.transport) {
    case LaunchConfig::Lan:       m_lanRadio->setChecked(true); break;
    case LaunchConfig::FlexLan:   m_flexRadio->setChecked(true); break;
    case LaunchConfig::SmartLink: m_smartRadio->setChecked(true); break;
    default:                      m_usbRadio->setChecked(true); break;
    }
    m_flexHostEdit->setText(m_cfg.flexHost);
    m_flexAudioCombo->setCurrentIndex(qMax(0, m_flexAudioCombo->findData(m_cfg.flexAudio)));
    m_smartRadioCombo->clear();
    m_smartRadioCombo->addItem("auto", "auto");
    if (m_cfg.smartLinkRadio != "auto" && !m_cfg.smartLinkRadio.isEmpty())
        m_smartRadioCombo->addItem(m_cfg.smartLinkRadio, m_cfg.smartLinkRadio);
    m_smartRadioCombo->setCurrentIndex(qMax(0, m_smartRadioCombo->findData(m_cfg.smartLinkRadio)));
    m_shownGroup = LaunchConfig::groupOf(m_cfg.transport);
    m_shownAmpGroup = m_cfg.multiRadio ? int(LaunchConfig::GroupFlex) : m_shownGroup;
    m_ampEdit->setText(m_cfg.ampHosts[m_shownAmpGroup]);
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
    refreshSerialPorts();
    selectByData(m_serialCombo, m_cfg.serialPort, "%1 (not present)");
    m_manufacturerCombo->setCurrentIndex(qMax(0, m_manufacturerCombo->findData(int(m_cfg.manufacturer))));
    m_civEdit->setText(m_cfg.civAddress);
    refreshAudioDevices();
    selectByData(m_audioCombo, m_cfg.audioDevice, "%1 (not present)");
    m_lanHostEdit->setText(m_cfg.lanHost);
    m_lanUserEdit->setText(m_cfg.lanUser);
    m_lanPassEdit->setText(m_cfg.lanPassword);
    m_lanRadioEdit->setText(m_cfg.lanRadio);
    m_lanBufferSpin->setValue(m_cfg.lanBufferMs);
    m_multiRadioCheck->setChecked(m_cfg.multiRadio);
    m_noAutoConnectCheck->setChecked(m_cfg.noAutoConnect);
    m_portSpin->setValue(m_cfg.webPort);
    m_nameEdit->setText(m_cfg.nameTag());
    m_settingsEdit->setText(m_cfg.settingsFile);
    m_extraEdit->setText(m_cfg.extraArguments);
    m_startOnOpenCheck->setChecked(m_cfg.startServerOnOpen);
    m_openBrowserCheck->setChecked(m_cfg.openBrowserOnStart);
    m_autostartCheck->setChecked(autostartEnabled());
    m_ampRadioCombo->clear();
    m_tunerRadioCombo->clear();
    fillOwnerCombos();
    updateExtraRadiosButton();
    // Apply the per-transport enabling for the initial state too.
    updateTransportWidgets();
}

void MainWindow::applyFormToConfig()
{
    m_cfg.transport = m_lanRadio->isChecked() ? LaunchConfig::Lan
                    : m_flexRadio->isChecked() ? LaunchConfig::FlexLan
                    : m_smartRadio->isChecked() ? LaunchConfig::SmartLink
                    : LaunchConfig::Usb;
    m_cfg.flexHost = m_flexHostEdit->text().trimmed();
    if (m_cfg.flexHost.isEmpty()) m_cfg.flexHost = "auto";
    m_cfg.flexAudio = m_flexAudioCombo->currentData().toString();
    {
        // The combo shows "Name (serial)" for listed radios; typed text is used as is.
        const int i = m_smartRadioCombo->currentIndex();
        const QString typed = m_smartRadioCombo->currentText().trimmed();
        m_cfg.smartLinkRadio = (i >= 0 && m_smartRadioCombo->itemText(i) == m_smartRadioCombo->currentText())
            ? m_smartRadioCombo->itemData(i).toString() : typed;
        if (m_cfg.smartLinkRadio.isEmpty()) m_cfg.smartLinkRadio = "auto";
    }
    m_cfg.ampHosts[m_shownAmpGroup] = m_ampEdit->text().trimmed();
    m_cfg.ampRadio = m_ampRadioCombo->currentData().toString();
    m_cfg.tunerRadio = m_tunerRadioCombo->currentData().toString();
    m_cfg.tunerPort = m_tunerEdit->text().trimmed();
    m_cfg.tunerTune = m_tunerTuneCheck->isChecked();
    m_cfg.tunerControl = m_tunerControlCheck->isChecked();
    m_cfg.onDemandSeconds = m_onDemandSpin->value();
    m_cfg.restLan = m_restLanCheck->isChecked();
    m_cfg.guestView = m_guestViewCheck->isChecked();
    m_cfg.guestTune = m_guestTuneCheck->isChecked();
    m_cfg.allowRequests = m_allowRequestsCheck->isChecked();
    m_cfg.ntfyTopic = m_ntfyTopicEdit->text().trimmed();
    m_cfg.serialPort = m_serialCombo->currentData().toString();
    m_cfg.manufacturer = LaunchConfig::Manufacturer(m_manufacturerCombo->currentData().toInt());
    m_cfg.civAddress = m_civEdit->text().trimmed();
    m_cfg.audioDevice = m_audioCombo->currentData().toString();
    m_cfg.lanHost = m_lanHostEdit->text().trimmed();
    m_cfg.lanUser = m_lanUserEdit->text();
    m_cfg.lanPassword = m_lanPassEdit->text();
    m_cfg.lanRadio = m_lanRadioEdit->text();
    m_cfg.lanBufferMs = m_lanBufferSpin->value();
    m_cfg.multiRadio = m_multiRadioCheck->isChecked();
    m_cfg.noAutoConnect = m_noAutoConnectCheck->isChecked();
    m_cfg.webPort = m_portSpin->value();
    m_cfg.setNameTag(m_nameEdit->text().trimmed());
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

void MainWindow::refreshSerialPorts()
{
    const QString current = m_serialCombo->currentData().toString();
    m_serialCombo->clear();
    m_serialCombo->addItem("Auto (first Icom found)", QString());
    for (const QSerialPortInfo &info : QSerialPortInfo::availablePorts()) {
        QString label = info.portName();
        if (!info.description().isEmpty())
            label += QStringLiteral(" — ") + info.description();
        if (!info.serialNumber().isEmpty())
            label += QStringLiteral(" (%1)").arg(info.serialNumber());
        m_serialCombo->addItem(label, info.portName());
    }
    selectByData(m_serialCombo, current, "%1 (not present)");
}

void MainWindow::refreshAudioDevices()
{
    const QString current = m_audioCombo->currentData().toString();
    m_audioCombo->clear();
    m_audioCombo->addItem("Default (USB Audio CODEC when present)", QString());
    QStringList seen;
    // The same list the server prints for --audio-device list.
    for (const QAudioDeviceInfo &device : QAudioDeviceInfo::availableDevices(QAudio::AudioInput)) {
        const QString name = device.deviceName();
        if (name.isEmpty() || seen.contains(name))
            continue;
        seen << name;
        m_audioCombo->addItem(name, name);
    }
    selectByData(m_audioCombo, current, "%1 (not present)");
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

    if (m_cfg.transport == LaunchConfig::Lan && m_cfg.lanHost.isEmpty()) {
        showAndRaise();
        QMessageBox::warning(this, "FlexWeb", "Enter the radio's LAN address first.");
        return;
    }
    if (m_cfg.transport == LaunchConfig::SmartLink && !QSettings("wfweb", "smartlink").contains("refreshToken")) {
        showAndRaise();
        QMessageBox::warning(this, "FlexWeb", "Sign in to SmartLink first (Radio tab, Sign in…).");
        return;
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
    case ServerProcess::Stopped:
        break;
    }
    updateButtons();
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
void MainWindow::swapPerRadioFields()
{
    const LaunchConfig::Transport t = m_lanRadio->isChecked() ? LaunchConfig::Lan
        : m_flexRadio->isChecked() ? LaunchConfig::FlexLan
        : m_smartRadio->isChecked() ? LaunchConfig::SmartLink : LaunchConfig::Usb;
    const int g = LaunchConfig::groupOf(t);
    if (m_shownGroup < 0) return;
    // With the RADIO menu the field is the station's amplifier (kept as the
    // Flex's), whatever kind of radio is picked above it.
    const int ag = m_multiRadioCheck->isChecked() ? int(LaunchConfig::GroupFlex) : g;
    if (ag != m_shownAmpGroup) {
        m_cfg.ampHosts[m_shownAmpGroup] = m_ampEdit->text().trimmed();
        m_shownAmpGroup = ag;
        m_ampEdit->setText(m_cfg.ampHosts[ag]);
    }
    if (g == m_shownGroup) return;
    m_cfg.nameTags[m_shownGroup] = m_nameEdit->text().trimmed();
    m_shownGroup = g;
    m_nameEdit->setText(m_cfg.nameTags[g]);
}

// The radios of the RADIO menu as they are typed now; the choice is kept, and
// one that is gone from the list goes back to the Flex.
void MainWindow::fillOwnerCombos()
{
    LaunchConfig c = m_cfg;
    c.lanHost = m_lanHostEdit->text();
    c.lanRadio = m_lanRadioEdit->text();
    if (m_shownGroup >= 0) c.nameTags[m_shownGroup] = m_nameEdit->text();
    const QStringList icoms = c.radioMenuNames();
    auto fill = [&](QComboBox *box, const QString &saved) {
        const QString keep = box->count() ? box->currentData().toString() : saved;
        box->clear();
        box->addItem(c.flexRadioName(), QString());
        for (const QString &n : icoms) box->addItem(n, n);
        if (!icoms.isEmpty()) box->addItem("All radios", "*");
        box->setCurrentIndex(qMax(0, box->findData(keep)));
    };
    fill(m_ampRadioCombo, m_cfg.ampRadio);
    fill(m_tunerRadioCombo, m_cfg.tunerRadio);
}

void MainWindow::updateExtraRadiosButton()
{
    const int n = m_cfg.usableExtraRadios().size();
    m_extraRadiosButton->setText(n ? QStringLiteral("More radios (%1)…").arg(n) : QStringLiteral("More radios…"));
}

// One more radio for the RADIO menu: a FlexRadio by address or through
// SmartLink, or an Icom on the network.
bool MainWindow::editExtraRadio(LaunchConfig::ExtraRadio *r, const QStringList &taken)
{
    QDialog d(this);
    d.setWindowTitle("Radio");
    auto *form = new QFormLayout(&d);
    auto *name = new QLineEdit(r->name, &d);
    name->setPlaceholderText("what the RADIO menu calls it");
    auto *kind = new QComboBox(&d);
    kind->addItem("FlexRadio on my network", "flex");
    kind->addItem("FlexRadio somewhere else (SmartLink)", "smartlink");
    kind->addItem("Icom on the network", "icomlan");
    kind->setCurrentIndex(qMax(0, kind->findData(r->type)));
    auto *host = new QLineEdit(r->type == "smartlink" ? QString() : r->host, &d);
    host->setPlaceholderText("192.168.1.50 or hostname");
    // The radios of the signed-in SmartLink account, as listed on the main form.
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
    // The radios SmartLink lists for the signed-in account.
    auto fillSmart = [=](const QString &keep) {
        smart->clear();
        for (int i = 0; i < m_smartRadioCombo->count(); ++i)
            if (m_smartRadioCombo->itemData(i).toString() != "auto") {
                smart->addItem(m_smartRadioCombo->itemText(i), m_smartRadioCombo->itemData(i));
                smart->setItemData(smart->count() - 1, m_smartRadioCombo->itemData(i, Qt::UserRole + 1), Qt::UserRole + 1);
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
    fillSmart(r->type == "smartlink" ? r->host : QString());
    connect(smartFind, &QPushButton::clicked, &d, [=]() {
        const QString keep = smart->currentIndex() >= 0 ? smart->currentData().toString() : smart->currentText().trimmed();
        if (QSettings("wfweb", "smartlink").contains("refreshToken")) smartLinkRefresh(); else smartLinkSignIn(false);
        fillSmart(keep);
    });
    // The radio's own name is a good name for the menu.
    auto nameFromRadio = [=]() {
        const int i = smart->currentIndex();
        if (kind->currentData().toString() != "smartlink" || i < 0 || smart->itemText(i) != smart->currentText()) return;
        if (name->text().trimmed().isEmpty() || !name->isModified()) {
            name->setText(smart->itemData(i, Qt::UserRole + 1).toString());
            name->setModified(false);
        }
    };
    connect(smart, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [=](int) { nameFromRadio(); });
    auto *user = new QLineEdit(r->user, &d);
    auto *pass = new QLineEdit(r->pass, &d);
    pass->setEchoMode(QLineEdit::Password);
    auto *which = new QLineEdit(r->radio, &d);
    which->setPlaceholderText("first");
    auto *buffer = new QSpinBox(&d);
    buffer->setRange(0, 1000);
    buffer->setSingleStep(50);
    buffer->setSuffix(" ms");
    buffer->setSpecialValueText("default (150 ms)");
    buffer->setValue(r->bufferMs);
    form->addRow("Where is it?", kind);
    form->addRow("IP address", host);
    form->addRow("Radio", smartRow);
    form->addRow(QString(), smartNote);
    form->addRow("Name in the menu", name);
    form->addRow("User name", user);
    form->addRow("Password", pass);
    form->addRow("Radio on that server", which);
    form->addRow("Audio buffer", buffer);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    form->addRow(buttons);
    auto show = [=]() {
        const QString t = kind->currentData().toString();
        auto row = [form](QWidget *w, bool on) { w->setVisible(on); if (QWidget *l = form->labelForField(w)) l->setVisible(on); };
        row(host, t != "smartlink");
        row(smartRow, t == "smartlink");
        smartNote->setVisible(t == "smartlink");
        if (t == "smartlink") nameFromRadio();
        for (QWidget *w : std::initializer_list<QWidget *>{user, pass, which, buffer}) row(w, t == "icomlan");
        host->setPlaceholderText(t == "flex" ? "e.g. 192.168.1.60" : "192.168.1.50 or hostname");
    };
    connect(kind, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [&d, show](int) { show(); d.adjustSize(); });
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
        const char *why = n.isEmpty() ? "Give the radio a name."
            : taken.contains(n, Qt::CaseInsensitive) ? "Another radio already has that name."
            : h.isEmpty() ? (t == "smartlink" ? "Pick the radio from the list (Sign in… / Find radios fills it)." : "Type the radio's IP address.")
            : nullptr;
        if (why) { QMessageBox::warning(&d, "Radio", why); return; }
        r->name = n;
        r->type = t;
        r->host = h;
        r->user = t == "icomlan" ? user->text() : QString();
        r->pass = t == "icomlan" ? pass->text() : QString();
        r->radio = t == "icomlan" ? which->text().trimmed() : QString();
        r->bufferMs = t == "icomlan" ? buffer->value() : 0;
        d.accept();
    });
    return d.exec() == QDialog::Accepted;
}

void MainWindow::editExtraRadios()
{
    applyFormToConfig();                 // the names typed on the form count as taken
    QVector<LaunchConfig::ExtraRadio> list = m_cfg.extraRadios;
    QDialog d(this);
    d.setWindowTitle("More radios");
    auto *lay = new QVBoxLayout(&d);
    auto *note = new QLabel("Radios offered in the page's RADIO menu, besides the ones on the main form. One radio is used at a time.", &d);
    note->setWordWrap(true);
    lay->addWidget(note);
    auto *box = new QListWidget(&d);
    lay->addWidget(box);
    auto *row = new QHBoxLayout;
    auto *add = new QPushButton("Add…", &d);
    auto *edit = new QPushButton("Edit…", &d);
    auto *del = new QPushButton("Remove", &d);
    row->addWidget(add);
    row->addWidget(edit);
    row->addWidget(del);
    row->addStretch(1);
    lay->addLayout(row);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    lay->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    auto refill = [&]() {
        const int keep = box->currentRow();
        box->clear();
        for (const LaunchConfig::ExtraRadio &r : list)
            box->addItem(QStringLiteral("%1  -  %2  %3").arg(r.name, r.type == "smartlink" ? "SmartLink" : r.type == "icomlan" ? "Icom" : "FlexRadio", r.host));
        box->setCurrentRow(qBound(-1, keep, box->count() - 1));
        edit->setEnabled(box->currentRow() >= 0);
        del->setEnabled(box->currentRow() >= 0);
    };
    auto takenBut = [&](int skip) {
        QStringList t = m_cfg.icomRadioNames();
        t << m_cfg.flexRadioName();
        for (int i = 0; i < list.size(); ++i) if (i != skip) t << list.at(i).name;
        return t;
    };
    connect(box, &QListWidget::currentRowChanged, &d, [&](int r) { edit->setEnabled(r >= 0); del->setEnabled(r >= 0); });
    connect(add, &QPushButton::clicked, &d, [&]() {
        LaunchConfig::ExtraRadio r;
        if (!editExtraRadio(&r, takenBut(-1))) return;
        list << r;
        refill();
        box->setCurrentRow(list.size() - 1);
    });
    auto editRow = [&]() {
        const int i = box->currentRow();
        if (i < 0 || i >= list.size()) return;
        if (editExtraRadio(&list[i], takenBut(i))) refill();
    };
    connect(edit, &QPushButton::clicked, &d, editRow);
    connect(box, &QListWidget::itemDoubleClicked, &d, [&](QListWidgetItem *) { editRow(); });
    connect(del, &QPushButton::clicked, &d, [&]() {
        const int i = box->currentRow();
        if (i < 0 || i >= list.size()) return;
        list.remove(i);
        refill();
    });
    refill();
    if (d.exec() != QDialog::Accepted) return;
    m_cfg.extraRadios = list;
    // They are offered through the RADIO menu only.
    if (!list.isEmpty() && !m_multiRadioCheck->isChecked()) m_multiRadioCheck->setChecked(true);
    fillOwnerCombos();
    updateExtraRadiosButton();
    saveConfig();
    if (m_server.isRunning())
        appendLauncherLine("More radios: saved. Stop and start the server to use the new list.");
}

void MainWindow::updateTransportWidgets()
{
    const bool usb = m_usbRadio->isChecked();
    const bool lan = m_lanRadio->isChecked();
    const bool flex = m_flexRadio->isChecked();
    const bool smart = m_smartRadio->isChecked();
    // RADIO menu (punch list 73): the Flex's and the Icom LAN's settings both apply.
    const bool multi = m_multiRadioCheck && m_multiRadioCheck->isChecked();
    for (QWidget *w : m_usbWidgets) w->setEnabled(usb && !multi);
    for (QWidget *w : m_lanWidgets) w->setEnabled(lan || multi);
    for (QWidget *w : m_flexWidgets) w->setEnabled(flex || (multi && !smart));
    for (QWidget *w : m_flexAudioWidgets) w->setEnabled(flex || smart);
    for (QWidget *w : m_smartWidgets) w->setEnabled(smart);
    for (QWidget *w : m_networkWidgets) w->setEnabled(!usb || multi);
    for (QWidget *w : std::initializer_list<QWidget *>{m_ampRadioLabel, m_ampRadioCombo, m_tunerRadioLabel, m_tunerRadioCombo})
        w->setVisible(multi);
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
    const QString keep = m_smartRadioCombo->currentData().toString();
    m_smartRadioCombo->clear();
    m_smartRadioCombo->addItem("auto", "auto");
    for (const QString &line : output.split('\n')) {
        const auto m = re.match(line);
        if (m.hasMatch())
        {
            m_smartRadioCombo->addItem(QString("%1 %2 (%3, %4)").arg(m.captured(1), m.captured(2), m.captured(3), m.captured(4)),
                                       m.captured(3));
            m_smartRadioCombo->setItemData(m_smartRadioCombo->count() - 1, m.captured(2).isEmpty() ? m.captured(1) : m.captured(2),
                                           Qt::UserRole + 1);       // its name, for More radios
        }
    }
    int i = m_smartRadioCombo->findData(keep);
    if (i < 0 && m_smartRadioCombo->count() == 2) i = 1;   // the only radio
    m_smartRadioCombo->setCurrentIndex(qMax(0, i));
}

void MainWindow::updateSmartLinkStatus()
{
    QSettings s("wfweb", "smartlink");
    const bool signedIn = s.contains("refreshToken");
    const QString email = s.value("email").toString();
    m_smartStatusLabel->setText(signedIn ? QStringLiteral("Signed in%1").arg(email.isEmpty() ? QString() : " as " + email)
                                         : QStringLiteral("Not signed in"));
    m_smartRefreshButton->setEnabled(signedIn);
    m_smartSignOutButton->setEnabled(signedIn);
}

void MainWindow::smartLinkSignIn(bool select)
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
        // Not with the RADIO menu: there the choice above is how the first
        // Flex is reached, and signing in for another radio must not change it.
        if (select && !m_multiRadioCheck->isChecked()) m_smartRadio->setChecked(true);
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
