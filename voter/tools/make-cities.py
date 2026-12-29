#!/usr/bin/env python3
"""Builds voter/data/cities.bin and countries.txt: the table the receiver
finder uses to name a receiver's country from its position (nearest city).

Data: GeoNames (https://www.geonames.org), CC BY 4.0, through the
geonamescache package:  pip install geonamescache && tools/make-cities.py

cities.bin: one 6-byte record per city of 15 000 people or more -
int16 LE latitude x 100, int16 LE longitude x 100, two letters of the
ISO 3166 country code."""
import struct
from pathlib import Path

import geonamescache

out = Path(__file__).resolve().parent.parent / "data"
gc = geonamescache.GeonamesCache()
rows = sorted((c["countrycode"], round(c["latitude"] * 100), round(c["longitude"] * 100))
              for c in gc.get_cities().values() if len(c["countrycode"]) == 2)
rows = sorted(set(rows))
with open(out / "cities.bin", "wb") as f:
    for cc, lat, lon in rows:
        f.write(struct.pack("<hh2s", lat, max(-18000, min(17999, lon)), cc.encode()))
used = {r[0] for r in rows}
names = {k: v["name"] for k, v in gc.get_countries().items()}
with open(out / "countries.txt", "w", encoding="utf-8") as f:
    for cc in sorted(used):
        f.write(f"{cc}\t{names.get(cc, cc)}\n")
print(len(rows), "cities,", len(used), "countries")
