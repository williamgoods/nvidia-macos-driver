#!/bin/sh
# Offline restore of what amd-relay/install.py replaced, for when macOS no longer starts.
# In Recovery: unlock and mount the data volume in Disk Utility, open Terminal, then
#   sh "/Volumes/<data volume>/Library/NullMoth/amd-relay/recover.sh" --volume "/Volumes/<data volume>"
# Add --check to verify the backup without writing. Uses only sh, cp, cmp, mv and rm.
# EFI, boot arguments, SIP and PAT are not touched. Restart afterwards.
set -u
volume=""; check=0
while [ $# -gt 0 ]; do
  case "$1" in
    --volume) volume=${2:-}; shift 2 ;;
    --check) check=1; shift ;;
    *) echo "usage: recover.sh --volume /Volumes/<data volume> [--check]"; exit 2 ;;
  esac
done
[ -n "$volume" ] && [ -d "$volume/Library/NullMoth/amd-relay/backup" ] || { echo "STOP: no amd-relay backup under '$volume'"; exit 2; }
base="$volume/Library/NullMoth/amd-relay"; list="$base/backup/restore.list"
[ -s "$list" ] || { echo "STOP: $list is missing or empty"; exit 2; }
tab=$(printf '\t')
# Pass 1: every backup file must exist and equal its second copy before anything is written.
while IFS="$tab" read -r key path; do
  [ -n "$key" ] || continue
  [ -f "$base/backup/$key" ] && cmp -s "$base/backup/$key" "$base/backup-mirror/$key" || { echo "STOP: backup of $path is missing or damaged; nothing written"; exit 3; }
  [ -d "$(dirname "$volume$path")" ] || { echo "STOP: $(dirname "$volume$path") does not exist; wrong volume?"; exit 3; }
done < "$list"
echo "backup verified: $(grep -c . "$list") files"
[ "$check" = 1 ] && exit 0
# Pass 2: copy beside the target, compare, then rename over it.
while IFS="$tab" read -r key path; do
  [ -n "$key" ] || continue
  target="$volume$path"
  cp "$base/backup/$key" "$target.amd-relay-restore" && cmp -s "$base/backup/$key" "$target.amd-relay-restore" \
    && mv -f "$target.amd-relay-restore" "$target" || { echo "FAILED at $path; files before it are restored, run again"; exit 4; }
  echo "restored $path"
done < "$list"
if [ -s "$base/backup/remove.list" ]; then
  while read -r path; do [ -n "$path" ] && rm -f "$volume$path" && echo "removed $path"; done < "$base/backup/remove.list"
fi
mv "$base" "$base-recovered-offline" && echo "done: previous drivers, kernel collection and service restored. Restart."
