#include "launchconfig.h"
#include "../../include/radioprofile.h"   // header-only, Qt5Core (punch list 73)

#include <QProcess>
#include <QRegularExpression>
#include <QSettings>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#endif

// The LAN password as kept in the settings: on Windows encrypted for this
// Windows user (DPAPI), so a copied settings file or registry export does not
// give it away. Empty = could not (or not Windows).
static QString protectSecret(const QString &plain)
{
#ifdef Q_OS_WIN
    const QByteArray in = plain.toUtf8();
    DATA_BLOB src, dst;
    src.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(in.constData()));
    src.cbData = DWORD(in.size());
    dst.pbData = nullptr;
    dst.cbData = 0;
    if (!CryptProtectData(&src, L"FlexWeb", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &dst))
        return QString();
    const QByteArray out(reinterpret_cast<const char *>(dst.pbData), int(dst.cbData));
    LocalFree(dst.pbData);
    return QString::fromLatin1(out.toBase64());
#else
    Q_UNUSED(plain);
    return QString();
#endif
}

static QString unprotectSecret(const QString &stored)
{
#ifdef Q_OS_WIN
    const QByteArray in = QByteArray::fromBase64(stored.toLatin1());
    DATA_BLOB src, dst;
    src.pbData = reinterpret_cast<BYTE *>(const_cast<char *>(in.constData()));
    src.cbData = DWORD(in.size());
    dst.pbData = nullptr;
    dst.cbData = 0;
    if (in.isEmpty() || !CryptUnprotectData(&src, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &dst))
        return QString();                // another user or PC: typed again
    const QString out = QString::fromUtf8(reinterpret_cast<const char *>(dst.pbData), int(dst.cbData));
    LocalFree(dst.pbData);
    return out;
#else
    Q_UNUSED(stored);
    return QString();
#endif
}

QStringList LaunchConfig::toArguments(const QString &logFile) const
{
    QStringList args;
    // A pipe on stdin already disables the status page; the flag makes the
    // behaviour independent of how the handles were inherited.
    args << "--no-tui" << "-l" << logFile;

    if (multiRadio) {
        for (const QString &p : radioProfiles()) args << "--radio" << p;
    } else if (transport == Lan) {
        args << "--lan" << lanHost.trimmed();
        if (!lanUser.isEmpty()) args << "--lan-user" << lanUser;
        if (!lanPassword.isEmpty()) args << "--lan-pass" << lanPassword;
        if (!lanRadio.trimmed().isEmpty()) args << "--lan-radio" << lanRadio.trimmed();
        if (lanBufferMs > 0) args << "--lan-buffer" << QString::number(lanBufferMs);
        if (noAutoConnect) args << "--no-autoconnect";
    } else if (transport == FlexLan) {
        const QString host = flexHost.trimmed();
        args << "--manufacturer" << "3" << "--lan" << (host.isEmpty() ? QString("auto") : host);
    } else if (transport == SmartLink) {
        const QString radio = smartLinkRadio.trimmed();
        args << "--smartlink" << (radio.isEmpty() ? QString("auto") : radio);
    } else {
        // Nothing for the serial port when empty: the server's own "auto"
        // looks for an Icom by USB serial number.
        if (!serialPort.isEmpty()) args << "--serial-port" << serialPort;
        if (manufacturer != Icom) args << "--manufacturer" << QString::number(int(manufacturer));
        if (!civAddress.trimmed().isEmpty()) args << "--civ" << civAddress.trimmed();
        if (!audioDevice.isEmpty()) args << "--audio-device" << audioDevice;
    }

    if ((multiRadio || transport == FlexLan || transport == SmartLink) && (flexAudio == "opus" || flexAudio == "none"))
        args << "--flex-audio" << flexAudio;
    if (!multiRadio && !ampHost().trimmed().isEmpty()) args << "--rfkit" << ampHost().trimmed();
    if (!tunerPort.trimmed().isEmpty()) {
        args << "--mfj998" << tunerPort.trimmed();
        if (tunerTune) args << "--mfj998-tune";
        if (tunerControl) args << "--mfj998-control";
    }
    if (isNetwork() && onDemandSeconds > 0) args << "--on-demand" << QString::number(onDemandSeconds);
    if (restLan) args << "--rest";
    if (guestView) args << "--guest-view";
    if (guestView && guestTune) args << "--guest-tune";
    if (allowRequests) args << "--allow-requests";
    if (!ntfyTopic.trimmed().isEmpty()) args << "--ntfy-topic" << ntfyTopic.trimmed();

    if (webPort > 0 && webPort != defaultWebPort) args << "-p" << QString::number(webPort);
    if (!multiRadio && !nameTag().trimmed().isEmpty()) args << "-n" << nameTag().trimmed();
    if (!settingsFile.isEmpty()) args << "-s" << settingsFile;

    args << QProcess::splitCommand(extraArguments);
    return args;
}

