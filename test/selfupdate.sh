#!/usr/bin/env bash
# A hardware test: push this firmware into the stand over bmcloud (a
# self-update job), wait for the reboot, then read the stand's own log
# stream back from the cloud. The verbs live in bmc.sh served by the cloud.
#
# In CI (env: BMCLOUD_API_TOKEN, DEVICE_NAME; run from the repo root):
#   curl -fsSL https://bmcloud.ru/bmc.sh -o test/bmc.sh
#   ./test/selfupdate.sh
#
# Locally (also from the repo root):
#   idf.py build                     # makes build/blackmagic-esp32c5.bin
#   export BMCLOUD_API_TOKEN=...     # the cloud web UI, Account tab
#   export DEVICE_NAME=...
#   ./test/selfupdate.sh
set -euo pipefail

lib="$(dirname "$0")"/bmc.sh
[ -f "$lib" ] || curl -fsSL "${BMCLOUD_URL:-https://bmcloud.ru}/bmc.sh" -o "$lib"
. "$lib"

fw="${1:-build/blackmagic-esp32c5.bin}"
[ -f "$fw" ] || { echo "no firmware at $fw, run idf.py build first" >&2; exit 1; }

bmc_use_device "${DEVICE_NAME:?set DEVICE_NAME}"
bmc_wait_online 30
epoch=$(bmc_socket_epoch)

bmc_flash "$fw" self
bmc_wait_reboot "$epoch" 180

# The first WSS after a reboot can be short-lived (Wi-Fi still settling) and
# a stream open is not replayed on reconnect: let the socket hold before opening.
sleep 10
bmc_wait_online 30
s=$(bmc_stream_open self)
bmc_stream_expect "$s" 'Log stream' 60
bmc_stream_close "$s"

echo 'selfupdate passed'
