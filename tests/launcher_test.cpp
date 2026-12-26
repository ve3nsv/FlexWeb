// Unit test for the Windows launcher's pure helpers (launcher/src):
// LaunchConfig::toArguments() must produce exactly the wfweb command line a
// user would type, and LogParser must recognise the strings the server
// really logs. Built and run by tests/test_cpp_units.py (Qt5Core only).
#include "../launcher/src/launchconfig.h"
#include "../launcher/src/logparser.h"
#include "../launcher/src/portowner.h"

#include "../include/radioprofile.h"

#include <QDebug>
#include <QDir>
#include <QSettings>
#include <QTemporaryDir>
#include <cstdlib>

namespace {
void require(bool condition, const char *message)
{
    if (!condition) { qCritical() << "FAIL:" << message; ::exit(1); }
}

int indexOfFlag(const QStringList &args, const QString &flag)
{
    return args.indexOf(flag);
}

// The value following a flag, or an empty string when the flag is absent.
QString valueOf(const QStringList &args, const QString &flag)
{
    const int i = indexOfFlag(args, flag);
    return (i >= 0 && i + 1 < args.size()) ? args.at(i + 1) : QString();
}

LogEvent classified(const char *message)
{
    return LogParser::classify(QString::fromUtf8(message));
}
}

// The settings as they were before the radio list (the transport choice, the
// RADIO menu tick, More radios): what an existing user's launcher loads. The
// list made from them must start the server exactly as it was started before.
static LaunchConfig fromLegacy(LaunchConfig c)
{
    c.radios = c.legacyRadios(&c.stationAmp);
    return c;
}
static QStringList legacyArgs(const LaunchConfig &c, const QString &log) { return fromLegacy(c).toArguments(log); }
static QStringList legacyProfiles(const LaunchConfig &c) { return fromLegacy(c).radioProfiles(); }