QString LaunchConfig::flexRadioName() const
{
    const QString n = nameTags[GroupFlex].trimmed();
    return n.isEmpty() ? QStringLiteral("FlexRadio") : n;
}

// Each Icom LAN radio: "IC-7300, IC-9700" in the Radio field is two radios on
// one RS-BA1 / wfview server; empty is the server's first.
QStringList LaunchConfig::icomRadioNames() const
{
    QStringList names;
    if (lanHost.trimmed().isEmpty()) return names;
    for (const QString &n : lanRadio.split(QLatin1Char(','), Qt::SkipEmptyParts))
        if (!n.trimmed().isEmpty()) names << n.trimmed();
    if (names.isEmpty())
        names << (nameTags[GroupIcomLan].trimmed().isEmpty() ? QStringLiteral("Icom") : nameTags[GroupIcomLan].trimmed());
    return names;
}

QVector<LaunchConfig::ExtraRadio> LaunchConfig::usableExtraRadios() const
{
    QVector<ExtraRadio> out;
    QStringList taken = icomRadioNames();
    taken << flexRadioName();
    for (ExtraRadio r : extraRadios) {
        r.name = r.name.trimmed();
        r.host = r.host.trimmed();
        if (r.type != QLatin1String("smartlink") && r.type != QLatin1String("icomlan")) r.type = QStringLiteral("flex");
        if (r.name.isEmpty() || taken.contains(r.name, Qt::CaseInsensitive)) continue;
        if (r.type == QLatin1String("icomlan") && r.host.isEmpty()) continue;
        taken << r.name;
        out << r;
    }
    return out;
}

QStringList LaunchConfig::radioMenuNames() const
{
    // As the RADIO menu shows them: the Flex radios together, then the Icoms.
    QStringList names;
    const QVector<ExtraRadio> extras = usableExtraRadios();
    for (const ExtraRadio &r : extras) if (r.type != QLatin1String("icomlan")) names << r.name;
    names << icomRadioNames();
    for (const ExtraRadio &r : extras) if (r.type == QLatin1String("icomlan")) names << r.name;
    return names;
}

QStringList LaunchConfig::radioProfiles() const
{
    QStringList out;
    const QStringList icoms = icomRadioNames();
    const QStringList others = radioMenuNames();
    // A radio that is no longer in the list leaves its amp / tuner to the Flex.
    auto belongs = [&others](const QString &sel, const QString &icom) {
        if (sel == QLatin1String("*")) return true;
        return others.contains(sel) ? sel == icom : icom.isEmpty();
    };
    const QString amp = ampHosts[GroupFlex].trimmed();
    const bool tuner = !tunerPort.trimmed().isEmpty();
    // The Flex: SmartLink when that is the chosen transport, else the LAN.
    {
        radioProfile f;
        f.name = flexRadioName();
        if (transport == SmartLink) {
            f.type = QStringLiteral("smartlink");
            f.host = smartLinkRadio.trimmed().isEmpty() ? QStringLiteral("auto") : smartLinkRadio.trimmed();
        } else {
            f.type = QStringLiteral("flex");
            f.host = flexHost.trimmed().isEmpty() ? QStringLiteral("auto") : flexHost.trimmed();
        }
        if (belongs(ampRadio, QString())) f.amp = amp;
        f.tuner = tuner && belongs(tunerRadio, QString());
        out << f.toSpec();
    }
    // The Flex radios together, then the Icoms.
    const QVector<ExtraRadio> extras = usableExtraRadios();
    auto addExtras = [&](bool icom) {
        for (const ExtraRadio &r : extras) {
            if ((r.type == QLatin1String("icomlan")) != icom) continue;
            radioProfile p;
            p.name = r.name;
            p.type = r.type;
            p.host = r.host.isEmpty() ? QStringLiteral("auto") : r.host;
            if (icom) {
                p.user = r.user;
                p.pass = r.pass;
                p.radio = r.radio.trimmed();
                p.bufferMs = r.bufferMs;
            }
            if (belongs(ampRadio, r.name)) p.amp = amp;
            p.tuner = tuner && belongs(tunerRadio, r.name);
            out << p.toSpec();
        }
    };
    addExtras(false);
    {
        const bool named = !lanRadio.split(QLatin1Char(','), Qt::SkipEmptyParts).filter(QRegularExpression(QStringLiteral("\\S"))).isEmpty();
        for (const QString &n : icoms) {
            radioProfile i;
            i.type = QStringLiteral("icomlan");
            i.host = lanHost.trimmed();
            i.user = lanUser;
            i.pass = lanPassword;
            i.radio = named ? n : QString();
            i.bufferMs = lanBufferMs;
            // The station's one amplifier and tuner, only where they are wired to.
            if (belongs(ampRadio, n)) i.amp = amp;
            i.tuner = tuner && belongs(tunerRadio, n);
            i.name = n;
            out << i.toSpec();
        }
    }
    addExtras(true);
    return out;
}

