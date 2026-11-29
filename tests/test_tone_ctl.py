"""Tone controls on the IC-7610 (punch list 99, from 78). FUNC > TONE CTL
offers what the rig file declares: the IC-7610's file had only TBW. Its
CI-V reference guide (1A 05 Tone Control): SSB / AM / FM RX bass 0002 /
0005 / 0008 and treble 0003 / 0006 / 0009; SSB TX bass / treble 0013 /
0014; AM TX 0018 / 0019; FM TX 0020 / 0021 - all 00-10 (-5..+5). The
mock is an IC-7610."""
import json
import time

from test_web_login import _Reader, _ws, _ws_send

KEYS = ["ssbTxBass", "ssbTxTreble", "amTxBass", "amTxTreble", "fmTxBass", "fmTxTreble",
        "ssbRxBass", "ssbRxTreble", "amRxBass", "amRxTreble", "fmRxBass", "fmRxTreble",
        "ssbTxBw"]
ITEM = {"ssbRxBass": 0x02, "ssbRxTreble": 0x03, "amRxBass": 0x05, "amRxTreble": 0x06,
        "fmRxBass": 0x08, "fmRxTreble": 0x09, "ssbTxBass": 0x13, "ssbTxTreble": 0x14,
        "amTxBass": 0x18, "amTxTreble": 0x19, "fmTxBass": 0x20, "fmTxTreble": 0x21}


def _tone_ctls(reader, secs):
    for text in reader.frames(secs):
        m = json.loads(text)
        if isinstance(m.get("toneCtls"), list):
            return m["toneCtls"]
    return None


def test_ic7610_tone_controls(wfweb_instance, mock_radio):
    _, web_port = wfweb_instance
    st, sock, buf = _ws(web_port, None)
    assert " 101" in st, st
    try:
        ctls = _tone_ctls(_Reader(sock, buf), 10.0)
        assert ctls is not None, "no toneCtls in rigInfo"
        assert sorted(ctls) == sorted(KEYS), f"toneCtls: {ctls}"

        start = len(mock_radio.civ_log)
        # Each value differs, so a frame cannot match the wrong key's set.
        sets = {k: (i % 11) for i, k in enumerate(ITEM)}
        for k, v in sets.items():
            _ws_send(sock, {"cmd": "setToneCtl", "key": k, "value": v})
        time.sleep(3.0)
        frames = [bytes(f) for f in mock_radio.civ_log[start:]]
        missing = []
        for k, v in sets.items():
            bcd = ((v // 10) << 4) | (v % 10)
            want = bytes([0x1A, 0x05, 0x00, ITEM[k], bcd, 0xFD])
            if not any(f[4:] == want for f in frames):
                missing.append(f"{k}={v}: {want.hex(' ')}")
        assert not missing, "not sent to the radio as 1A 05:\n" + "\n".join(missing)
    finally:
        sock.close()