int main()
{
    const QString log = "C:/Users/me/AppData/Local/wfweb/launcher/wfweb-server.log";

    // --- toArguments -----------------------------------------------------

    // FlexRadio on the LAN, with an amplifier and on-demand.
    {
        LaunchConfig c;
        c.transport = LaunchConfig::FlexLan;
        c.flexHost = " 10.0.0.162 ";
        c.setAmpHost("10.0.0.25");
        c.onDemandSeconds = 30;
        const QStringList args = legacyArgs(c, log);
        require(valueOf(args, "--manufacturer") == "3", "Flex is manufacturer 3");
        require(valueOf(args, "--lan") == "10.0.0.162", "Flex address is trimmed");
        require(valueOf(args, "--rfkit") == "10.0.0.25", "--rfkit carries the amplifier");
        require(valueOf(args, "--on-demand") == "30", "--on-demand carries the idle time");
        require(indexOfFlag(args, "--flex-audio") < 0, "auto audio adds no flag");
        require(indexOfFlag(args, "--smartlink") < 0, "no SmartLink on the LAN");
        c.flexHost.clear();
        require(valueOf(legacyArgs(c, log), "--lan") == "auto", "empty Flex address = discovery");
    }

    // MFJ-998 tuner: passed with or without radio profiles; the TUNE button
    // and the controls only when ticked, and nothing without a port.
    {
        LaunchConfig c;
        c.transport = LaunchConfig::FlexLan;
        c.tunerPort = " COM12 ";
        QStringList args = legacyArgs(c, log);
        require(valueOf(args, "--mfj998") == "COM12", "--mfj998 carries the tuner's port");
        require(indexOfFlag(args, "--mfj998-tune") < 0 && indexOfFlag(args, "--mfj998-control") < 0,
                "tuner TUNE / controls off unless ticked");
        c.tunerTune = true;
        c.tunerControl = true;
        c.multiRadio = true;
        args = legacyArgs(c, log);
        require(valueOf(args, "--mfj998") == "COM12" && indexOfFlag(args, "--mfj998-tune") >= 0
                && indexOfFlag(args, "--mfj998-control") >= 0, "tuner options with radio profiles");
        c.tunerPort.clear();
        args = legacyArgs(c, log);
        require(indexOfFlag(args, "--mfj998") < 0 && indexOfFlag(args, "--mfj998-control") < 0,
                "no tuner flags without a port");
        QSettings st(QDir::temp().filePath("launcher_tuner_test.ini"), QSettings::IniFormat);
        c.tunerPort = "COM12";
        c.save(st);
        LaunchConfig d;
        d.load(st);
        require(d.tunerPort == "COM12" && d.tunerTune && d.tunerControl, "tuner settings saved and loaded");
    }

    // SmartLink: radio, audio choice, REST to the LAN.
    {
        LaunchConfig c;
        c.transport = LaunchConfig::SmartLink;
        c.smartLinkRadio = "1234-5678";
        c.flexAudio = "none";
        c.restLan = true;
        const QStringList args = legacyArgs(c, log);
        require(valueOf(args, "--smartlink") == "1234-5678", "--smartlink carries the radio");
        require(valueOf(args, "--flex-audio") == "none", "--flex-audio when not auto");
        require(indexOfFlag(args, "--rest") >= 0, "--rest when asked");
        require(indexOfFlag(args, "--guest-view") < 0, "no --guest-view unless asked");
        require(indexOfFlag(args, "--lan") < 0, "no --lan for SmartLink");
        require(indexOfFlag(args, "--manufacturer") < 0, "--smartlink implies the Flex");
    }

    // On-demand is for network rigs only.
    {
        LaunchConfig c;
        c.onDemandSeconds = 30;
        require(indexOfFlag(legacyArgs(c, log), "--on-demand") < 0, "no --on-demand over USB");
    }

    // USB with everything at its default: only the launcher's own flags.
    {
        LaunchConfig c;
        const QStringList args = legacyArgs(c, log);
        require(args == QStringList{"--no-tui", "-l", log},
                "USB/auto with defaults adds nothing beyond --no-tui and -l");
    }

    // USB with an explicit port, manufacturer, CI-V address and audio device.
    {
        LaunchConfig c;
        c.serialPort = "COM7";
        c.manufacturer = LaunchConfig::Kenwood;
        c.civAddress = " 0x94 ";
        c.audioDevice = "USB Audio CODEC";
        const QStringList args = legacyArgs(c, log);
        require(valueOf(args, "--serial-port") == "COM7", "--serial-port carries the port");
        require(valueOf(args, "--manufacturer") == "1", "Kenwood is manufacturer 1");
        require(valueOf(args, "--civ") == "0x94", "--civ is trimmed");
        require(valueOf(args, "--audio-device") == "USB Audio CODEC", "device name stays one argument");
        require(indexOfFlag(args, "--lan") < 0, "no LAN flags in USB mode");
        require(indexOfFlag(args, "-p") < 0, "default web port needs no -p");
    }

    // Icom is the server default: no --manufacturer.
    {
        LaunchConfig c;
        c.manufacturer = LaunchConfig::Icom;
        require(indexOfFlag(legacyArgs(c, log), "--manufacturer") < 0, "Icom adds no --manufacturer");
    }

    // The amplifier and the name tag belong to the kind of radio: the Flex's
    // RF2K-S and "Flex 6400" do not follow an Icom LAN start (user,
    // 2026-11-06), and each comes back with its own radio.
    {
        LaunchConfig c;
        c.transport = LaunchConfig::FlexLan;
        c.setAmpHost("10.0.0.25");
        c.setNameTag("Flex 6400");
        c.transport = LaunchConfig::Lan;
        c.lanHost = "100.74.78.87";
        QStringList args = legacyArgs(c, log);
        require(indexOfFlag(args, "--rfkit") < 0, "the Flex's amplifier is not passed for an Icom LAN rig");
        require(indexOfFlag(args, "-n") < 0, "the Flex's name is not passed for an Icom LAN rig");
        c.setNameTag("IC-7300");
        require(valueOf(legacyArgs(c, log), "-n") == "IC-7300", "the Icom LAN rig has its own name");
        c.transport = LaunchConfig::SmartLink;
        args = legacyArgs(c, log);
        require(valueOf(args, "--rfkit") == "10.0.0.25", "SmartLink shares the Flex's amplifier");
        require(valueOf(args, "-n") == "Flex 6400", "SmartLink shares the Flex's name");

        QTemporaryDir dir;
        QSettings out(dir.filePath("l.ini"), QSettings::IniFormat);
        c.save(out);
        out.sync();
        QSettings in(dir.filePath("l.ini"), QSettings::IniFormat);
        LaunchConfig d;
        d.load(in);
        require(d.ampHosts[LaunchConfig::GroupFlex] == "10.0.0.25" && d.ampHosts[LaunchConfig::GroupIcomLan].isEmpty(),
                "amplifiers saved per radio kind");
        require(d.nameTags[LaunchConfig::GroupIcomLan] == "IC-7300" && d.nameTags[LaunchConfig::GroupFlex] == "Flex 6400",
                "names saved per radio kind");

        // Settings from before the split: one amp, one name.
        QSettings old(dir.filePath("old.ini"), QSettings::IniFormat);
        old.setValue("transport", int(LaunchConfig::Lan));
        old.setValue("ampHost", "10.0.0.25");
        old.setValue("nameTag", "Flex 6400");
        old.sync();
        LaunchConfig e;
        e.load(old);
        require(e.ampHosts[LaunchConfig::GroupFlex] == "10.0.0.25" && e.ampHost().isEmpty(),
                "an old amplifier moves to the Flex, not to the Icom LAN rig in use");
        require(e.nameTags[LaunchConfig::GroupFlex] == "Flex 6400" && e.nameTag().isEmpty(),
                "an old name that says Flex moves to the Flex");
    }

    // Punch list 73: one server, several radios. The Flex and each Icom LAN
    // radio become --radio profiles with their own amp and name; no single
    // transport flags, no --rfkit / -n of their own.
    {
        LaunchConfig c;
        c.multiRadio = true;
        c.transport = LaunchConfig::FlexLan;
        c.flexHost = "auto";
        c.setAmpHost("10.0.0.25");
        c.setNameTag("Flex 6400");
        c.lanHost = "100.74.78.87";
        c.lanUser = "va3nsv";
        c.lanPassword = "p;w";
        c.lanRadio = "IC-7300, IC-9700";
        c.lanBufferMs = 300;
        c.ampHosts[LaunchConfig::GroupIcomLan] = "10.0.0.25";   // typed while Icom LAN was the transport
        const QStringList args = legacyArgs(c, log);
        QStringList radios;
        for (int i = 0; i + 1 < args.size(); ++i) if (args[i] == "--radio") radios << args[i + 1];
        require(radios.size() == 3, "three --radio profiles (Flex, IC-7300, IC-9700)");
        require(radios.value(0).contains("name=Flex 6400") && radios.value(0).contains("type=flex")
                && radios.value(0).contains("amp=10.0.0.25"), "the Flex with its amp");
        require(radios.value(1).contains("name=IC-7300") && radios.value(1).contains("radio=IC-7300")
                && radios.value(1).contains("type=icomlan") && !radios.value(1).contains("amp="),
                "the IC-7300 without the Flex's amp");
        require(radios.value(1).contains("pass=p\\;w"), "a ; in the password escaped");
        require(radios.value(2).contains("name=IC-9700") && radios.value(2).contains("buffer=300"), "the IC-9700");
        require(indexOfFlag(args, "--lan") < 0 && indexOfFlag(args, "--manufacturer") < 0
                && indexOfFlag(args, "--rfkit") < 0 && indexOfFlag(args, "-n") < 0,
                "no single-radio flags with the RADIO menu");

        // The amplifier and the tuner belong to a radio: the Flex unless said.
        auto profiles = [&c]() { return legacyProfiles(c); };
        require(!radios.value(0).contains("tuner="), "no tuner without its port");
        c.tunerPort = "COM12";
        require(profiles().value(0).contains("tuner=1") && !profiles().value(1).contains("tuner=")
                && !profiles().value(2).contains("tuner="), "the tuner goes with the Flex");
        c.tunerRadio = "IC-7300";
        c.ampRadio = "*";
        require(!profiles().value(0).contains("tuner=") && profiles().value(1).contains("tuner=1"), "the tuner on the IC-7300");
        require(profiles().value(0).contains("amp=") && profiles().value(1).contains("amp=") && profiles().value(2).contains("amp="),
                "the amplifier on all radios");
        c.ampRadio = "IC-9700";
        require(!profiles().value(0).contains("amp=") && profiles().value(2).contains("amp=10.0.0.25"), "the amplifier on the IC-9700");
        c.lanRadio = "IC-7610";
        require(profiles().value(0).contains("amp=") && profiles().value(0).contains("tuner=1")
                && !profiles().value(1).contains("amp="), "a radio that is gone leaves them to the Flex");
        c.lanRadio.clear();
        require(c.icomRadioNames() == QStringList("Icom") && !profiles().value(1).contains("radio="), "an unnamed Icom radio");

        // More radios: a second Flex by address, one through SmartLink, another Icom server.
        c.lanRadio = "IC-7300";
        c.ampRadio.clear();
        c.tunerRadio.clear();
        LaunchConfig::ExtraRadio a, b, i2, dup, blank;
        a.name = "Flex 6600"; a.type = "flex"; a.host = " 192.168.1.60 ";
        b.name = "Cottage"; b.type = "smartlink"; b.host = "1234-5678";
        i2.name = "IC-705"; i2.type = "icomlan"; i2.host = "192.168.1.70"; i2.user = "me"; i2.pass = "p;w"; i2.bufferMs = 200;
        dup.name = "ic-7300"; dup.type = "flex"; dup.host = "10.0.0.9";     // the name is taken
        blank.type = "flex"; blank.host = "10.0.0.8";                       // no name
        c.extraRadios = {a, b, i2, dup, blank};
        QStringList p = profiles();
        require(p.size() == 5, "Flex, IC-7300 and three more radios; a taken name and a missing name left out");
        require(p.value(1).contains("name=Flex 6600") && p.value(1).contains("type=flex") && p.value(1).contains("host=192.168.1.60")
                && !p.value(1).contains("amp=") && !p.value(1).contains("tuner="), "a second Flex by address, without the first one's amp and tuner");
        require(p.value(2).contains("name=Cottage") && p.value(2).contains("type=smartlink") && p.value(2).contains("host=1234-5678"),
                "a Flex through SmartLink");
        require(p.value(3).contains("name=IC-7300"), "the Flex radios together, then the Icoms");
        require(p.value(4).contains("type=icomlan") && p.value(4).contains("host=192.168.1.70") && p.value(4).contains("user=me")
                && p.value(4).contains("pass=p\\;w") && p.value(4).contains("buffer=200"), "another Icom server with its own sign-in");
        for (const QString &spec : p) {
            QString err;
            radioProfile::parse(spec, &err);
            require(err.isEmpty(), "every profile is one the server accepts");
        }
        c.ampRadio = "Flex 6600";
        c.tunerRadio = "*";
        p = profiles();
        require(!p.value(0).contains("amp=") && p.value(1).contains("amp=10.0.0.25") && p.value(3).contains("tuner=1"),
                "the amplifier on the second Flex, the tuner on all");
        require(c.radioMenuNames() == QStringList({"Flex 6600", "Cottage", "IC-7300", "IC-705"}), "the names offered for Belongs to");
        // Kept across a restart of the launcher.
        {
            QSettings st(QDir::temp().filePath("flexweb-launcher-extra-test.ini"), QSettings::IniFormat);
            st.clear();
            c.save(st);
            LaunchConfig back;
            back.load(st);
            require(back.extraRadios.size() == 5 && back.extraRadios[0].name == "Flex 6600" && back.extraRadios[1].type == "smartlink"
                    && back.extraRadios[2].pass == "p;w" && back.extraRadios[2].bufferMs == 200, "more radios saved and loaded");
            require(legacyProfiles(back) == legacyProfiles(c), "the same RADIO menu after loading");
            c.extraRadios.remove(0, 4);
            c.save(st);
            back.load(st);
            require(back.extraRadios.size() == 1, "a shorter list replaces the saved one");
            st.clear();
        }
        c.extraRadios.clear();
    }

    // LAN: host and credentials, and the USB fields are ignored even if set.
    {
        LaunchConfig c;
        c.transport = LaunchConfig::Lan;
        c.lanHost = "192.168.1.50 ";
        c.lanUser = "alain";
        c.lanPassword = "secret";
        c.lanRadio = " 7300 ";
        c.lanBufferMs = 300;
        c.noAutoConnect = true;
        c.serialPort = "COM7";
        c.audioDevice = "USB Audio CODEC";
        const QStringList args = legacyArgs(c, log);
        require(valueOf(args, "--lan") == "192.168.1.50", "--lan carries the trimmed host");
        require(valueOf(args, "--lan-user") == "alain", "--lan-user");
        require(valueOf(args, "--lan-pass") == "secret", "--lan-pass");
        require(valueOf(args, "--lan-radio") == "7300", "--lan-radio carries the trimmed radio");
        require(valueOf(args, "--lan-buffer") == "300", "--lan-buffer for a WAN link");
        require(indexOfFlag(args, "--no-autoconnect") >= 0, "--no-autoconnect in LAN mode");
        require(indexOfFlag(args, "--serial-port") < 0, "no serial flag in LAN mode");
        require(indexOfFlag(args, "--audio-device") < 0, "no audio flag in LAN mode");
    }

    // --no-autoconnect is LAN only.
    {
        LaunchConfig c;
        c.noAutoConnect = true;
        require(indexOfFlag(legacyArgs(c, log), "--no-autoconnect") < 0, "--no-autoconnect ignored for USB");
    }

    // Server fields and extra arguments.
    {
        LaunchConfig c;
        c.webPort = 8090;
        c.setNameTag("Shack");
        c.settingsFile = "C:/Users/me/wfweb/contest.ini";
        c.extraArguments = "--rigctld-port 4532 --remote-log \"127.0.0.1:2237\"";
        const QStringList args = legacyArgs(c, log);
        require(valueOf(args, "-p") == "8090", "-p for a non-default port");
        require(valueOf(args, "-n") == "Shack", "-n carries the name tag");
        require(valueOf(args, "-s") == "C:/Users/me/wfweb/contest.ini", "-s carries the settings file");
        require(valueOf(args, "--rigctld-port") == "4532", "extra arguments are appended");
        require(valueOf(args, "--remote-log") == "127.0.0.1:2237", "quoted extra arguments are unquoted");
        require(args.last() == "127.0.0.1:2237", "extra arguments come last");
    }

    // Probe URLs and browser URL.
    {
        LaunchConfig c;
        require(c.restProbeUrls() == QStringList{"http://127.0.0.1:8081/api/v1/radio/info",
                                                 "http://127.0.0.1:8080/api/v1/radio/info"},
                "REST probe tries the HTTPS-companion port first, then the web port");
        require(c.webUrl(true) == "https://localhost:8080/", "https browser URL");
        require(c.webUrl(false) == "http://localhost:8080/", "http browser URL");
    }

    // --- The radio list (Radios tab) -----------------------------------------
    {
        // Old settings open as the same list: loaded with no "radios" saved yet.
        QSettings st(QDir::temp().filePath("flexweb-launcher-list-test.ini"), QSettings::IniFormat);
        st.clear();
        st.setValue("transport", int(LaunchConfig::Lan));
        st.setValue("lanHost", "192.168.1.50");
        st.setValue("lanUser", "op");
        st.setValue("nameTagIcomLan", "Shack 7610");
        st.setValue("ampHostIcomLan", "10.0.0.30");
        st.setValue("tunerPort", "COM12");
        LaunchConfig old;
        old.load(st);
        require(old.radios.size() == 1 && old.radios[0].type == "icomlan" && old.radios[0].host == "192.168.1.50"
                && old.radios[0].name == "Shack 7610" && old.radios[0].amp && old.radios[0].tuner
                && old.stationAmp == "10.0.0.30", "old settings: the one radio, with its name, amplifier and tuner");
        QStringList args = old.toArguments(log);
        require(valueOf(args, "--lan") == "192.168.1.50" && valueOf(args, "-n") == "Shack 7610"
                && valueOf(args, "--rfkit") == "10.0.0.30" && valueOf(args, "--mfj998") == "COM12"
                && indexOfFlag(args, "--radio") < 0, "one radio starts the server as it always was");
        // Saved as the list, and read back as it.
        old.radios[0].tuner = false;
        old.save(st);
        LaunchConfig back;
        back.load(st);
        require(back.radios.size() == 1 && !back.radios[0].tuner && back.radios[0].amp, "the list saved and loaded");
        require(indexOfFlag(back.toArguments(log), "--mfj998") < 0, "a tuner ticked on no radio is not started");
        st.clear();

        // A new installation: nothing set = the server's own USB search.
        LaunchConfig fresh;
        fresh.load(st);
        require(fresh.radios.size() == 1 && fresh.radios[0].isUsb(), "a new installation starts with a USB radio");
        require(fresh.toArguments(log) == QStringList({"--no-tui", "-l", log}), "and no radio flags at all");

        // Several radios: profiles in the page's order (Flex, then Icom), each
        // group in the list's own order; devices and users per radio.
        LaunchConfig c;
        LaunchConfig::Radio icom, flexA, flexB, usb;
        icom.name = "IC-7610"; icom.type = "icomlan"; icom.host = "192.168.1.50"; icom.user = "op"; icom.pass = "p;w";
        icom.tuner = true; icom.users = QStringList({"Bob", "*guest"});
        flexA.name = "Cottage"; flexA.type = "smartlink"; flexA.host = "1234-5678";
        flexB.name = "Flex 6400"; flexB.type = "flex"; flexB.amp = true; flexB.users = QStringList("ann");
        usb.type = "usb"; usb.serialPort = "COM5";
        c.radios = {icom, flexA, usb, flexB};
        c.stationAmp = "10.0.0.25";
        c.tunerPort = "COM12";
        c.radioListStyle = "stacked";
        QStringList why;
        require(c.usableOrder(&why) == QVector<int>({1, 3, 0}) && why[2].contains("USB") && why[0].isEmpty(),
                "Flex radios, then Icoms; a USB radio is not offered next to network radios, and the list says so");
        args = c.toArguments(log);
        QStringList specs;
        for (int i = 0; i + 1 < args.size(); ++i) if (args[i] == "--radio") specs << args[i + 1];
        require(specs.size() == 3 && valueOf(args, "--radio-list") == "stacked" && indexOfFlag(args, "--serial-port") < 0
                && indexOfFlag(args, "--rfkit") < 0 && indexOfFlag(args, "-n") < 0 && valueOf(args, "--mfj998") == "COM12",
                "three profiles, the stacked start screen, the tuner's port, no single-radio flags");
        QVector<radioProfile> parsed;
        for (const QString &spec : specs) {
            QString err;
            parsed << radioProfile::parse(spec, &err);
            require(err.isEmpty(), "every profile is one the server accepts");
        }
        require(parsed[0].name == "Cottage" && parsed[0].type == "smartlink" && parsed[0].host == "1234-5678"
                && parsed[0].users.isEmpty() && parsed[0].amp.isEmpty() && !parsed[0].tuner, "the SmartLink radio: everyone, no devices");
        require(parsed[1].name == "Flex 6400" && parsed[1].host == "auto" && parsed[1].amp == "10.0.0.25" && !parsed[1].tuner
                && parsed[1].users == QStringList("ann"), "the Flex: found on the network, the amplifier, for ann");
        require(parsed[2].name == "IC-7610" && parsed[2].pass == "p;w" && parsed[2].tuner && parsed[2].amp.isEmpty()
                && parsed[2].users == QStringList({"bob", "*guest"}), "the Icom: the tuner, for bob and guests");
        // Up / Down is the list's order within a group.
        c.radios = {icom, flexB, usb, flexA};
        require(c.radioProfiles().value(0).contains("name=Flex 6400"), "the list's own order within the Flex radios");
        // A name used twice, an Icom without an address: left out, and said.
        LaunchConfig::Radio twin = flexB, bare;
        twin.host = "10.0.0.9";
        bare.type = "icomlan"; bare.name = "Spare";
        c.radios = {flexB, twin, bare, icom};
        require(c.usableOrder(&why) == QVector<int>({0, 3}) && why[1].contains("name") && why[2].contains("address"),
                "a taken name and a missing address are left out with the reason");
        // One radio kept for some users is a profile: that is where the users go.
        c.radios = {flexB};
        args = c.toArguments(log);
        require(valueOf(args, "--radio").contains("users=ann") && indexOfFlag(args, "--lan") < 0, "one radio with its users");
        c.radios[0].users.clear();
        args = c.toArguments(log);
        require(valueOf(args, "--lan") == "auto" && valueOf(args, "--rfkit") == "10.0.0.25" && valueOf(args, "-n") == "Flex 6400"
                && indexOfFlag(args, "--radio") < 0 && indexOfFlag(args, "--radio-list") < 0, "one radio for everyone: plain flags");
        c.radios[0].amp = false;
        require(indexOfFlag(c.toArguments(log), "--rfkit") < 0, "an amplifier not ticked on the radio is not started");
        // The whole list survives a restart.
        c.radios = {icom, flexA, usb, flexB};
        c.save(st);
        back = LaunchConfig();
        back.load(st);
        require(back.radios.size() == 4 && back.radios[0].pass == "p;w" && back.radios[0].users == icom.users
                && back.radios[2].serialPort == "COM5" && back.radios[3].amp && back.stationAmp == "10.0.0.25"
                && back.radioListStyle == "stacked" && back.toArguments(log) == c.toArguments(log), "the list saved and loaded whole");
        st.clear();
    }

    // --- LogParser::parse ------------------------------------------------

    {
        LogLine l;
        require(LogParser::parse("2026-10-13 12:01:03.123 INF default: Web HTTPS server listening on port 8080", l),
                "a log record parses");
        require(l.level == LogLine::Info, "INF is Info");
        require(l.category == "default", "category before the colon");
        require(l.message == "Web HTTPS server listening on port 8080", "message after the colon");
        require(l.timestamp.isValid() && l.timestamp.time().msec() == 123, "timestamp with milliseconds");

        require(LogParser::parse("2026-10-13 12:01:03.124 WRN system: Could not find an Icom serial port.", l),
                "warning record parses");
        require(l.level == LogLine::Warning && l.category == "system", "WRN system");

        require(!LogParser::parse("Operating System: Windows 11 Version 24H2", l), "a continuation line is not a record");
        require(!LogParser::parse("", l), "an empty line is not a record");
    }

    // --- LogParser::tidy / classify -------------------------------------

    require(LogParser::tidy("\"Have new rig ID: 0x94\"") == "Have new rig ID: 0x94", "tidy strips QDebug quotes");
    require(LogParser::tidy("Opened port:  \"COM4\"") == "Opened port: \"COM4\"", "tidy squeezes double spaces");

    {
        LogEvent e = classified("Web HTTPS server listening on port 8080");
        require(e.kind == LogEvent::WebListening && e.https && e.detail == "8080", "HTTPS listening");
        e = classified("Web HTTP server listening on port 8080");
        require(e.kind == LogEvent::WebListening && !e.https && e.detail == "8080", "HTTP listening");
        e = classified("Web plain HTTP REST server listening on port 8081 (use http:// on this port for scripts/microcontrollers)");
        require(e.kind == LogEvent::Plain, "the REST listening line is not the web listening line");
        e = classified("Web HTTPS server failed to listen on port 8080");
        require(e.kind == LogEvent::WebFailed && e.detail == "8080", "HTTPS bind failure");
        e = classified("Web plain HTTP REST server failed to listen on port 8081");
        require(e.kind == LogEvent::WebFailed && e.detail == "8081", "REST bind failure");
        e = classified("Web: SSL not supported on this system, using plain HTTP");
        require(e.kind == LogEvent::WebPlainHttp, "plain HTTP fallback");

        e = classified("Opened port:  \"COM4\"");
        require(e.kind == LogEvent::SerialOpened && e.detail == "COM4", "serial opened");
        e = classified("Could not open serial port  \"COM4\"  , please check Radio Access under Settings.");
        require(e.kind == LogEvent::SerialFailed && e.detail == "COM4", "serial open failure");
        e = classified("Icom Serial Port found:  \"COM4\" S/N \"IC-7300 03001234\"");
        require(e.kind == LogEvent::SerialAutoDetected && e.detail == "COM4 (IC-7300 03001234)", "serial auto-detect");
        e = classified("Could not find an Icom serial port. Falling back to OS default. Use --serial-port to specify, or modify preferences.");
        require(e.kind == LogEvent::SerialFallback, "serial fallback");

        e = classified("\"Loading Rig: IC-7300 version 2.00 from C:/wfweb/rigs/IC-7300.rig\"");
        require(e.kind == LogEvent::RigModel && e.detail == "IC-7300", "rig model from the quoted Loading Rig line");
        e = classified("\"Loading Rig: IC-9700 version 1.10 from /usr/share/wfview/rigs/IC-9700.rig\"");
        require(e.detail == "IC-9700", "rig model with a different name");

        e = classified("icomUdpHandler : Invalid Username/Password");
        require(e.kind == LogEvent::LanLoginFailed, "LAN login failure");
        e = classified("icomUdpHandler : Radio not responding.");
        require(e.kind == LogEvent::LanFailed && e.detail == "radio not responding", "LAN not responding");
        e = classified("icomUdpHandler : Connection failed, wait a few minutes or reboot the radio.");
        require(e.kind == LogEvent::LanFailed, "LAN connection failed");
        e = classified("icomUdpHandler : Got radio disconnected.");
        require(e.kind == LogEvent::LanFailed, "LAN disconnected");

        e = classified("On-demand: no browser for 30 s, releasing the rig");
        require(e.kind == LogEvent::RigReleased, "on-demand release");
        e = classified("disconnectLan() closing rig LAN session");
        require(e.kind == LogEvent::RigReleased, "DISCONNECT / any LAN release");
        e = classified("On-demand: browser connected, connecting to the rig");
        require(e.kind == LogEvent::RigReconnecting, "on-demand reconnect");
        e = classified("On-demand: connecting to the rig when a browser opens the page, releasing it 30 s after the last one closes");
        require(e.kind == LogEvent::RigOnDemand, "on-demand at startup");
        e = classified("On-demand: last browser closed, releasing the rig in 30 s unless one comes back");
        require(e.kind == LogEvent::Plain, "the release countdown is plain");

        e = classified("Web: No rig audio device found for direct capture");
        require(e.kind == LogEvent::AudioWarning, "audio warning (web capture)");
        e = classified("No local audio devices found for \"IC-7300\" - skipping local audio setup (LAN audio unaffected)");
        require(e.kind == LogEvent::AudioWarning, "audio warning (no local devices)");

        e = classified("Serial port overridden via CLI: \"COM4\"");
        require(e.kind == LogEvent::Note, "CLI override note");
        e = classified("Loading settings from: \"C:/Users/me/wfweb/contest.ini\"");
        require(e.kind == LogEvent::Note, "settings path note");

        e = classified("Auto Information enabled for meters");
        require(e.kind == LogEvent::Plain, "an unrelated line is plain");
        e = classified("\"wfweb version: 0.9.2 (Git:7b3b6a6 on Oct 13 2026 at 10:00:00 by build@wfweb.org)\\nOperating System: Windows 11\"");
        require(e.kind == LogEvent::Plain, "the version banner is plain");
    }

    // --- PortOwner::classify / masked ------------------------------------

    {
        const QString logPath = "C:/Users/me/AppData/Local/wfweb/launcher/wfweb-server.log";
        PortOwner o;
        o.image = "wfweb.exe";
        o.commandLine = "C:\\wfweb\\wfweb.exe --no-tui -l C:\\Users\\me\\AppData\\Local\\wfweb\\launcher\\wfweb-server.log "
                        "--lan 192.168.1.5 --lan-user u --lan-pass secret";
        o.classify(logPath);
        require(o.isWfweb, "wfweb.exe is wfweb");
        require(o.isLan, "a bare --lan is a LAN instance");
        require(o.fromLauncher, "the launcher's -l path is recognised across slash styles");
        const QString masked = PortOwner::masked(o.commandLine);
        require(!masked.contains("secret") && masked.contains("--lan-pass ****"), "the LAN password is masked");
        require(PortOwner::masked("wfweb --lan-pass \"two words\" -p 8090").contains("--lan-pass **** -p"),
                "a quoted password is masked whole");

        PortOwner console;
        console.image = "WFWEB.EXE";
        console.commandLine = "wfweb.exe --debug x.log --lan-user u";
        console.classify(logPath);
        require(console.isWfweb, "image name compares case-insensitively");
        require(!console.isLan, "--lan-user alone is not --lan");
        require(!console.fromLauncher, "no -l path means not started by the launcher");

        PortOwner other;
        other.image = "node.exe";
        other.commandLine = "node server.js";
        other.classify(logPath);
        require(!other.isWfweb, "another program is not wfweb");
        require(PortOwner::masked("no password here") == "no password here", "masking leaves other lines alone");

        // --radio profiles carry the password as pass=, "\\;" and "\\\\" escaped.
        const QString spec = "name=IC 7300;type=icomlan;host=10.0.0.9;user=me;pass=se\\;cret\\\\;radio=7300";
        require(PortOwner::maskedProfile(spec) == "name=IC 7300;type=icomlan;host=10.0.0.9;user=me;pass=****;radio=7300",
                "a profile's password is masked, escapes and all");
        require(PortOwner::maskedProfile("PASS=x;name=a") == "PASS=****;name=a", "pass= first and in capitals");
        require(PortOwner::maskedProfile("name=bypass=1;host=h") == "name=bypass=1;host=h", "only the pass field");
        const QString line = "wfweb.exe --no-tui --radio \"" + spec + "\" --radio name=b;type=flex;pass=two\\;x -p 8090";
        const QString hid = PortOwner::masked(line);
        require(!hid.contains("cret") && !hid.contains("two") && hid.contains("radio=7300") && hid.endsWith("-p 8090"),
                "both profiles masked in a command line");
        require(PortOwner::masked("wfweb --radio \"name=a b;pass=q\\\"r s\" -p 1") == "wfweb --radio \"name=a b;pass=****\" -p 1",
                "a quote inside the password");
        const QString shown = PortOwner::shownCommand("wfweb.exe", {"--radio", spec, "--lan-pass", "hush", "-p", "8090"});
        require(!shown.contains("cret") && !shown.contains("hush") && shown.endsWith("--lan-pass **** -p 8090"),
                "the launcher's own log line");

        for (const char *t : {"icomlan", "flex", "smartlink"}) {
            PortOwner r;
            r.image = "wfweb.exe";
            r.commandLine = QString("wfweb.exe --radio \"name=x;type=%1;host=h\" -p 8080").arg(t);
            r.classify(logPath);
            require(r.isLan, "a --radio profile is a network radio");
        }
    }

    qInfo() << "launcher_test: all checks passed";
    return 0;
}