QStringList LaunchConfig::restProbeUrls() const
{
    return QStringList{
        QString("http://127.0.0.1:%1/api/v1/radio/info").arg(webPort + 1),
        QString("http://127.0.0.1:%1/api/v1/radio/info").arg(webPort),
    };
}

QString LaunchConfig::webUrl(bool https) const
{
    return QString("%1://localhost:%2/").arg(https ? "https" : "http").arg(webPort);
}

void LaunchConfig::load(const QSettings &s)
{
    const int t = s.value("transport", int(Usb)).toInt();
    transport = (t == Lan || t == FlexLan || t == SmartLink) ? Transport(t) : Usb;
    serialPort = s.value("serialPort").toString();
    int man = s.value("manufacturer", int(Icom)).toInt();
    manufacturer = (man == Kenwood) ? Kenwood : (man == Yaesu) ? Yaesu : Icom;
    civAddress = s.value("civAddress").toString();
    audioDevice = s.value("audioDevice").toString();
    lanHost = s.value("lanHost").toString();
    lanUser = s.value("lanUser").toString();
    lanPassword = unprotectSecret(s.value("lanPasswordProtected").toString());
    if (lanPassword.isEmpty()) lanPassword = s.value("lanPassword").toString();   // before it was encrypted
    lanRadio = s.value("lanRadio").toString();
    lanBufferMs = qBound(0, s.value("lanBufferMs", 0).toInt(), 1000);
    multiRadio = s.value("multiRadio", false).toBool();
    ampRadio = s.value("ampRadio").toString();
    tunerRadio = s.value("tunerRadio").toString();
    noAutoConnect = s.value("noAutoConnect", false).toBool();
    flexHost = s.value("flexHost", "auto").toString();
    smartLinkRadio = s.value("smartLinkRadio", "auto").toString();
    flexAudio = s.value("flexAudio", "auto").toString();
    static const char *const groupKey[GroupCount] = {"Usb", "IcomLan", "Flex"};
    for (int g = 0; g < GroupCount; ++g) {
        ampHosts[g] = s.value(QString("ampHost%1").arg(groupKey[g])).toString();
        nameTags[g] = s.value(QString("nameTag%1").arg(groupKey[g])).toString();
    }
    // Settings from before the split had one of each. The amplifier support
    // is the Flex's (ported from AetherSDR), so an old amp goes to the Flex;
    // an old name goes to the Flex if it says so, else to the transport that
    // was in use.
    if (!s.contains("ampHostFlex") && s.contains("ampHost"))
        ampHosts[GroupFlex] = s.value("ampHost").toString();
    tunerPort = s.value("tunerPort").toString();
    tunerTune = s.value("tunerTune", false).toBool();
    tunerControl = s.value("tunerControl", false).toBool();
    onDemandSeconds = qBound(0, s.value("onDemandSeconds", 0).toInt(), 86400);
    restLan = s.value("restLan", false).toBool();
    guestView = s.value("guestView", false).toBool();
    guestTune = s.value("guestTune", false).toBool();
    allowRequests = s.value("allowRequests", false).toBool();
    ntfyTopic = s.value("ntfyTopic").toString();
    webPort = s.value("webPort", defaultWebPort).toInt();
    if (webPort <= 0 || webPort > 65535) webPort = defaultWebPort;
    if (!s.contains("nameTagFlex") && !s.contains("nameTagIcomLan") && !s.contains("nameTagUsb")
        && s.contains("nameTag")) {
        const QString old = s.value("nameTag").toString();
        nameTags[old.contains("flex", Qt::CaseInsensitive) ? int(GroupFlex) : int(groupOf(transport))] = old;
    }
    settingsFile = s.value("settingsFile").toString();
    extraArguments = s.value("extraArguments").toString();
    extraRadios.clear();
    const int extras = qBound(0, s.value("extraRadios/count", 0).toInt(), 32);
    for (int i = 0; i < extras; ++i) {
        const QString k = QString("extraRadios/%1/").arg(i);
        ExtraRadio r;
        r.name = s.value(k + "name").toString();
        r.type = s.value(k + "type", "flex").toString();
        r.host = s.value(k + "host").toString();
        r.user = s.value(k + "user").toString();
        r.pass = unprotectSecret(s.value(k + "passProtected").toString());
        if (r.pass.isEmpty()) r.pass = s.value(k + "pass").toString();
        r.radio = s.value(k + "radio").toString();
        r.bufferMs = qBound(0, s.value(k + "bufferMs", 0).toInt(), 1000);
        extraRadios << r;
    }
    startServerOnOpen = s.value("startServerOnOpen", false).toBool();
    openBrowserOnStart = s.value("openBrowserOnStart", true).toBool();
}

