#!/usr/bin/env bash
# Create a new disk beside its destination and publish it only after formatting succeeds.
set -euo pipefail
cd "$(dirname "$0")/.."
image=$1
system=$2
stage=$(mktemp -d "$(dirname "$image")/.userdata.XXXXXXXX")
trap 'rm -r -- "$stage"' EXIT
mkdir "$stage/root"
for list in boot/{data,app,zygote}.dirs "$system"/{vold,gatekeeper,keystore}.dirs; do
    while read -r name; do
        [[ "$name" == data/* && "$name" != *..* ]] || exit 1
        # installd creates package directories with the assigned app UID.
        [[ "$name" == data/user_de/0/* ]] && name=data/user_de/0
        mkdir -p "$stage/root/${name#data/}"
    done <"$list"
done
cp boot/webview-command-line "$stage/root/local/tmp/"
truncate -s 4G "$stage/disk"
chmod 600 "$stage/disk"
mkfs.f2fs -f -l userdata "$stage/disk" >/dev/null
sload.f2fs -f "$stage/root" "$stage/disk" >/dev/null
ln "$stage/disk" "$image"
