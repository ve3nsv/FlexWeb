Receiver Voter
==============

Listens to one frequency on several online SDR receivers at once and plays
the one with the best signal, changing only in pauses. It is FlexWeb's
receiver vote as a program of its own: no radio is needed, and nothing else
of FlexWeb is in it.

Receivers: KiwiSDR, Web-888, UberSDR, OpenWebRX.

Run it
------

- Windows: unzip, start `flexweb-voter.exe`.
- macOS (Apple chips): unzip, double-click `Receiver Voter.command`. The
  program is not signed by Apple, so macOS blocks each new download: in
  System Settings > Privacy & Security press Open Anyway, or in Terminal run
  `xattr -dr com.apple.quarantine` followed by the unzipped folder.
- Linux: `chmod +x ReceiverVoter-x86_64.AppImage`, then run it.

The page opens in your browser (http://localhost:8090/). Press START
LISTENING. Closing the program's window ends it.

Options: `--port N`, `--lan` (other devices on your network may open the
page; there is no login), `--no-browser`, `--logfile FILE`, `--no-log`.

What it does
------------

- FIND RECEIVERS: the program reads the public lists itself
  (receiverbook.de, rx-888.com, instances.ubersdr.org) and checks each
  receiver with one small status request, never audio. A site with several
  receivers (K1VL, N1NTE) is one entry; the vote uses whichever has a free
  channel. ADD BY LINK takes any receiver that is on no list. SORT: nearest
  (from MY GRID), best SNR, name, or country. The country is that of the
  city nearest the receiver's position, so right at a border it can be the
  neighbour's.
- VOTE: up to 8 receivers. Star = home receiver (kept while good enough),
  LOCK = play only that one. TRIM = dB added to a receiver's signal to
  noise when the vote compares, for one that sounds better (+) or worse (−)
  than its number.
- FAVOURITES: the heart (♡) beside any receiver keeps it on that tab, whether
  or not it is in your vote; ADD TO VOTE there puts it in.
- SIGNAL TO NOISE graph: every receiver over the last minute, the one played
  in blue, a dotted line where the vote changed. Point at it to read a
  moment; HIDE puts it away.
- AUTOMATIC RECEIVERS: keeps the chosen number listening, from the nearest
  good receivers on the lists. A receiver it added that goes offline is
  dropped. One that is full or refuses stays, with the receiver's own reason
  shown. Receivers you added or removed yourself are left as you set them.
- REC: MP3 of what is played, or a video that also shows which receiver
  was played when.
- Log: `voter.log` beside the program (in its data folder when that one
  cannot be written to; the first lines of the program's window say
  where), 5 MB at most, one older file kept. No
  passwords are written to it.

Receivers are contacted only while a page is listening.

Limits
------

- OpenWebRX receivers are shared: every listener hears the band its owner
  or another user chose. This program never changes that band; when it does
  not cover your frequency the receiver waits and says so. Automatic mode
  does not pick OpenWebRX receivers.
- WebSDR (websdr.org) and PhantomSDR are not supported.
- Noise reduction (top bar, and Settings): FlexWeb's own NNR (Standard / Premium) and NR2, applied after the vote. A computer too slow for Premium is given Standard, then NR2, by itself. For voice only.
- A site's receivers are grouped by address. If they are on different
  antennas, the one with the best HF signal and a free channel is used.

Build
-----

Needs Qt 5.15 (Core, Network, WebSockets) and Opus.

    cd voter && qmake voter.pro && make          # Linux, macOS (brew install qt@5 opus)
    qmake voter.pro "VCPKG_DIR=C:/vcpkg/installed/x64-windows" && nmake release   # Windows, vcpkg install opus

Test: `pytest voter/tests/test_voter.py` (mock receivers, no internet).
The GitHub workflow "Receiver Voter" builds the three downloads.

The city table behind the country names (`data/cities.bin`, made by
`tools/make-cities.py`) is from GeoNames (https://www.geonames.org),
CC BY 4.0.

`src/rxvoter.cpp`, `src/remoterx.cpp` and `src/remoterxprotocol.cpp` are
FlexWeb's own files, compiled from where they are.