void LaunchConfig::save(QSettings &s) const
{
    s.setValue("transport", int(transport));
    s.setValue("serialPort", serialPort);
    s.setValue("manufacturer", int(manufacturer));
    s.setValue("civAddress", civAddress);
    s.setValue("audioDevice", audioDevice);
    s.setValue("lanHost", lanHost);
    s.setValue("lanUser", lanUser);
    const QString secret = lanPassword.isEmpty() ? QString() : protectSecret(lanPassword);
    if (secret.isEmpty()) {
        s.setValue("lanPassword", lanPassword);
        s.remove("lanPasswordProtected");
    } else {
        s.setValue("lanPasswordProtected", secret);
        s.remove("lanPassword");
    }
    s.setValue("lanRadio", lanRadio);
    s.setValue("lanBufferMs", lanBufferMs);
    s.setValue("multiRadio", multiRadio);
    s.setValue("ampRadio", ampRadio);
    s.setValue("tunerRadio", tunerRadio);
    s.setValue("noAutoConnect", noAutoConnect);
    s.setValue("flexHost", flexHost);
    s.setValue("smartLinkRadio", smartLinkRadio);
    s.setValue("flexAudio", flexAudio);
    static const char *const groupKeyOut[GroupCount] = {"Usb", "IcomLan", "Flex"};
    for (int g = 0; g < GroupCount; ++g) {
        s.setValue(QString("ampHost%1").arg(groupKeyOut[g]), ampHosts[g]);
        s.setValue(QString("nameTag%1").arg(groupKeyOut[g]), nameTags[g]);
    }
    s.remove("ampHost");
    s.setValue("tunerPort", tunerPort);
    s.setValue("tunerTune", tunerTune);
    s.setValue("tunerControl", tunerControl);
    s.setValue("onDemandSeconds", onDemandSeconds);
    s.setValue("restLan", restLan);
    s.setValue("guestView", guestView);
    s.setValue("guestTune", guestTune);
    s.setValue("allowRequests", allowRequests);
    s.setValue("ntfyTopic", ntfyTopic);
    s.setValue("webPort", webPort);
    s.remove("nameTag");
    s.setValue("settingsFile", settingsFile);
    s.setValue("extraArguments", extraArguments);
    s.remove("extraRadios");
    s.setValue("extraRadios/count", extraRadios.size());
    for (int i = 0; i < extraRadios.size(); ++i) {
        const QString k = QString("extraRadios/%1/").arg(i);
        const ExtraRadio &r = extraRadios.at(i);
        s.setValue(k + "name", r.name);
        s.setValue(k + "type", r.type);
        s.setValue(k + "host", r.host);
        s.setValue(k + "user", r.user);
        const QString sec = r.pass.isEmpty() ? QString() : protectSecret(r.pass);
        if (sec.isEmpty()) s.setValue(k + "pass", r.pass);
        else s.setValue(k + "passProtected", sec);
        s.setValue(k + "radio", r.radio);
        s.setValue(k + "bufferMs", r.bufferMs);
    }
    s.setValue("startServerOnOpen", startServerOnOpen);
    s.setValue("openBrowserOnStart", openBrowserOnStart);
}
