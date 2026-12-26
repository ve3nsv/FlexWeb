#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QComboBox>
#include <QJsonArray>
#include <QJsonObject>
#include <QVector>
#include <QMainWindow>
#include <QString>

#include "launchconfig.h"
#include "logparser.h"
#include "logtail.h"
#include "serverprocess.h"
#include "statuspoller.h"

class QAction;
class QCheckBox;
class QCloseEvent;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QSystemTrayIcon;
class QTabWidget;
class QListWidget;
class QTableWidget;
class QTableWidgetItem;
class QTreeWidget;

// A combo box that announces its popup, so the serial port and audio device
// lists are refreshed at the moment the user looks at them.
class RefreshingComboBox : public QComboBox
{
    Q_OBJECT
public:
    using QComboBox::QComboBox;
signals:
    void aboutToShowPopup();
protected:
    void showPopup() override;
};

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    // Also used by --start / --tray and by the tray menu.
    void startServer();
    void showAndRaise();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void buildUi();
    void buildTray();
    void loadConfig();
    void saveConfig();
    void applyConfigToForm();
    void applyFormToConfig();
    void refreshSerialPorts(QComboBox *combo);
    void refreshAudioDevices(QComboBox *combo);
    void selectByData(QComboBox *combo, const QString &data, const QString &missingLabel);
    void setFormEnabled(bool enabled);
    void updateButtons();

    void onStartStop();
    void stopServer();
    void quitAfterStop();
    void openBrowser();
    void copyUrl();
    void browseSettingsFile();
    void openLogFolder();
    bool portInUse(int port) const;
    // The port is taken: say by whom and, for another wfweb, offer to stop
    // it. True when the port is free to use afterwards.
    bool resolvePortConflict(int port);

    void onServerState(ServerProcess::State state);
    void onServerFinished(int exitCode, bool crashed);
    void onServerFailedToStart(const QString &error);
    void onLogLine(const QString &text);
    void onListening(bool https);
    void onStatus(const QJsonObject &info);
    void onProbeTimeout();

    void appendLauncherLine(const QString &text);
    void appendLine(const QString &stamp, const QString &text, LogLine::Level level,
                    const QString &color = QString());
    void setWebStatus(const QString &text, bool ok);
    void setRigStatus(const QString &text, bool ok);
    // From the log, shown until the REST poll reports the rig connected.
    void setRigHint(const QString &text, bool ok);

    // Runs wfweb.exe once with these arguments (no window), feeding stdin;
    // returns its exit code (-1 = could not run) and its output.
    int runServerTool(const QStringList &args, const QByteArray &input, QString *output, int timeoutMs = 45000);
    void smartLinkSignIn();
    void smartLinkRefresh();
    void smartLinkSignOut();
    void updateSmartLinkStatus();
    void fillSmartLinkRadios(const QString &output);
    void refreshUsers();
    void addWebUser();
    void changeWebPassword();
    void removeWebUser();
    void setWebUserRole();
    void refreshRequests();
    void decideRequest(const QString &role);   // "" rejects
    bool askNewPassword(const QString &user, QString *password);

    void setAutostart(bool enabled);
    bool autostartEnabled() const;

    LaunchConfig m_cfg;
    ServerProcess m_server;
    LogTail m_tail;
    StatusPoller m_poller;

    QString m_exePath;
    QString m_logPath;
    QString m_url;
    QString m_rigHint;
    bool m_rigHintOk = true;
    bool m_rigConnected = false;
    bool m_quitWhenStopped = false;

    // Radios tab: the list, the station's devices, SmartLink, the start screen.
    QWidget *m_rigGroup = nullptr;
    QTreeWidget *m_radioTree = nullptr;
    QPushButton *m_radioAddButton = nullptr;
    QPushButton *m_radioEditButton = nullptr;
    QPushButton *m_radioRemoveButton = nullptr;
    QPushButton *m_radioUpButton = nullptr;
    QPushButton *m_radioDownButton = nullptr;
    QLabel *m_radioNote = nullptr;
    int selectedRadio() const;                 // its place in m_cfg.radios, -1 = none
    void refreshRadioList(int select = -2);    // -2 keeps the selection
    void updateRadioStatus();
    void updateRadioButtons();
    void updateDeviceLabels();
    void radiosChanged(int select = -2);       // list redrawn, settings saved
    void addRadio();
    void editSelectedRadio();
    void removeRadio();
    void moveRadio(int dir);
    bool editRadio(LaunchConfig::Radio *r, int index);   // index -1 = a new one
    QJsonArray m_liveRadios;                   // the running server's list (REST radio/info)
    int m_liveIndex = -1;
    QCheckBox *m_noAutoConnectCheck = nullptr;
    QTabWidget *m_tabs = nullptr;
    QComboBox *m_flexAudioCombo = nullptr;
    QComboBox *m_listStyleCombo = nullptr;
    QPushButton *m_smartSignInButton = nullptr;
    QPushButton *m_smartSignOutButton = nullptr;
    QLabel *m_smartStatusLabel = nullptr;
    // The signed-in SmartLink account's radios, as the server tool listed them.
    struct SmartRadio { QString label, serial, name; };
    QVector<SmartRadio> m_smartRadios;

    // Station devices
    QLineEdit *m_ampEdit = nullptr;
    QLineEdit *m_tunerEdit = nullptr;
    QLabel *m_ampUsedLabel = nullptr, *m_tunerUsedLabel = nullptr;
    QCheckBox *m_tunerTuneCheck = nullptr;
    QCheckBox *m_tunerControlCheck = nullptr;
    QSpinBox *m_onDemandSpin = nullptr;
    QCheckBox *m_restLanCheck = nullptr;
    QCheckBox *m_guestViewCheck = nullptr;
    QCheckBox *m_guestTuneCheck = nullptr;

    // Web users
    QListWidget *m_userList = nullptr;
    QLabel *m_accessLabel = nullptr;
    QTableWidget *m_accessTable = nullptr;    // user x radio ticks
    bool m_accessBusy = false;
    void refreshAccessTable();
    void accessChanged(QTableWidgetItem *item);
    QLabel *m_loginLabel = nullptr;
    QPushButton *m_userAddButton = nullptr;
    QPushButton *m_userPasswdButton = nullptr;
    QPushButton *m_userRemoveButton = nullptr;
    QPushButton *m_userRoleButton = nullptr;
    QListWidget *m_requestList = nullptr;
    QLabel *m_requestLabel = nullptr;
    QPushButton *m_reqListenerButton = nullptr;
    QPushButton *m_reqOperatorButton = nullptr;
    QPushButton *m_reqRejectButton = nullptr;
    QString m_requestsSeen;                       // to refresh only on change
    QCheckBox *m_allowRequestsCheck = nullptr;
    QLineEdit *m_ntfyTopicEdit = nullptr;

    // Server
    QGroupBox *m_serverGroup = nullptr;
    QSpinBox *m_portSpin = nullptr;
    QLineEdit *m_settingsEdit = nullptr;
    QPushButton *m_browseButton = nullptr;
    QLineEdit *m_extraEdit = nullptr;
    QCheckBox *m_startOnOpenCheck = nullptr;
    QCheckBox *m_openBrowserCheck = nullptr;
    QCheckBox *m_autostartCheck = nullptr;

    // Control and status
    QPushButton *m_startStopButton = nullptr;
    QPushButton *m_openBrowserButton = nullptr;
    QPushButton *m_copyUrlButton = nullptr;
    QLabel *m_webStatusLabel = nullptr;
    QLabel *m_rigStatusLabel = nullptr;
    QPlainTextEdit *m_logView = nullptr;
    QPushButton *m_logFolderButton = nullptr;

    // Tray
    QSystemTrayIcon *m_tray = nullptr;
    QAction *m_trayStartStop = nullptr;
    QAction *m_trayOpenBrowser = nullptr;
};

#endif // MAINWINDOW_H
