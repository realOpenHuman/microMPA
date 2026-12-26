#!/bin/bash
# Runs in the MPA data directory under an unprivileged service account.
set -euo pipefail
umask 077
export TZ=Asia/Shanghai LC_ALL=C
sqlite=/opt/mpa/util/usr/bin/sqlite3
[[ -f agent.db && ! -L agent.db ]]
mkdir -p backups
[[ ! -L backups ]]
# Serialize publication and retention, including manual runs.
exec 9<backups
flock -n 9
name="mpa-$(date +%F).tar.gz"
stage=$(mktemp -d)
tmp=$(mktemp backups/.weekly-XXXXXXXX)
trap 'rm -rf -- "$stage"; rm -f -- "$tmp" "$tmp.ready"' EXIT
"$sqlite" -bail -cmd '.timeout 15000' -readonly agent.db ".backup '$stage/agent.db'"
# Make the snapshot portable without disclosing live OAuth/WeChat login sessions.
"$sqlite" -bail "$stage/agent.db" "DELETE FROM kv WHERE k IN ('wx_token','codex','context','deepseek','cursor','seen','used'); DELETE FROM inbox; DELETE FROM outbox; DELETE FROM approvals; VACUUM;"
[[ $("$sqlite" -readonly "$stage/agent.db" 'PRAGMA integrity_check') == ok ]]
parts=()
for dir in legacy media skills; do
  if [[ -d $dir && ! -L $dir ]]; then parts+=("$dir"); fi
done
tar --exclude='*.partial' --exclude='*.sqlite3-wal' --exclude='*.sqlite3-shm' -czf "$tmp" "${parts[@]}" -C "$stage" agent.db
chmod 600 "$tmp"
tar -tzf "$tmp" >/dev/null
sha=$(sha256sum "$tmp" | cut -d' ' -f1)
printf '%s  %s\n' "$sha" "$name" > "$tmp.ready"
mv -f -- "$tmp" "backups/$name"
mv -f -- "$tmp.ready" "backups/$name.ready"
(cd backups; sha256sum -c "$name.ready")

# Only retire earlier managed pairs after verifying the published replacement.
for old in backups/mpa-????-??-??.tar.gz; do
  base=${old##*/}
  [[ $base =~ ^mpa-[0-9]{4}-[0-9]{2}-[0-9]{2}\.tar\.gz$ && $base < $name ]] || continue
  [[ -f $old && ! -L $old && -f $old.ready && ! -L $old.ready ]] || continue
  [[ $(stat -c %s -- "$old.ready") -lt 512 ]] || continue
  read -r checksum marked extra < "$old.ready" || continue
  [[ $checksum =~ ^[0-9a-f]{64}$ && $marked == "$base" && -z $extra ]] || continue
  rm -- "$old" "$old.ready"
done
