#!/usr/bin/env bash
#
# Fetches a real NASDAQ TotalView-ITCH 5.0 sample file.
#
# NASDAQ publishes sample files of complete trading days. They are large --
# several gigabytes compressed, tens of gigabytes expanded -- which is why they
# are gitignored and fetched on demand rather than committed.
#
# The engine is validated against synthetic data by default. This exists so it
# can also be run against a real session, where the message mix, the symbol
# distribution and above all the burst structure at the open and close are
# nothing like a synthetic Poisson stream.
#
set -uo pipefail

DEST=${DEST:-data}
BASE=${BASE:-https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH}
mkdir -p "$DEST"

echo "=== checking reachability of $BASE ==="
code=$(curl -s -m 30 -o /dev/null -w '%{http_code}' "$BASE/" || echo 000)
echo "  HTTP $code"

if [ "$code" != "200" ]; then
    cat <<'MSG'

  The sample archive is not reachable from here.

  This is expected in some environments: NASDAQ has moved these files between
  FTP and HTTPS endpoints over the years, and access is sometimes geofenced or
  blocked by a corporate proxy.

  To use real data, download a file manually and drop it in data/:

      https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/
      (files look like 01302020.NASDAQ_ITCH50.gz)

  Then:
      gunzip -c data/*.gz > data/sample.itch
      ./build/release/src/feedsim --replay data/sample.itch --rate 1000000

  The replay path itself is tested against a generated BinaryFILE in
  tests/, so it does not depend on this download working.
MSG
    exit 1
fi

echo
echo "=== available files ==="
curl -s -m 60 "$BASE/" | grep -oiP 'href="\K[^"]*ITCH50[^"]*' | head -20

echo
echo "Pick one and fetch it with:"
echo "  curl -o $DEST/sample.itch.gz '$BASE/<filename>'"
echo "  gunzip $DEST/sample.itch.gz"
