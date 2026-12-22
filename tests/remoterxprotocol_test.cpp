// Remote receiver wire helpers (punch list 103): links, tuning, KiwiSDR SND /
// MSG / status, UberSDR description and the version 4 Opus header.
#include "remoterxprotocol.h"

#include <cstdio>

using namespace RemoteRxProto;

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL %s\n", msg); ++failures; } } while (0)

int main()
{
    Link l = parseLink("kiwi.example.org");
    CHECK(l.ok && l.host == "kiwi.example.org" && l.port == 8073 && !l.tls, "bare host = Kiwi port");
    l = parseLink("http://kiwi.example.org:8074/?f=7074usb");
    CHECK(l.ok && l.port == 8074 && !l.tls, "Kiwi link with port and query");
    l = parseLink("https://ubersdr.k3fef.com/v2/?freq=7185000&mode=lsb&bwl=-2700");
    CHECK(l.ok && l.host == "ubersdr.k3fef.com" && l.port == 443 && l.tls, "UberSDR link = 443 TLS");
    CHECK(linkText(l) == "https://ubersdr.k3fef.com:443", "link text");
    CHECK(!parseLink("ftp://x").ok && !parseLink("  ").ok, "not a web address");

    Tune t = tuneFor("LSB", 7185000, false, 0, 0, 2400);
    CHECK(t.mode == "lsb" && t.lo == -2500 && t.hi == -100, "LSB from width");
    t = tuneFor("USB", 14074000, true, 100, 2900, 0);
    CHECK(t.mode == "usb" && t.lo == 100 && t.hi == 2900, "edges as reported");
    t = tuneFor("CW", 7030000, false, 0, 0, 0);
    CHECK(t.mode == "cwu" && t.lo == -250 && t.hi == 250, "CW default width centred");
    CHECK(tuneFor("CW-R", 1, false, 0, 0, 0).mode == "cwl", "CW-R");
    CHECK(tuneFor("DFM", 1, false, 0, 0, 0).mode == "fm" && tuneFor("NFM", 1, false, 0, 0, 0).mode == "nfm", "FM");
    CHECK(tuneFor("DIGU", 1, false, 0, 0, 0).mode == "usb" && tuneFor("DIGL", 1, false, 0, 0, 0).mode == "lsb", "digital");

    CHECK(kiwiTuneCommand(tuneFor("LSB", 7185000, true, -2700, -50, 0), 600)
              == "SET mod=lsb low_cut=-2700 high_cut=-50 freq=7185.000", "Kiwi LSB");
    // CW: the BFO moves down by the pitch, the passband up (AetherSDR #4423).
    CHECK(kiwiTuneCommand(tuneFor("CW", 7030000, true, -250, 250, 0), 600)
              == "SET mod=cw low_cut=350 high_cut=850 freq=7029.400", "Kiwi CW pitch offset");
    CHECK(kiwiTuneCommand(tuneFor("CW-R", 7030000, true, -250, 250, 0), 600)
              == "SET mod=cw low_cut=-850 high_cut=-350 freq=7030.600", "Kiwi CW-R pitch offset");
    CHECK(kiwiTuneCommand(tuneFor("USB", 1000, true, 100, 9000, 0), 0).contains("high_cut=6000"), "Kiwi cut capped");
    CHECK(kiwiTuneCommand(tuneFor("FM", 146520000, false, 0, 0, 0), 0).startsWith("SET mod=nbfm"), "Kiwi nbfm");
    CHECK(kiwiAuthCommand("") == "SET auth t=kiwi p=#", "no password");
    CHECK(kiwiAuthCommand("a#b c") == "SET auth t=kiwi p=a%23b%20c", "password encoded");

    QByteArray snd("SND");
    snd.append(char(0x00));                       // flags: big-endian PCM
    snd.append("\x05\x00\x00\x00", 4);            // sequence
    snd.append(char(0x02)); snd.append(char(0x9e)); // 670 -> -127 + 67.0 = -60 dBm
    snd.append(char(0x01)); snd.append(char(0x00)); // 256
    snd.append(char(0xff)); snd.append(char(0xff)); // -1
    KiwiSnd s = kiwiDecodeSnd(snd);
    CHECK(s.ok && s.pcm.size() == 2 && s.pcm[0] == 256 && s.pcm[1] == -1, "SND big-endian PCM");
    CHECK(s.dbm > -60.05f && s.dbm < -59.95f, "SND S meter");
    snd[3] = char(0x80 | 0x40);
    s = kiwiDecodeSnd(snd);
    CHECK(s.ok && s.squelched && s.pcm[0] == 1, "SND little-endian, squelched");
    snd[3] = char(0x10);
    CHECK(!kiwiDecodeSnd(snd).ok, "compressed SND not decoded");

    auto m = kiwiParseMsg("MSG audio_rate=12000 sample_rate=12001.135 too_busy=0 name=My%20Kiwi bare");
    CHECK(m.size() == 5 && m[0].first == "audio_rate" && m[0].second == "12000", "MSG pairs");
    CHECK(m[3].second == "My Kiwi" && m[4].first == "bare" && m[4].second.isEmpty(), "MSG decoded / bare");

    Info i = kiwiParseStatus("status=active\noffline=no\nname=Test Kiwi\nusers=2\nusers_max=8\nloc=Ottawa\n", "KiwiSDR_v1.800");
    CHECK(i.ok && i.kind == "kiwi" && i.name == "Test Kiwi" && i.users == 2 && i.usersMax == 8 && i.location == "Ottawa" && !i.offline, "Kiwi status");
    CHECK(kiwiParseStatus("name=x\n", "ZynqSDR_Mongoose/2026.609").kind == "web888", "Web-888 by Server header");
    CHECK(!kiwiParseStatus("<html>", "").ok, "not a Kiwi");
    i = uberParseDescription(R"({"receiver":{"name":"K3FEF","location":"PA"},"max_clients":20,"available_clients":15})");
    CHECK(i.ok && i.kind == "uber" && i.name == "K3FEF" && i.users == 5 && i.usersMax == 20, "UberSDR description");
    CHECK(!uberParseDescription("{}").ok, "not an UberSDR");

    // A site with several receivers: one entry.
    QList<Link> ls = parseLinks("sdr.k1vl.com:8073-8077");
    CHECK(ls.size() == 5 && ls[0].ok && ls[0].port == 8073 && ls[4].port == 8077 && ls[2].host == "sdr.k1vl.com", "port run");
    CHECK(linksText(ls).startsWith("http://sdr.k1vl.com:8073 http://sdr.k1vl.com:8074"), "links text");
    CHECK(parseLinks(linksText(ls)).size() == 5, "links text parses back");
    ls = parseLinks(" http://a.org:8073/ ,b.org;https://c.org\n a.org:8073 ");
    CHECK(ls.size() == 3 && ls[1].port == 8073 && ls[2].tls && ls[2].port == 443, "list, separators, duplicate dropped");
    CHECK(parseLinks("http://kiwi.example.org:8074/?f=7074usb").size() == 1, "one link with a query");
    CHECK(!parseLinks("h:8077-8073").first().ok && !parseLinks("h:8000-8100").first().ok, "bad port run");
    CHECK(!parseLinks("a.org ftp://b").first().ok && !parseLinks(" ").first().ok, "a bad link spoils the list");

    i = kiwiParseStatus("status=active\nusers=7\nusers_max=8\nsnr=40,28\n", "KiwiSDR_v1.902");
    CHECK(i.snr == 28 && !i.full(), "Kiwi SNR (HF)");
    // The K1VL screenshot: 7/8 40,28; 8/8 40,27; 7/8 39,27; 0/8 37,29; 6/8 37,28.
    auto kiwi = [](int u, int snr) { Info f; f.ok = true; f.kind = "kiwi"; f.users = u; f.usersMax = 8; f.snr = snr; return f; };
    QVector<Info> pool = { kiwi(7, 28), kiwi(8, 27), kiwi(7, 27), kiwi(0, 29), kiwi(6, 28) };
    QVector<bool> none(5, false);
    CHECK(pickPool(pool, none, -1) == 3, "same SNR: the emptiest");
    QVector<bool> av = none; av[3] = true;
    CHECK(pickPool(pool, av, -1) == 4, "set aside: the next emptiest");
    pool[0].snr = 34;
    CHECK(pickPool(pool, none, -1) == 0, "clearly better SNR wins over users");
    pool[0].users = 8;
    CHECK(pickPool(pool, none, -1) == 3, "a full one is never picked");
    pool[4].users = 0;
    CHECK(pickPool(pool, none, 4) == 4 && pickPool(pool, none, -1) == 3, "a tie keeps the one in use");
    for (Info &f : pool) f.users = 8;
    CHECK(pickPool(pool, none, -1) == -1, "all full");
    CHECK(pickPool({ Info() }, { false }, -1) == -1, "no answer");

    // Only a sane sound rate and frame size are taken from a receiver.
    CHECK(kiwiAudioRate("12000") == 12000 && kiwiAudioRate("20250.5") == 20250, "Kiwi rates");
    CHECK(!kiwiAudioRate("1") && !kiwiAudioRate("1e300") && !kiwiAudioRate("nan") && !kiwiAudioRate("-12000") && !kiwiAudioRate(""),
          "Kiwi rates that cannot be");
    CHECK(kiwiDecodeSnd(QByteArray("SND") + QByteArray(2048, '\0')).ok
          && !kiwiDecodeSnd(QByteArray("SND") + QByteArray(1 << 20, '\0')).ok, "an oversized SND frame refused");
    CHECK(bandOf(3505000) == bandOf(3999000) && bandOf(14000000) != bandOf(18100000) && bandOf(24900000) != bandOf(28000000)
          && bandOf(7000000) != bandOf(10100000) && bandOf(21000000) != bandOf(24890000), "bands told apart");

    UberOpusState st;
    QByteArray h;
    h.append(char(0x03));                         // quality + metadata
    h.append("\x01\x00\x00\x00\x00\x00\x00\x00", 8);
    h.append(char(0xe0)); h.append(char(0x5d));   // uvarint 12000
    h.append(char(1));
    h.append(char(0x18)); h.append(char(0xfc));   // -1000 centi-dB = -10 dB
    h.append("\x00\x00", 2);
    h.append("OPUS");
    int off = uberOpusHeader(h, st);
    CHECK(off == 16 && st.rate == 12000 && st.channels == 1 && st.power == -1000, "Opus header, metadata");
    QByteArray d;
    d.append(char(0x00)); d.append(char(0x04)); d.append("X");   // delta +2
    CHECK(uberOpusHeader(d, st) == 2 && st.ts == 3, "Opus header, delta");
    UberOpusState fresh;
    CHECK(uberOpusHeader(d, fresh) == -1, "delta before metadata refused");
    CHECK(uberOpusHeader(QByteArray("\x80", 1), fresh) == -1, "unknown flags refused");

    // Gaps the server left (SAM: 20 ms packets 40-100 ms apart) are filled.
    UberOpusState g;
    g.ts = 1000000000ULL;
    CHECK(uberGapSamples(g, 960, 48000) == 0, "gap: first packet");
    g.ts += 20000000ULL;
    CHECK(uberGapSamples(g, 960, 48000) == 0, "gap: none between back-to-back packets");
    g.ts += 80000000ULL;                          // 60 ms left out
    CHECK(uberGapSamples(g, 960, 48000) == 2880, "gap: 60 ms filled");
    g.ts += 20000000ULL + 1000000ULL;             // 1 ms of clock rounding
    CHECK(uberGapSamples(g, 960, 48000) == 0, "gap: rounding ignored");
    g.ts -= 500000000ULL;                         // a step back: start over
    CHECK(uberGapSamples(g, 960, 48000) == 0, "gap: none after a step back");
    g.ts += 3000000000ULL;                        // over a second: a new stream
    CHECK(uberGapSamples(g, 960, 48000) == 0, "gap: none after a long break");

    if (failures) return 1;
    std::printf("remoterxprotocol: all passed\n");
    return 0;
}
