#!/usr/bin/env bash
# integration.sh - unwaked against real file systems, run as root (CI runner).
#
# Stand-ins for an Unraid box: three loop-mounted XFS images as disk1, disk2 and
# a pool, mergerfs over them as shfs at $T/mnt/user, and a second mergerfs
# ($T/ref) to compare against. "Would this have spun a disk up?" is answered by
# the block-layer read counters of the loop devices after the XFS buffer cache
# was dropped (drop_caches with vfs_cache_pressure=0: what reclaim does on the
# real box).
#
# Usage: sudo tests/integration.sh path/to/unwaked
set -uo pipefail

BIN="$(realpath "${1:-usr/local/sbin/unwaked}")"
DEFAULTS="$(realpath usr/local/emhttp/plugins/unwake/unwake.cfg.default)"
T=/tmp/uwtest
FAILS=0
PASSES=0

say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
ok()   { PASSES=$((PASSES + 1)); printf '  \033[32mok\033[0m   %s\n' "$*"; }
fail() { FAILS=$((FAILS + 1));  printf '  \033[31mFAIL\033[0m %s\n' "$*"; }
check() { local what="$1"; shift; if "$@"; then ok "$what"; else fail "$what"; fi; }

cleanup() {
    pkill -f "$BIN" 2>/dev/null; sleep 1; pkill -9 -f "$BIN" 2>/dev/null
    pkill -f "$T/ioctl-fs" 2>/dev/null
    for _ in 1 2 3; do for m in $(awk -v t="$T" '$2 ~ "^"t {print $2}' /proc/mounts | sort -r); do umount -l "$m" 2>/dev/null; done; done
    for l in $(losetup -a | grep "$T" | cut -d: -f1); do losetup -d "$l"; done
    rm -rf "$T"
}

setup() {
    cleanup
    mkdir -p "$T"/{img,mnt/user,ref,run}
    for d in cache disk1 disk2; do
        truncate -s 300M "$T/img/$d.img"
        mkfs.xfs -q "$T/img/$d.img"
        mkdir -p "$T/mnt/$d"
        mount -o loop "$T/img/$d.img" "$T/mnt/$d"
    done
    # a share on both disks, one on the pool, one excluded
    for d in disk1 disk2; do
        mkdir -p "$T/mnt/$d/media/shows" "$T/mnt/$d/media/movies/$d-only"
        for i in $(seq 1 40); do echo "$d $i" > "$T/mnt/$d/media/shows/ep-$d-$i.mkv"; done
        for i in $(seq 1 5); do mkdir -p "$T/mnt/$d/media/deep/a/b/c/d/e/f/g/$d-$i"; echo x > "$T/mnt/$d/media/deep/a/b/c/d/e/f/g/$d-$i/file"; done
    done
    echo both-disks > "$T/mnt/disk1/media/movies/same-name.txt"
    mkdir -p "$T/mnt/cache/docs/notes" "$T/mnt/cache/media/shows" "$T/mnt/disk1/excluded/x"
    echo pool > "$T/mnt/cache/media/shows/on-pool.mkv"
    for i in $(seq 1 20); do echo "note $i" > "$T/mnt/cache/docs/notes/n$i.txt"; done
    setfattr -n user.DOSATTRIB -v archive "$T/mnt/disk1/media/shows/ep-disk1-1.mkv"
    setfacl -d -m u:nobody:rx "$T/mnt/disk1/media/movies/disk1-only"     # a default ACL Samba reads per folder
    dd if=/dev/urandom of="$T/mnt/disk2/media/movies/big.bin" bs=1M count=20 status=none
    # a mount fanotify can't watch, below a disk (Docker overlay, Unassigned Devices, ...)
    mkdir -p "$T/mnt/disk1/media/tmpmnt"
    mount -t tmpfs tmpfs "$T/mnt/disk1/media/tmpmnt"
    echo t > "$T/mnt/disk1/media/tmpmnt/in-tmpfs"
    # Unraid share settings: docs lives on the (SSD) pool only
    mkdir -p "$T/shares"
    printf 'shareUseCache="only"\nshareCachePool="cache"\n' > "$T/shares/docs.cfg"
    printf 'shareUseCache="yes"\nshareCachePool="cache"\n' > "$T/shares/media.cfg"
    # appdata: pool-only by its settings, but with leftovers on disk2
    mkdir -p "$T/mnt/cache/appdata/app" "$T/mnt/disk2/appdata/old-leftover"
    printf 'shareUseCache="only"\nshareCachePool="cache"\n' > "$T/shares/appdata.cfg"
    # excl: one of Unraid's exclusive shares ("Permit exclusive shares" on, pool only, nothing on
    # the array). shfs shows it as a symlink to the pool; here a branch in front of mergerfs that
    # only holds that link (NC: nothing is created there)
    mkdir -p "$T/mnt/cache/excl/data" "$T/links"
    mount -t tmpfs -o size=1m tmpfs "$T/links"   # its own file system: /tmp's free space moves, and mergerfs adds it to every share's
    echo exclusive > "$T/mnt/cache/excl/data/f.txt"
    printf 'shareUseCache="only"\nshareCachePool="cache"\n' > "$T/shares/excl.cfg"
    printf 'shareUserExclusive="yes"\n' > "$T/share.cfg"
    ln -s "$T/mnt/cache/excl" "$T/links/excl"
    chown -R 99:100 "$T/mnt/disk1/media" "$T/mnt/disk2/media" "$T/mnt/cache"
    sync

    local opts="allow_other,use_ino,cache.files=off,category.create=ff,minfreespace=0,dropcacheonclose=false"
    local branches="$T/links=NC:$T/mnt/cache:$T/mnt/disk1:$T/mnt/disk2"
    mergerfs -o "$opts" "$branches" "$T/mnt/user"
    mergerfs -o "$opts" "$branches" "$T/ref"
    cat > "$T/unwake.cfg" <<EOF
SERVICE="enabled"
LOG_LEVEL="debug"
HARVEST="yes"
DATA_PATH="direct"
EXCLUDED_SHARES="excluded"
VERIFY="no"
EOF
    sysctl -q vm.vfs_cache_pressure=100   # drop_caches then also drops dentries, inodes and XFS buffers
}

start_unwake() {
    rm -f "$T/run/ready"
    "$BIN" --mountpoint "$T/mnt/user" --config "$T/unwake.cfg" --defaults "$DEFAULTS" --log "$T/unwake.log" --verify-log "$T/verify.log" --run-dir "$T/run" \
           --shares-dir "$T/shares" --branch "cache=$T/mnt/cache,ssd" --branch "disk1=$T/mnt/disk1" --branch "disk2=$T/mnt/disk2" &
    SUP=$!
    for _ in $(seq 1 50); do [ -f "$T/run/ready" ] && break; sleep 0.2; done
    [ -f "$T/run/ready" ]
}

worker_pid() { cat "$T/run/ready" 2>/dev/null; }
top_fstype() { awk -v m="$T/mnt/user" '$5 == m {t=$0} END {split(t, a, " - "); split(a[2], b, " "); print b[1]}' /proc/self/mountinfo; }
stat_json() { python3 -c "import json,sys; d=json.load(open('$T/run/status.json')); print(eval(sys.argv[1]))" "$1"; }
wait_harvest() {
    for _ in $(seq 1 100); do
        sleep 0.3
        [ "$(stat_json "all(b['harvested'] or not b['up'] for b in d['branches'])")" = True ] && return 0
    done
    return 1
}
reads() {   # reads of the loop devices behind the given disks
    local n=0 d dev
    for d in "$@"; do
        dev=$(findmnt -n -o SOURCE "$T/mnt/$d"); dev=${dev#/dev/}
        n=$((n + $(awk '{print $1}' "/sys/block/$dev/stat")))
    done
    echo $n
}
# XFS frees a buffer only once its LRU reference reaches 0: one pass isn't enough
drop() { sync; for _ in 1 2 3 4 5; do echo 3 > /proc/sys/vm/drop_caches; done; sleep 0.5; }
# a directory's size depends on which disk shfs takes it from: compared for files only
listing() { (cd "$1" && find . -path ./excluded -prune -o -printf '%P|%y|%m|%U|%G|' -a \( -type d -printf '\n' -o -printf '%s\n' \) | sort); }
same_listing() { diff <(listing "$T/ref") <(listing "$T/mnt/user") > "$T/diff.txt" || { head -30 "$T/diff.txt" | sed "s/^/    /"; return 1; }; }
browse() {   # what a client does: list, stat, read xattrs, probe names that don't exist
    # media/tmpmnt is a mount Unwake leaves to shfs on purpose: not part of this
    (cd "$T/mnt/user" && find media docs -path media/tmpmnt -prune -o -printf '%p %s %m\n' >/dev/null &&
     getfattr -R -d media/shows media/movies media/deep docs >/dev/null 2>&1;
     getfattr --no-dereference --absolute-names -n system.LOCATIONS media/* media/shows/* >/dev/null 2>&1;   # File Manager
     for p in media/shows/desktop.ini media/movies/Thumbs.db docs/notes/.DS_Store; do stat "$p" >/dev/null 2>&1; done; true)
}

trap cleanup EXIT
say "setup"
setup
check "mergerfs mounted as the shfs stand-in" test "$(top_fstype)" = "fuse.mergerfs"

say "start"
: > "$T/unwake.log"; chmod 666 "$T/unwake.log"   # as an older version could leave it
check "unwaked starts and mounts on top" start_unwake
check "top mount is fuse.unwake" test "$(top_fstype)" = "fuse.unwake"
grep -E 'File data|Branch|Watching' "$T/unwake.log" | sed 's/^/  log: /'
check "harvest of all branches completes" wait_harvest

say "smoke"
stat "$T/mnt/user/media" >/dev/null; ls "$T/mnt/user/media/shows" | head -3
getfattr -d "$T/mnt/user/media/shows/ep-disk1-1.mkv"; getfattr -d "$T/ref/media/shows/ep-disk1-1.mkv"
sleep 2.2; cat "$T/run/status.json"; tail -5 "$T/unwake.log"
check "state files are not writable by others (the worker runs with umask 0)" bash -c "test \"\$(stat -c %a '$T/run/status.json' '$T/run/ready' '$T/run'/mount.* | sort -u)\" = 644"
check "free space of a share is shfs's for that share" test "$(stat -f -c '%b %a' "$T/mnt/user/docs/notes")" = "$(stat -f -c '%b %a' "$T/ref/docs/notes")"

say "a file open more than once at a time (one passthrough backing per file)"
F="$T/mnt/user/media/shows/twice.txt"
echo twice > "$F"
exec 8< "$F"
check "a second reader opens it while the first holds it" bash -c "grep -q twice '$F'"
check "and a third while two are open" bash -c "exec 9< '$F'; grep -q twice <&9 && grep -q twice '$F'"
exec 8<&-
exec 8>> "$F"
check "a reader while it's open for writing" bash -c "grep -q twice '$F'"
echo again >&8
check "the writer writes on, readers see it" bash -c "exec 9< '$F'; grep -q again <&9"
exec 8>&-
check "after the last close it opens fresh" bash -c "grep -q again '$F'"
exec 8< "$F"
check "a writer opens it while a reader holds it (read-write backing)" bash -c "echo third >> '$F'"
check "and the reader reads what was written" bash -c "grep -q third <&8"
exec 8<&-

say "files smbd reads: unwaked reads them, so their reads show on the disk (sendfile)"
# A sendfile through passthrough reads the disk file without a read event on it (Unspin
# wouldn't count it). The helper runs as "smbd" (comm comes from the symlink's name),
# sendfiles the /mnt/user file to a copy and counts IN_ACCESS on the disk file; with a
# third argument it runs that command while holding its own open of the file.
cat > "$T/sendfile.py" <<'PY'
import ctypes, os, struct, subprocess, sys
src, disk, out = sys.argv[1], sys.argv[2], sys.argv[3]
libc = ctypes.CDLL(None, use_errno=True)
ino = libc.inotify_init1(os.O_NONBLOCK)
libc.inotify_add_watch(ino, disk.encode(), 0x1)   # IN_ACCESS
fd = os.open(src, os.O_RDONLY)
if len(sys.argv) > 4 and subprocess.run(sys.argv[4:]).returncode: sys.exit(3)
o = os.open(out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
off, size = 0, os.fstat(fd).st_size
while off < size:
    n = os.sendfile(o, fd, off, size - off)
    if n <= 0: break
    off += n
n = 0
try:
    while True:
        b = os.read(ino, 65536)
        n += len(b) // 16   # no names: watched file itself
except BlockingIOError: pass
print(n)
PY
ln -sf "$(command -v python3)" "$T/smbd"
D="$T/mnt/disk2/media/movies/big.bin"; S="$T/mnt/user/media/movies/big.bin"
n=$("$T/smbd" -I "$T/sendfile.py" "$S" "$D" "$T/sent.bin")
check "smbd's sendfile reads the file intact" cmp -s "$D" "$T/sent.bin"
check "and the disk file reports the reads ($n events)" test "${n:-0}" -gt 0
n=$(python3 -I "$T/sendfile.py" "$S" "$D" "$T/sent.bin")
echo "  (another program's sendfile: $n events - 0 where the kernel does passthrough)"
exec 8< "$S"
check "smbd opens a file another reader holds (passthrough) and reads it" bash -c "'$T/smbd' -I '$T/sendfile.py' '$S' '$D' '$T/sent.bin' >/dev/null && cmp -s '$D' '$T/sent.bin'"
exec 8<&-
check "another reader opens a file smbd holds" "$T/smbd" -I "$T/sendfile.py" "$S" "$D" "$T/sent.bin" cmp -s "$D" "$S"
rm -f "$T/sent.bin"

say "requests waiting for a disk: listed for Unspin (who sent them)"
# test-slow-setxattr holds a setxattr 2.5 s after it was passed on, like a disk spinning up
I="$T/run/unwaked.inflight"
echo x > "$T/mnt/disk2/media/movies/disk2-only/flag"; chown 99:100 "$T/mnt/disk2/media/movies/disk2-only/flag"; sleep 1.5
check "no list while nothing waits" test ! -e "$I"
echo 2500 > "$T/run/test-slow-setxattr"
"$T/smbd" -I -c 'import os, sys; os.setxattr(sys.argv[1], "user.DOSATTRIB", b"x")' "$T/mnt/user/media/movies/disk2-only/flag" &
P=$!
for _ in $(seq 1 30); do [ -s "$I" ] && break; sleep 0.1; done
L=$(cat "$I" 2>/dev/null)
W=$(printf '%s\n' "$L" | awk -F'\t' '$3 == "setxattr" {print $1}' | head -1)
G=$(awk '/^Tgid:/ {print $2}' /proc/"${W:-0}"/status 2>/dev/null)    # while smbd still waits
rm -f "$T/run/test-slow-setxattr"; wait $P
printf '%s\n' "$L" | sed 's/^/    /'
check "the header names this unwaked" test "$(printf '%s\n' "$L" | head -1)" = "unwake-inflight 1 $(worker_pid)"
check "the waiting setxattr comes from smbd's thread" test "$G" = "$P"
check "sent straight to its disk, with the disk and path" bash -c "printf '%s\n' \"\$1\" | awk -F'\t' -v d='$T/mnt/disk2' '\$3 == \"setxattr\" && \$4 == \"direct\" && \$5 == d && \$6 == \"/media/movies/disk2-only/flag\" && \$2 ~ /^[0-9]{13}\$/' | grep -q ." _ "$L"
check "the attribute is set on that disk" test "$(getfattr --absolute-names --only-values -n user.DOSATTRIB "$T/mnt/disk2/media/movies/disk2-only/flag")" = x
sleep 1
check "gone once answered" test ! -e "$I"
# a share's own folder is on several disks: passed to shfs, no one disk
echo 2500 > "$T/run/test-slow-setxattr"
"$T/smbd" -I -c 'import os, sys; os.setxattr(sys.argv[1], "user.unwaketest", b"x")' "$T/mnt/user/media" &
P=$!
for _ in $(seq 1 30); do [ -s "$I" ] && break; sleep 0.1; done
L=$(cat "$I" 2>/dev/null)
rm -f "$T/run/test-slow-setxattr"; wait $P
setfattr -x user.unwaketest "$T/mnt/user/media" 2>/dev/null
printf '%s\n' "$L" | sed 's/^/    /'
check "a request passed to shfs is listed as such, with no disk" bash -c "printf '%s\n' \"\$1\" | awk -F'\t' '\$3 == \"setxattr\" && \$4 == \"shfs\" && \$5 == \"\" && \$6 == \"/media\"' | grep -q ." _ "$L"
sleep 1
check "gone again" test ! -e "$I"
# a read-only open straight on its disk: listed while the open itself waits (before, only once it was done)
echo 2500 > "$T/run/test-slow-open-direct"
"$T/smbd" -I -c 'import sys; open(sys.argv[1], "rb").close()' "$T/mnt/user/media/movies/disk2-only/flag" &
P=$!
for _ in $(seq 1 30); do [ -s "$I" ] && break; sleep 0.1; done
L=$(cat "$I" 2>/dev/null)
rm -f "$T/run/test-slow-open-direct"; wait $P
printf '%s\n' "$L" | sed 's/^/    /'
check "a direct open is listed while it waits, with its disk and path" bash -c "printf '%s\n' \"\$1\" | awk -F'\t' -v d='$T/mnt/disk2' '\$3 == \"open\" && \$4 == \"direct\" && \$5 == d && \$6 == \"/media/movies/disk2-only/flag\"' | grep -q ." _ "$L"
sleep 1
check "gone after the open" test ! -e "$I"
check "the threads are named by role (requests: uw-req, change events: uw-events)" bash -c "grep -qx uw-req /proc/$(worker_pid)/task/*/comm && grep -qx uw-events /proc/$(worker_pid)/task/*/comm"
check "the process keeps its name" test "$(cat /proc/$(worker_pid)/comm)" = unwaked
check "counted as an xattr request sent to its disk" test "$(stat_json "d['xattr_direct'] > 0")" = True

say "requests that reached a sleeping disk: listed by FUSE request ID for Unspin"
A="$T/run/unwaked.asleep"
F="/media/movies/disk2-only/flag"
check "no such list while every disk is up" test ! -e "$A"
echo disk2 > "$T/run/test-spundown"; sleep 2.5
TR=/sys/kernel/tracing; [ -d "$TR/events/fuse/fuse_request_send" ] || TR=
if [ -n "$TR" ]; then echo > "$TR/trace"; echo 1 > "$TR/events/fuse/fuse_request_send/enable"; fi
"$T/smbd" -I -c 'import os, sys; os.setxattr(sys.argv[1], "user.DOSATTRIB", b"y")' "$T/mnt/user$F" & P1=$!; wait $P1
"$T/smbd" -I -c 'import sys; f = open(sys.argv[1], "rb"); f.read(); f.close()' "$T/mnt/user$F" & P2=$!; wait $P2
"$T/smbd" -I -c 'import os, sys; os.setxattr(sys.argv[1], "user.unwaketest", b"x")' "$T/mnt/user/media" & P3=$!; wait $P3
setfattr -n user.DOSATTRIB -v z "$T/mnt/user/media/movies/disk1-only" 2>/dev/null     # disk1 is up: not listed
if [ -n "$TR" ]; then echo 0 > "$TR/events/fuse/fuse_request_send/enable"; KT=$(cat "$TR/trace"); fi
setfattr -x user.unwaketest "$T/mnt/user/media" 2>/dev/null
sleep 1.2
L=$(cat "$A" 2>/dev/null)
printf '%s\n' "$L" | sed 's/^/    /'
row() { printf '%s\n' "$L" | awk -F'\t' "$1" | head -1; }
check "the header names this unwaked" test "$(printf '%s\n' "$L" | head -1)" = "unwake-asleep 1 $(worker_pid)"
check "a fast setxattr straight to the sleeping disk: ID, caller, times, disk, path" test -n "$(row "\$2 == $P1 && \$1 ~ /^[0-9]+\$/ && \$1 > 0 && \$3 ~ /^[0-9]{13}\$/ && \$4 >= \$3 && \$5 == \"setxattr\" && \$6 == \"direct\" && \$7 == \"$T/mnt/disk2\" && \$8 == \"$F\"")"
check "the open of a file on it" test -n "$(row "\$2 == $P2 && \$5 == \"open\" && \$6 == \"direct\" && \$7 == \"$T/mnt/disk2\" && \$8 == \"$F\"")"
check "a read of an open file on it (smbd's reads come through unwaked)" test -n "$(row "\$2 == $P2 && \$5 == \"read\" && \$6 == \"direct\" && \$7 == \"$T/mnt/disk2\" && \$8 == \"$F\"")"
check "a request to shfs names only the sleeping disks with the folder" test -n "$(row "\$2 == $P3 && \$5 == \"setxattr\" && \$6 == \"shfs\" && \$7 == \"$T/mnt/disk2\" && \$8 == \"/media\"")"
check "nothing for a disk that is up" test -z "$(row '$8 ~ /disk1-only/')"
check "each request listed once" test "$(printf '%s\n' "$L" | tail -n +2 | cut -f1 | sort | uniq -d | wc -l)" = 0
if [ -n "$TR" ]; then
    R=$(row "\$2 == $P1" | cut -f1)
    check "the ID is the kernel's (fuse_request_send req)" bash -c "printf '%s\n' \"\$1\" | grep -E 'smbd-$P1 .*fuse_request_send:.* req $R ' | grep -q ." _ "$KT"
else
    echo "  (no fuse trace events in this kernel: the ID isn't compared with the kernel's)"
fi
rm -f "$T/run/test-spundown"; sleep 2.5
N=$(printf '%s\n' "$L" | wc -l)
"$T/smbd" -I -c 'import os, sys; os.setxattr(sys.argv[1], "user.DOSATTRIB", b"w")' "$T/mnt/user$F"
sleep 1.2
check "once the disk is up: nothing new, the entries are kept" test "$(wc -l < "$A" 2>/dev/null)" = "$N"
echo disk2 > "$T/run/test-spundown"; sleep 2.5
"$T/smbd" -I -c 'import os, sys
for i in range(100): os.setxattr(sys.argv[1], "user.DOSATTRIB", b"a")' "$T/mnt/user$F" & P4=$!; wait $P4
"$T/smbd" -I -c 'import os, sys
for i in range(4100): os.setxattr(sys.argv[1], "user.DOSATTRIB", b"b")' "$T/mnt/user$F" & P5=$!; wait $P5
sleep 1.2
L=$(cat "$A" 2>/dev/null)
cnt() { printf '%s\n' "$L" | awk -F'\t' "$1" | wc -l; }
check "asleep again: the entries of the earlier sleep are dropped" test "$(cnt "\$2 == $P1 || \$2 == $P2 || \$2 == $P3")" = 0
check "a busy sleep keeps the first 4096 requests per disk (they explain the spin-up), not the newest" test "$(cnt "\$2 == $P4")/$(cnt "\$2 == $P5")" = "100/3996"
rm -f "$T/run/test-spundown"; sleep 2.5

say "a folder's times after a name in it is removed while its disk counts as asleep (disks.ini lags the spin-up)"
DD="$T/mnt/disk2/media/movies/disk2-only"
echo x > "$DD/to-remove"; sleep 2
echo disk2 > "$T/run/test-spundown"; sleep 2.5
rm "$T/mnt/user/media/movies/disk2-only/to-remove"
sleep 2
check "the folder's mtime and ctime are the disk's" test "$(stat -c '%.9Y %.9Z' "$T/mnt/user/media/movies/disk2-only")" = "$(stat -c '%.9Y %.9Z' "$DD")"
rm -f "$T/run/test-spundown"; sleep 2.5

say "detection"
check "caching stays on with a tmpfs mount below a disk" test "$(stat_json "d['caching']")" = 1
check "that mount is passed through" grep -q 'Not cached: media/tmpmnt' "$T/unwake.log"
check "SSD-pool-only share passed through" grep -q 'Passed to shfs, not kept in RAM: docs, excl, excluded$' "$T/unwake.log"
check "SSD-pool-only share with leftovers on an array disk kept in RAM" grep -q 'appdata lives on an SSD pool, but disk2 holds folders of it - kept in RAM' "$T/unwake.log"
check "status reports why" test "$(stat_json "d['pool_only']['appdata']['on']")" = "['disk2']"

say "listings"
check "union listing equals shfs" same_listing
check "file on two disks listed once" test "$(ls "$T/mnt/user/media/movies" | grep -c same-name.txt)" = 1
check "file content" test "$(cat "$T/mnt/user/media/shows/on-pool.mkv")" = pool
check "big file reads intact" cmp -s "$T/mnt/disk2/media/movies/big.bin" "$T/mnt/user/media/movies/big.bin"
# POSIX ACLs come from the cached set, other system.* ones from shfs (shfs's system.LOCATIONS isn't listed)
check "missing ACL of a file answered as through shfs itself" bash -c "test \"\$(getfattr --absolute-names --only-values -n system.posix_acl_access '$T/mnt/user/media/shows/ep-disk1-1.mkv' 2>&1 | sed 's|$T/mnt/user|X|')\" = \"\$(getfattr --absolute-names --only-values -n system.posix_acl_access '$T/ref/media/shows/ep-disk1-1.mkv' 2>&1 | sed 's|$T/ref|X|')\""
check "system.LOCATIONS of a share from RAM" test "$(getfattr --absolute-names --only-values -n system.LOCATIONS "$T/mnt/user/media")" = "cache,disk1,disk2"
check "system.LOCATIONS of a file from RAM" test "$(getfattr --absolute-names --only-values -n system.LOCATIONS "$T/mnt/user/media/movies/same-name.txt")" = "disk1"
check "system.LOCATION is the first" test "$(getfattr --absolute-names --only-values -n system.LOCATION "$T/mnt/user/media/shows")" = "cache"
check "xattr visible" test "$(getfattr --only-values -n user.DOSATTRIB "$T/mnt/user/media/shows/ep-disk1-1.mkv")" = archive

say "no disk reads once cached (the point of Unwake)"
sleep 1.5   # the atime re-reads of the files read above are done (they'd read after the drop)
browse; browse
grep xfs_buf /proc/slabinfo | awk '{print "  xfs_buf before drop: " $2}'
drop
grep xfs_buf /proc/slabinfo | awk '{print "  xfs_buf after drop:  " $2}'
r0=$(reads disk1 disk2)
browse
r1=$(reads disk1 disk2)
check "browse after cache drop: 0 array reads (got $((r1 - r0)))" test "$r1" -eq "$r0"
drop
r0=$(reads disk1 disk2)
(cd "$T/ref" && find media -printf '%p %s\n' >/dev/null)
r1=$(reads disk1 disk2)
sleep 2.2   # status.json is written every 2 s
check "control: the same browse through shfs reads the disks ($((r1 - r0)) reads)" test "$r1" -gt "$r0"
echo "  counters: $(stat_json "{k: d[k] for k in ('lookup_hit','lookup_neg','lookup_miss','getattr_hit','getattr_miss','readdir_hit','readdir_miss','xattr_hit','xattr_miss','open_direct','open_shfs','dirs','entries','rss_kb')}")"
check "negative lookups answered from cache" test "$(stat_json "d['lookup_neg']")" -gt 0

say "changes outside Unwake (straight to a disk, like the mover)"
echo new > "$T/mnt/disk2/media/shows/oob-new.mkv"
mkdir -p "$T/mnt/disk2/media/shows/oob-dir/sub"; echo y > "$T/mnt/disk2/media/shows/oob-dir/sub/f"
rm "$T/mnt/disk1/media/shows/ep-disk1-2.mkv"
mv "$T/mnt/disk2/media/shows/ep-disk2-3.mkv" "$T/mnt/disk2/media/shows/renamed.mkv"
echo grown >> "$T/mnt/disk1/media/shows/ep-disk1-4.mkv"
cp "$T/mnt/cache/media/shows/on-pool.mkv" "$T/mnt/disk1/media/shows/on-pool.mkv"; rm "$T/mnt/cache/media/shows/on-pool.mkv"   # mover
rmdir "$T/mnt/disk1/media/deep/a/b/c/d/e/f/g/disk1-5" 2>/dev/null || rm -r "$T/mnt/disk1/media/deep/a/b/c/d/e/f/g/disk1-5"
sleep 2
echo "  events seen: $(stat_json "d['events']")"; grep -E 'open_by_handle|ERROR' "$T/unwake.log" | head -4 | sed 's/^/  log: /'
check "listing follows out-of-band changes" same_listing
check "moved file still readable" test "$(cat "$T/mnt/user/media/shows/on-pool.mkv")" = pool

say "changes through unwake"
U="$T/mnt/user/media"
check "create + write" bash -c "echo hello > '$U/shows/inband.txt'"
check "read back" test "$(cat "$U/shows/inband.txt")" = hello
check "owner is the caller" bash -c "setpriv --reuid=99 --regid=100 --clear-groups touch '$U/shows/by-nobody' && test \$(stat -c %u '$U/shows/by-nobody') = 99"
# fanotify reads a new name maybe before unwake's chown or the writes after it; what unwake
# shows right after (the kernel's caches dropped, so from the tree) must be the final state
newest_wins() {
    local i n="$U/shows/race" bad=0
    head -c 4194304 /dev/urandom > "$T/race-src"
    for i in $(seq 1 20); do
        setpriv --reuid=99 --regid=100 --clear-groups bash -c "
            mkdir -p '$n/$i/a/b' && mkdir '$n/$i/a/b/locks' && ln -s x '$n/$i/l' && cp '$T/race-src' '$n/$i/f'" || bad=1
        echo 2 > /proc/sys/vm/drop_caches
        [ "$(stat -c %u:%g "$n/$i/a/b")" = 99:100 ] || { echo "    $i: folder $(stat -c %u:%g "$n/$i/a/b")"; bad=1; }
        [ "$(stat -c %u:%g "$n/$i/l")" = 99:100 ] || { echo "    $i: symlink $(stat -c %u:%g "$n/$i/l")"; bad=1; }
        [ "$(stat -c %s "$n/$i/f")" = 4194304 ] || { echo "    $i: size $(stat -c %s "$n/$i/f")"; bad=1; }
        cmp -s "$T/race-src" "$n/$i/f" || { echo "    $i: content differs"; bad=1; }
    done
    rm -rf "$n" "$T/race-src"
    return $bad
}
check "new names: owner and size right away (20 rounds)" newest_wins
# a slow writer: the kernel looks the name up again every second and takes the size in the
# reply as the truth; a size from the tree (0 from the create) cut the file (Claude installer)
slow_writer() {
    local dir="$1" f="$1/slow" bad=0 i s
    head -c 4194304 /dev/urandom > "$T/slow-src"
    exec 3>"$f"
    for i in 1 2 3 4; do
        dd if="$T/slow-src" bs=1M skip=$((i - 1)) count=1 status=none >&3
        sleep 1.2
        s=$(stat -c %s "$f"); [ "$s" = $((i * 1048576)) ] || { echo "    round $i: stat $s"; bad=1; }
        s=$(ls -l "$dir" | awk '$NF == "slow" {print $5}'); [ "$s" = $((i * 1048576)) ] || { echo "    round $i: ls $s"; bad=1; }
    done
    exec 3>&-
    cmp -s "$T/slow-src" "$f" || { echo "    read back right after close: $(stat -c %s "$f") bytes"; bad=1; }
    rm -f "$f" "$T/slow-src"
    return $bad
}
check "slow writer: size by path and read back right" slow_writer "$U/shows"
check "slow writer on a pool-only share" slow_writer "$T/mnt/user/docs/notes"
check "mkdir + rename dir" bash -c "mkdir -p '$U/newdir/inner' && echo z > '$U/newdir/inner/z' && mv '$U/newdir' '$U/moved-dir'"
check "rename file over another" bash -c "echo a > '$U/shows/a' && echo b > '$U/shows/b' && mv '$U/shows/a' '$U/shows/b' && test \$(cat '$U/shows/b') = a"
check "chmod" bash -c "chmod 600 '$U/shows/inband.txt' && test \$(stat -c %a '$U/shows/inband.txt') = 600"
check "truncate" bash -c "truncate -s 2 '$U/shows/inband.txt' && test \$(stat -c %s '$U/shows/inband.txt') = 2"
check "setfattr" bash -c "setfattr -n user.x -v 1 '$U/shows/inband.txt' && test \$(getfattr --only-values -n user.x '$U/shows/inband.txt') = 1"
check "append grows size while open" bash -c "exec 3>>'$U/shows/inband.txt'; echo more >&3; s=\$(stat -c %s '$U/shows/inband.txt'); exec 3>&-; test \$s -gt 2"
check "umask 000: file 666, folder 777" bash -c "umask 000; touch '$U/shows/m-file' && mkdir '$U/shows/m-dir' && test \$(stat -c %a '$U/shows/m-file') = 666 && test \$(stat -c %a '$U/shows/m-dir') = 777"
check "umask 022 still applies" bash -c "umask 022; touch '$U/shows/m-file2' && test \$(stat -c %a '$U/shows/m-file2') = 644"
check "change inside the unwatched mount shows up" bash -c "echo u > '$T/mnt/disk1/media/tmpmnt/later' && sleep 1.2 && test -e '$U/tmpmnt/later'"
check "unlink" bash -c "rm '$U/shows/by-nobody' && ! test -e '$U/shows/by-nobody'"
check "rmdir" bash -c "rm -r '$U/moved-dir' && ! test -e '$U/moved-dir'"
check "symlink" bash -c "ln -s inband.txt '$U/shows/sl' && test -L '$U/shows/sl' && test \$(readlink '$U/shows/sl') = inband.txt"
check "hardlink" bash -c "ln '$U/shows/b' '$U/shows/hl' && stat -c '%h %i %n' '$U/shows/b' '$U/shows/hl' '$T/ref/media/shows/b' && test \$(cat '$U/shows/hl') = a && test \$(stat -c %h '$U/shows/b') = 2"
# git's lock files: write a lot, close, rename at once - FUSE's RELEASE comes after the rename
# (test-slow-release holds each release 300 ms, so the rename always gets in between)
echo 300 > "$T/run/test-slow-release"
python3 - "$U/shows" <<'PY'
import os, sys
for i in range(20):
    p = f"{sys.argv[1]}/lk{i}"
    fd = os.open(p + ".lock", os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
    os.write(fd, os.urandom(200000)); os.close(fd)
    os.rename(p + ".lock", p)
PY
sleep 2
rm -f "$T/run/test-slow-release"
check "no ghost of a file renamed right after writing it" test "$(ls "$U/shows" | grep -c 'lk.*\.lock')" -eq 0
check "renamed files all there" test "$(ls "$U/shows" | grep -c '^lk[0-9]*$')" -eq 20
rm -f "$U"/shows/lk*
sleep 2
check "listing equals shfs after in-band changes" same_listing

say "races: what a request saw doesn't overwrite a newer change"
# a folder of their own on disk1. Folders are moved in from a staging folder: the tree
# then has their name but not their contents, so a lookup inside asks shfs
R=media/movies/races; S="$T/mnt/disk1/stage"
mkdir -p "$T/mnt/disk1/$R" "$S"; sleep 1.5
ls "$T/mnt/user/$R" >/dev/null     # listed once: from now on its listing comes from RAM
stage() { mkdir -p "$S/$1/$(dirname "$2")"; echo a > "$S/$1/$2"; mv "$S/$1" "$T/mnt/disk1/$R/$1"; sleep 1.5; }
# 1: a name deleted while a lookup in a folder the tree doesn't have yet asks shfs
stage rc1 f
echo 2000 > "$T/run/test-slow-lookup"
stat "$T/mnt/user/$R/rc1/f" >/dev/null 2>&1 & P=$!
sleep 0.5; rm "$T/mnt/disk1/$R/rc1/f"; wait $P; rm -f "$T/run/test-slow-lookup"; sleep 1.5
check "a name deleted during a lookup stays deleted" bash -c "! stat '$T/mnt/user/$R/rc1/f' >/dev/null 2>&1"
# 2: a folder above renamed while a lookup below it asks shfs
stage rc2 sub/f
echo 2000 > "$T/run/test-slow-lookup"
stat "$T/mnt/user/$R/rc2/sub/f" >/dev/null 2>&1 & P=$!
sleep 0.5; mv "$T/mnt/disk1/$R/rc2" "$T/mnt/disk1/$R/rc2x"; wait $P; rm -f "$T/run/test-slow-lookup"; sleep 1.5
# (the kernel lists with attributes after lookups, then without: a ghost shows in the second)
check "no ghost folder after a rename above a lookup" bash -c "! { ls '$T/mnt/user/$R'; ls '$T/mnt/user/$R'; ls '$T/mnt/user/$R'; } | grep -qx rc2"
check "the old path is gone" bash -c "! stat '$T/mnt/user/$R/rc2/sub/f' >/dev/null 2>&1"
tree_names() { rm -f "$T/run/test-dump.out"; echo "$1" > "$T/run/test-dump"; for _ in $(seq 1 20); do [ -f "$T/run/test-dump.out" ] && break; sleep 0.2; done; cat "$T/run/test-dump.out"; }
check "no ghost folder in RAM either" bash -c "! { $(declare -f tree_names); T='$T'; tree_names '$R'; } | grep -qx rc2"
check "the renamed folder is there" test -e "$T/mnt/user/$R/rc2x/sub/f"
# 3: a delete through Unwake while the same name comes back straight on the disk
echo old > "$T/mnt/disk1/$R/rc3"; sleep 1.5
echo 1500 > "$T/run/test-slow-unlink"
rm "$T/mnt/user/$R/rc3" & P=$!
sleep 0.4; echo new > "$T/mnt/disk1/$R/rc3"; wait $P; rm -f "$T/run/test-slow-unlink"; sleep 1.5
check "a name back on the disk during a delete is there" test "$(cat "$T/mnt/user/$R/rc3" 2>&1)" = new
# 4: a file grows on the disk while a lookup holds its old size
stage rc4 f
echo 2500 > "$T/run/test-slow-lookup"
stat "$T/mnt/user/$R/rc4/f" >/dev/null 2>&1 & P=$!
sleep 0.4; echo "more and more" >> "$T/mnt/disk1/$R/rc4/f"; wait $P; rm -f "$T/run/test-slow-lookup"; sleep 1.5
check "the newer size wins over a lookup's older one" test "$(stat -c %s "$T/mnt/user/$R/rc4/f")" = "$(stat -c %s "$T/mnt/disk1/$R/rc4/f")"
rm -rf "$T"/mnt/*/media/movies/races "$S"; sleep 1.5
check "listing equals shfs after the races" same_listing

say "xattrs come with the full read"
kill "$SUP"; wait "$SUP" 2>/dev/null
start_unwake && wait_harvest
drop
r0=$(reads disk1 disk2)
(cd "$T/mnt/user" && getfattr -R -d media/shows media/movies media/deep >/dev/null 2>&1; getfattr -n system.LOCATIONS docs appdata media >/dev/null 2>&1
 getfattr -n system.posix_acl_default media/movies/* media/shows media/deep/a/b/c/d/e/f/g/* >/dev/null 2>&1)
r1=$(reads disk1 disk2)
check "xattrs and ACLs of never-touched files and locations of passed-through shares: 0 array reads (got $((r1 - r0)))" test "$r1" -eq "$r0"
# a pool-only share with nothing on the array: its name from RAM, everything in it from the
# pool directly - shfs would look each path up on every array disk
drop
s0=$(grep -c 'to shfs: [a-z ()]* docs' "$T/unwake.log")
r0=$(reads disk1 disk2)
(cd "$T/mnt/user" && stat docs appdata >/dev/null; ls -l docs/notes >/dev/null; cat docs/notes/n3.txt >/dev/null
 stat docs/notes/not-there 2>/dev/null; getfattr -d docs/notes/n4.txt >/dev/null 2>&1; touch docs/notes/n5.txt
 getfattr -n system.LOCATION docs/notes/n6.txt >/dev/null 2>&1; true)
r1=$(reads disk1 disk2)
check "pool-only share after a cache drop: 0 array reads (got $((r1 - r0)))" test "$r1" -eq "$r0"
check "pool-only share: requests go to the pool, none to shfs" bash -c "grep -q 'to cache: open docs/notes/n3.txt' '$T/unwake.log' && test \$(grep -c 'to shfs: [a-z ()]* docs' '$T/unwake.log') -eq $s0"
check "pool-only share: content as through shfs" test "$(cat "$T/mnt/user/docs/notes/n3.txt")" = "$(cat "$T/ref/docs/notes/n3.txt")"
check "pool-only share: attributes as through shfs" test "$(stat -c '%s %a %Y' "$T/mnt/user/docs/notes/n5.txt")" = "$(stat -c '%s %a %Y' "$T/ref/docs/notes/n5.txt")"
# a setattr on an open file goes where the file was opened: logged so, not always as shfs
python3 - "$T/mnt/user/docs/notes/n5.txt" "$T/mnt/user/docs/notes/fd-new.txt" <<'EOF'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR); os.ftruncate(fd, os.fstat(fd).st_size); os.close(fd)
fd = os.open(sys.argv[2], os.O_RDWR | os.O_CREAT); os.ftruncate(fd, 5); os.close(fd)
EOF
check "setattr on a file open on the pool: logged there" grep -q 'to cache: setattr docs/notes/n5.txt' "$T/unwake.log"
check "and not as sent to shfs" bash -c "! grep -q 'to shfs: setattr docs/notes/n5.txt' '$T/unwake.log'"
check "setattr on a file just created through shfs: logged as shfs" grep -q 'to shfs: setattr docs/notes/fd-new.txt' "$T/unwake.log"
rm -f "$T/mnt/user/docs/notes/fd-new.txt"
check "pool-only share: location from the pool" test "$(getfattr --absolute-names --only-values -n system.LOCATION "$T/mnt/user/docs/notes/n6.txt")" = cache
check "share name from RAM: mtime after a change in its top folder" bash -c "touch '$T/mnt/cache/docs/top-new'; sleep 2; test \"\$(stat -c %Y '$T/mnt/user/docs')\" = \"\$(stat -c %Y '$T/ref/docs')\""
rm -f "$T/mnt/cache/docs/top-new"
# an exclusive share: shown as the link shfs shows (emhttpd marks a share exclusive only if
# /mnt/user/<share> is one), and what's in it goes past Unwake to the pool (issue #5)
s0=$(grep -c 'excl/data' "$T/unwake.log")
check "exclusive share: a link, as shfs shows it" test -L "$T/mnt/user/excl"
check "exclusive share: the link points to the pool" test "$(readlink "$T/mnt/user/excl")" = "$T/mnt/cache/excl"
check "exclusive share: a link in the listing too" test "$(find "$T/mnt/user" -maxdepth 1 -name excl -type l | wc -l)" = 1
check "exclusive share: its files through the link" test "$(cat "$T/mnt/user/excl/data/f.txt")" = exclusive
check "exclusive share: nothing in it reaches Unwake" test "$(grep -c 'excl/data' "$T/unwake.log")" -eq "$s0"
check "exclusive share: logged" grep -q 'excl is an exclusive share' "$T/unwake.log"
# shfs's answer is remembered (in tests asked again every 5 s only for 10 s after a change),
# until the share's settings change
sleep 11; readlink "$T/mnt/user/excl" >/dev/null; sleep 1
s0=$(grep -c 'to shfs: [a-z]* excl\b' "$T/unwake.log")
for _ in 1 2 3 4 5 6 7; do sleep 1; readlink "$T/mnt/user/excl"; ls -l "$T/mnt/user"; done >/dev/null
check "exclusive share: asking shfs is logged" test "$s0" -gt 0
check "exclusive share: the link comes from RAM, shfs isn't asked" test "$(grep -c 'to shfs: [a-z]* excl\b' "$T/unwake.log")" -eq "$s0"
rm "$T/links/excl"; touch "$T/shares/excl.cfg"
for _ in $(seq 1 15); do sleep 1; [ -L "$T/mnt/user/excl" ] || break; done
check "exclusive share: a folder once its settings changed and shfs shows one" bash -c "test -d '$T/mnt/user/excl' && test ! -L '$T/mnt/user/excl'"
ln -s "$T/mnt/cache/excl" "$T/links/excl"; touch "$T/shares/excl.cfg"
for _ in $(seq 1 15); do sleep 1; [ -L "$T/mnt/user/excl" ] && break; done
check "exclusive share: a link again after the next change" test "$(readlink "$T/mnt/user/excl")" = "$T/mnt/cache/excl"
check "pool-only share shfs shows as a folder stays a folder" bash -c "test -d '$T/mnt/user/docs' && test ! -L '$T/mnt/user/docs'"
# a folder that exists on disk1 gets made on the pool too (Unspin promoting a file, the Mover):
# its new slice there is empty at birth, so known; and a file on the pool opens straight
# there - shfs looks at the pools first
D=media/deep/a/b/c/d/e/f/g/disk1-1
mkdir -p "$T/mnt/cache/$D"; echo promoted > "$T/mnt/cache/$D/promoted.mkv"; sleep 2
cat "$T/mnt/user/$D/promoted.mkv" >/dev/null
check "a file on the pool in a folder also on disk1 opens straight on the pool" grep -q "to cache: open (direct) $D/promoted.mkv" "$T/unwake.log"
n0=$(grep -c "lookup miss $D/not-there" "$T/unwake.log")
stat "$T/mnt/user/$D/not-there" 2>/dev/null
check "a missing name there is answered from RAM" test "$(grep -c "lookup miss $D/not-there" "$T/unwake.log")" -eq "$n0"
# rm -r is faster than the events: the folder is gone before its files' deletes can be
# resolved - deleting it from the pool must take the pool off everything below it
rm -r "$T/mnt/cache/media/deep"; sleep 2
check "folder deleted from the pool (rm -r), still on disk1: nothing of the pool's copy left" test "$(ls -ln "$T/mnt/user/$D" | tail -n +2)" = "$(ls -ln "$T/ref/$D" | tail -n +2)"
check "and its folders show disk1's attributes again" test "$(stat -c '%u %g %a' "$T/mnt/user/media/deep/a")" = "$(stat -c '%u %g %a' "$T/ref/media/deep/a")"
# overflow: the pool was full, shfs put files of it on an array disk - then it goes through shfs
mkdir -p "$T/mnt/disk2/docs"; echo overflow > "$T/mnt/disk2/docs/overflow.txt"; sleep 5
check "pool-only share with a folder on an array disk: its files there are found" test "$(cat "$T/mnt/user/docs/overflow.txt" 2>&1)" = overflow
rm -r "$T/mnt/disk2/docs"; sleep 5
n0=$(grep -c 'to cache: lookup docs/notes/n7.txt' "$T/unwake.log")
stat "$T/mnt/user/docs/notes/n7.txt" >/dev/null
check "and once that folder is gone, straight to the pool again" test "$(grep -c 'to cache: lookup docs/notes/n7.txt' "$T/unwake.log")" -gt "$n0"
check "default ACL from RAM, as through shfs" test "$(getfacl -d --omit-header "$T/mnt/user/media/movies/disk1-only")" = "$(getfacl -d --omit-header "$T/ref/media/movies/disk1-only")"
check "no default ACL from RAM, as through shfs" test "$(getfacl -d --omit-header "$T/mnt/user/media/shows")" = "$(getfacl -d --omit-header "$T/ref/media/shows")"
setfacl -d -m u:nobody:rwx "$T/mnt/disk1/media/movies/disk1-only"; sleep 2
check "ACL changed straight on the disk shows up" bash -c "getfacl -d --omit-header '$T/mnt/user/media/movies/disk1-only' | grep -q 'user:nobody:rwx'"
chmod 750 "$T/mnt/disk1/media/movies/disk1-only"; sleep 2
check "folder mode changed straight on the disk shows up" test "$(stat -c %a "$T/mnt/user/media/movies/disk1-only")" = 750
check "harvested xattr value" test "$(getfattr --only-values -n user.DOSATTRIB "$T/mnt/user/media/shows/ep-disk1-1.mkv")" = archive
setfattr -n user.DOSATTRIB -v changed "$T/mnt/disk1/media/shows/ep-disk1-1.mkv"; sleep 2
check "xattr changed straight on the disk shows up" test "$(getfattr --only-values -n user.DOSATTRIB "$T/mnt/user/media/shows/ep-disk1-1.mkv")" = changed
# a folder's mtime changes with its contents, without an event of its own
D=media/movies/disk1-only
touch -d '2 days ago' "$T/mnt/disk1/$D"; sleep 2
echo new > "$T/mnt/disk1/$D/dirmtime-direct"; sleep 2
check "folder mtime after a create straight on the disk" test "$(stat -c %Y "$T/mnt/user/$D")" = "$(stat -c %Y "$T/mnt/disk1/$D")"
echo new > "$T/mnt/user/$D/dirmtime-inband"; sleep 2
# (shfs may create the new file, and the folder with it, on another disk: compare with shfs)
check "folder mtime after a create through Unwake" test "$(stat -c %Y.%Z "$T/mnt/user/$D")" = "$(stat -c %Y.%Z "$T/ref/$D")"
rm "$T/mnt/user/$D/dirmtime-inband" "$T/mnt/disk1/$D/dirmtime-direct"; sleep 2
check "folder mtime after deletes" test "$(stat -c %Y.%Z "$T/mnt/user/$D")" = "$(stat -c %Y.%Z "$T/ref/$D")"
# a folder's times right after a name changed in it, with no wait (tar compares a folder's ctime
# before and after reading it: "file changed as we read it"). media/shows: pool, disk1 and disk2;
# its times are the pool's (the first branch)
D=media/shows
dirtimes() { stat -c '%.9Y %.9Z' "$1"; }
echo new > "$T/mnt/user/$D/times-inband"
check "folder times right after a create through Unwake" test "$(dirtimes "$T/mnt/user/$D")" = "$(dirtimes "$T/mnt/cache/$D")"
mv "$T/mnt/user/$D/times-inband" "$T/mnt/user/$D/times-renamed"
check "folder times right after a rename through Unwake" test "$(dirtimes "$T/mnt/user/$D")" = "$(dirtimes "$T/mnt/cache/$D")"
rm "$T/mnt/user/$D/times-renamed"
check "folder times right after a delete through Unwake" test "$(dirtimes "$T/mnt/user/$D")" = "$(dirtimes "$T/mnt/cache/$D")"
mkdir "$T/mnt/user/$D/times-dir"; rmdir "$T/mnt/user/$D/times-dir"
check "folder times right after mkdir and rmdir through Unwake" test "$(dirtimes "$T/mnt/user/$D")" = "$(dirtimes "$T/mnt/cache/$D")"
# straight on the disk: from the event, not a second later (the kernel's own attribute cache,
# 1 s, has expired: nothing looked at the folder for longer than that)
sleep 1.2
echo new > "$T/mnt/cache/$D/times-direct"; sleep 0.3
check "folder times 0.3 s after a create straight on the pool" test "$(dirtimes "$T/mnt/user/$D")" = "$(dirtimes "$T/mnt/cache/$D")"
rm "$T/mnt/cache/$D/times-direct"; sleep 2
say "hard links: a change through one name shows on the others (default settings)"
D=media/movies/disk1-only
echo hl > "$T/mnt/disk1/$D/hl1"; sleep 2
hl() { for f in "$@"; do printf '%s ' "$(stat -c '%h %a %s %.9Z' "$f")"; done; }
ln "$T/mnt/user/$D/hl1" "$T/mnt/user/$D/hl2"
stat "$T/mnt/user/$D/hl1" "$T/mnt/user/$D/hl2" >/dev/null     # both names in RAM
chmod 640 "$T/mnt/user/$D/hl2"; echo more >> "$T/mnt/user/$D/hl2"
sleep 1.2     # the kernel keeps hl1's attributes for 1 s (ATTR_TIMEOUT) without asking
echo "    after chmod and a write through hl2: Unwake $(hl "$T/mnt/user/$D/hl1") shfs $(hl "$T/ref/$D/hl1")"
check "the other name's link count, mode, size and ctime, as through shfs" test "$(hl "$T/mnt/user/$D/hl1")" = "$(hl "$T/ref/$D/hl1")"
rm "$T/mnt/user/$D/hl2"; sleep 1.2
echo "    after deleting hl2: Unwake $(hl "$T/mnt/user/$D/hl1") disk1 $(hl "$T/mnt/disk1/$D/hl1")"
check "after one name is deleted: the other's link count and ctime, as on the disk" test "$(hl "$T/mnt/user/$D/hl1")" = "$(hl "$T/mnt/disk1/$D/hl1")"
# (a link made straight on the disk to a name RAM shows with one link: only the new name is
# reported, the old one keeps its count until the verifier - the remaining gap)
ln "$T/mnt/user/$D/hl1" "$T/mnt/user/$D/hl3"; sleep 2; chmod 600 "$T/mnt/disk1/$D/hl3"; sleep 2
echo "    after chmod straight on the disk through hl3: Unwake $(hl "$T/mnt/user/$D/hl1") disk1 $(hl "$T/mnt/disk1/$D/hl1")"
check "changed straight on the disk through one name: the other's, as on the disk" test "$(hl "$T/mnt/user/$D/hl1")" = "$(hl "$T/mnt/disk1/$D/hl1")"
# while its disk sleeps: from RAM, without reading the disk
echo disk1 > "$T/run/test-spundown"; sleep 2.5
drop; r0=$(reads disk1)
stat "$T/mnt/user/$D/hl1" "$T/mnt/user/$D/hl3" >/dev/null
r1=$(reads disk1)
rm -f "$T/run/test-spundown"; sleep 2.5
check "while its disk sleeps: from RAM, 0 reads of it (got $((r1 - r0)))" test "$r1" -eq "$r0"
rm -f "$T/mnt/user/$D/hl1" "$T/mnt/user/$D/hl3"
say "renames with flags (mv tries RENAME_NOREPLACE first): shfs's answer, then ours"
D=media/movies/disk1-only
echo rn > "$T/mnt/disk1/$D/rn1"; sleep 2
rn2() { python3 -c 'import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
r = libc.renameat2(-100, sys.argv[1].encode(), -100, sys.argv[2].encode(), 1)
print(os.strerror(ctypes.get_errno()) if r else "ok")' "$1" "$2"; }
out=$(rn2 "$T/mnt/user/$D/rn1" "$T/mnt/user/$D/rn2"); ref=$(rn2 "$T/ref/$D/rn1" "$T/ref/$D/rn-ref")
check "shfs's answer ($out / $ref)" test "$out" = "$ref"
if [ "$out" = "Invalid argument" ]; then
    check "learned from shfs (from the first one, maybe an earlier mv)" grep -q "shfs takes no rename flags" "$T/unwake.log"
    n0=$(grep -c "to shfs: rename $D/rn1" "$T/unwake.log")
    drop; r0=$(reads disk2)
    out=$(rn2 "$T/mnt/user/$D/rn1" "$T/mnt/user/$D/rn3")
    r1=$(reads disk2)
    check "the next one answered by Unwake: the same answer, not to shfs, 0 reads of disk2 (got $((r1 - r0)))" test "$out" = "Invalid argument" -a "$(grep -c "to shfs: rename $D/rn1" "$T/unwake.log")" -eq "$n0" -a "$r1" -eq "$r0"
fi
mv "$T/mnt/user/$D/rn1" "$T/mnt/user/$D/rn4"
check "mv still renames" test -e "$T/mnt/disk1/$D/rn4" -a ! -e "$T/mnt/disk1/$D/rn1"
rm -f "$T/mnt/user/$D/rn4"
say "CHANGE_PATH=existing: changes to a name on one known disk go straight to it"
D=media/movies/disk1-only
mkdir -p "$T/mnt/disk1/$D/sub"; for f in c1 c2 c3; do echo "$f data" > "$T/mnt/disk1/$D/$f"; done
mkdir -p "$T/mnt/disk1/media/shows" "$T/mnt/disk2/media/shows"
echo one > "$T/mnt/disk1/media/shows/dup"; echo two > "$T/mnt/disk2/media/shows/dup"
echo p1 > "$T/mnt/cache/docs/notes/p1"; echo p2 > "$T/mnt/cache/docs/notes/p2"; sleep 2
s0=$(grep -c "to shfs: unlink $D/c3" "$T/unwake.log")
rm "$T/mnt/user/$D/c3"
check "CHANGE_PATH not set (default shfs): a delete goes through shfs" test "$(grep -c "to shfs: unlink $D/c3" "$T/unwake.log")" -gt "$s0"
sed -i '/^CHANGE_PATH/d' "$T/unwake.cfg"; echo 'CHANGE_PATH="existing"' >> "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1
drop
n0=$(wc -l < "$T/unwake.log")
r0=$(reads disk2)
(cd "$T/mnt/user/$D" && chmod 600 c1 && chown 99:100 c1 && echo more >> c1 && truncate -s 20 c1 \
 && touch -d '2026-01-02 03:04:05' c1 && python3 -c 'import os; os.rename("c1", "c1-renamed"); os.rename("c1-renamed", "sub/c1")' && ln sub/c1 sub/c1-link \
 && rm sub/c1-link && rm c2) || echo "    the changes failed"
r1=$(reads disk2)
check "chmod, chown, append, truncate, touch, rename, link, delete on disk1: 0 reads of disk2 (got $((r1 - r0)))" test "$r1" -eq "$r0"
tail -n +"$((n0 + 1))" "$T/unwake.log" | grep -E 'to (shfs|disk|cache)|miss' | sed 's/^/    /' | head -40
for op in "setattr $D/c1" "open (write) $D/c1" "rename $D/c1 -> $D/c1-renamed" "link $D/sub/c1 -> $D/sub/c1-link" "unlink $D/sub/c1-link" "unlink $D/c2"; do
    check "straight to disk1: $op" grep -qF "to disk1: $op" "$T/unwake.log"
done
echo "    Unwake $(stat -c '%s %a %u %g %Y %h' "$T/mnt/user/$D/sub/c1") shfs $(stat -c '%s %a %u %g %Y %h' "$T/ref/$D/sub/c1") disk1 $(stat -c '%s %a %u %g %Y %h' "$T/mnt/disk1/$D/sub/c1")"
check "the results as through shfs" test "$(stat -c '%s %a %u %g %Y' "$T/mnt/user/$D/sub/c1")" = "$(stat -c '%s %a %u %g %Y' "$T/ref/$D/sub/c1")"
check "and as on the disk" test "$(stat -c '%s %a %u %g %Y' "$T/mnt/disk1/$D/sub/c1")" = "20 600 99 100 $(date -d '2026-01-02 03:04:05' +%s)"
check "the deleted and renamed names are gone" test ! -e "$T/mnt/user/$D/c2" -a ! -e "$T/mnt/user/$D/c1" -a ! -e "$T/mnt/disk1/$D/c2"
# (the folder is on the pool too by now - an earlier create was placed there: its times are the pool's)
check "the folders' times right after, as through shfs" test "$(stat -c '%.9Y %.9Z' "$T/mnt/user/$D" "$T/mnt/user/$D/sub")" = "$(stat -c '%.9Y %.9Z' "$T/ref/$D" "$T/ref/$D/sub")"
sleep 2.5
check "counted" test "$(stat_json "d['change_direct'] > 0")" = True
# a name on two disks: shfs picks the copy
s0=$(grep -c "to shfs: setattr media/shows/dup" "$T/unwake.log")
chmod 640 "$T/mnt/user/media/shows/dup"
check "a name on two disks still goes through shfs" test "$(grep -c "to shfs: setattr media/shows/dup" "$T/unwake.log")" -gt "$s0"
# a rename into a folder disk1 doesn't have: shfs
mv "$T/mnt/user/$D/sub/c1" "$T/mnt/user/docs/c1-moved"
check "a rename to where disk1 has no folder goes through shfs" grep -qF "to shfs: rename $D/sub/c1 -> docs/c1-moved" "$T/unwake.log"
check "and arrives" test "$(cat "$T/mnt/user/docs/c1-moved" 2>&1)" = "$(cat "$T/ref/docs/c1-moved" 2>&1)"
rm -f "$T/mnt/user/docs/c1-moved"
# the tree says disk1, but the name has just gone from it (before the event): shfs answers
echo gone > "$T/mnt/disk1/$D/c4"; sleep 2
echo 1500 > "$T/run/test-slow-change-direct"
chmod 600 "$T/mnt/user/$D/c4" 2> "$T/chmod.err" &
P=$!; sleep 0.5; rm "$T/mnt/disk1/$D/c4"; wait $P
rm -f "$T/run/test-slow-change-direct"
check "a name not on its disk after all: passed to shfs" grep -qF "setattr $D/c4: not on disk1 after all - to shfs" "$T/unwake.log"
check "and shfs's answer (no such file)" grep -q 'No such file' "$T/chmod.err"
# a pool-only share: deletes and renames go to the pool
mv "$T/mnt/user/docs/notes/p1" "$T/mnt/user/docs/notes/p1-renamed"; rm "$T/mnt/user/docs/notes/p2" "$T/mnt/user/docs/notes/p1-renamed"
check "pool-only share: rename straight to the pool" grep -qF "to cache: rename docs/notes/p1 -> docs/notes/p1-renamed" "$T/unwake.log"
check "pool-only share: delete straight to the pool" grep -qF "to cache: unlink docs/notes/p2" "$T/unwake.log"
check "pool-only share: gone on the pool" test ! -e "$T/mnt/cache/docs/notes/p2" -a ! -e "$T/mnt/cache/docs/notes/p1-renamed"
# new names: always shfs's to place
echo new > "$T/mnt/user/$D/c5"
check "a create still goes through shfs" grep -qF "to shfs: create $D/c5" "$T/unwake.log"
rm -f "$T/mnt/user/$D/c5" "$T/mnt/user/media/shows/dup"
sed -i '/^CHANGE_PATH/d' "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1
# atime: a read changes it without any other event (relatime: once it's older than a day)
F=media/shows/ep-disk1-2.mkv
touch -a -d '3 days ago' "$T/mnt/disk1/$F"; sleep 2
a0=$(stat -c %X "$T/mnt/disk1/$F")
check "old atime from RAM" test "$(stat -c %X "$T/mnt/user/$F")" = "$a0"
for _ in 1 2 3 4 5; do cat "$T/mnt/user/$F" >/dev/null; done    # several closes, merged or not
sleep 2
check "a read updated the atime on the disk" test "$(stat -c %X "$T/mnt/disk1/$F")" -gt "$a0"
check "the new atime from RAM, as on the disk" test "$(stat -c %X "$T/mnt/user/$F")" = "$(stat -c %X "$T/mnt/disk1/$F")"
# a read through a read-write open closes as CLOSE_WRITE (as every passthrough read does)
touch -a -d '3 days ago' "$T/mnt/disk1/$F"; sleep 2
a0=$(stat -c %X "$T/mnt/disk1/$F")
check "old atime from RAM before a read-write read" test "$(stat -c %X "$T/mnt/user/$F")" = "$a0"
python3 -c 'import sys; f=open(sys.argv[1], "r+b"); f.read(); f.close()' "$T/mnt/disk1/$F"
sleep 2
check "a read-write read updated the atime on the disk" test "$(stat -c %X "$T/mnt/disk1/$F")" -gt "$a0"
check "the new atime from RAM after a read-write read" test "$(stat -c %X "$T/mnt/user/$F")" = "$(stat -c %X "$T/mnt/disk1/$F")"
# all disks read: a pool-only share passed to shfs is known not to be on disk2
echo disk2 > "$T/run/test-spundown"; sleep 2.5
n0=$(grep -c 'disk2 spun up' "$T/unwake.log")
cat "$T/mnt/user/docs/notes/n1.txt" >/dev/null
touch "$T/mnt/user/media/movies/disk2-only/who-test"
rm -f "$T/run/test-spundown"; sleep 2.5
check "spin-up logged" test "$(grep -c 'disk2 spun up' "$T/unwake.log")" -gt "$n0"
check "requests in a pool-only share aren't listed for an array disk" bash -c "! tac '$T/unwake.log' | sed '/disk2 spun up/q' | grep -q docs/notes/n1.txt"
check "debug log names the process behind a request" bash -c "tac '$T/unwake.log' | sed '/disk2 spun up/q' | grep -q 'create media/movies/disk2-only/who-test \\[touch [0-9]*, parent '"
rm -f "$T/mnt/user/media/movies/disk2-only/who-test"

say "verifier: the tree equals the disks, planted errors are found and repaired"
vall() { stat_json "all(b['verify']['state'] == 'done' for b in d['branches'] if b['harvested'])"; }
vsum() { stat_json "sum(b['verify']['$1'] for b in d['branches'])"; }
sed -i '/^VERIFY/d' "$T/unwake.cfg"; printf 'VERIFY="yes"\nVERIFY_RATE="1000"\n' >> "$T/unwake.cfg"; kill -HUP "$SUP"
for _ in $(seq 1 60); do sleep 0.5; [ "$(vall)" = True ] && break; done
check "a full pass on every disk" test "$(vall)" = True
check "no differences after all the tests above" test ! -s "$T/verify.log"
[ -s "$T/verify.log" ] && sed 's/^/  verify: /' "$T/verify.log" | head -40
sleep 2
check "the next pass waits (VERIFY_INTERVAL from unwake.cfg.default: a day)" test "$(stat_json "sum(b['verify']['checked'] for b in d['branches'])")" -gt 0 -a "$(vall)" = True
# written under another name and renamed: every verify thread reads test-plant and deletes it,
# one could catch it empty between the shell's create and write
printf 'ghost disk1 media/shows/planted-ghost\ndrop disk2 media/shows/ep-disk2-17.mkv\nsize disk1 media/shows/ep-disk1-5.mkv\n' > "$T/run/.test-plant"
mv "$T/run/.test-plant" "$T/run/test-plant"
date +%s%N > "$T/run/.test-verify-now"; mv "$T/run/.test-verify-now" "$T/run/test-verify-now"
for _ in $(seq 1 60); do sleep 0.5; [ "$(cat "$T/verify.log" 2>/dev/null | grep -cE '"(planted-ghost|ep-disk2-17.mkv|ep-disk1-5.mkv)"')" -ge 3 ] && [ "$(vall)" = True ] && break; done
sleep 2.5   # status.json is written every 2 s
sed 's/^/  verify: /' "$T/verify.log" | head -20
check "planted ghost found" grep -q '"planted-ghost": ghost' "$T/verify.log"
check "planted missing name found" grep -q '"ep-disk2-17.mkv": missing' "$T/verify.log"
check "planted wrong size found" grep -q '"ep-disk1-5.mkv": size RAM' "$T/verify.log"
check "log files are not writable by others (the old one's mode is fixed)" test "$(stat -c %a "$T/verify.log" "$T/unwake.log" | sort -u)" = 644
check "repaired: listing equals shfs" same_listing
check "repaired: size as on the disk" test "$(stat -c %s "$T/mnt/user/media/shows/ep-disk1-5.mkv")" = "$(stat -c %s "$T/mnt/disk1/media/shows/ep-disk1-5.mkv")"
check "this pass on the status: 3 found, 3 repaired, none pending" test "$(vsum found).$(vsum repaired).$(vsum pending)" = "3.3.0"
stat_json "[(b['name'], b['verify']) for b in d['branches']]" | sed 's/^/  verify status: /'
rm -f "$T/run/test-verify-now"
# VERIFY not saved: the default from unwake.cfg.default, on (stables verify too, hidden on the page)
sed -i '/^VERIFY/d' "$T/unwake.cfg"; kill -HUP "$SUP"
for _ in $(seq 1 20); do sleep 0.5; [ "$(stat_json "d['verifying']")" = 1 ] && break; done
check "the verifier is on by default" test "$(stat_json "d['verifying']")" = 1
case "$(stat_json "d['version']")" in
    *-beta) ;;   # a beta verifies regardless
    *) echo 'VERIFY="no"' >> "$T/unwake.cfg"; kill -HUP "$SUP"
       for _ in $(seq 1 20); do sleep 0.5; [ "$(stat_json "d['verifying']")" = 0 ] && break; done
       check "VERIFY=\"no\" turns it off" test "$(stat_json "d['verifying']")" = 0 ;;
esac
sed -i '/^VERIFY/d' "$T/unwake.cfg"; echo 'VERIFY="no"' >> "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1

say "settings: unwake.cfg over unwake.cfg.default"
n0=$(grep -c 'Settings reloaded' "$T/unwake.log")
sed -i 's/^LOG_LEVEL=.*/LOG_LEVEL="loud"/' "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1
check "an invalid saved value: reported, the default used" \
    grep -q 'LOG_LEVEL="loud" is not debug or info - using the default "info"' "$T/unwake.log"
check "and the other settings still reloaded" test "$(grep -c 'Settings reloaded' "$T/unwake.log")" -gt "$n0"
sed -i 's/^LOG_LEVEL=.*/LOG_LEVEL="debug"/' "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1
# the settings page asks unwaked what a settings file means (unwaked --page-info)
printf 'LOG_KEEP_WRITES="5"\nLOG_LEVEL="loud"\nLOG_MAX_SIZE_MB="4"\nLOG_TRIM_SIZE_MB="8"\n' > "$T/page.cfg"
pi=$("$BIN" --page-info --config "$T/page.cfg" --defaults "$DEFAULTS" --shares-dir "$T/shares" \
           --branch "cache=$T/mnt/cache,ssd" --branch "disk1=$T/mnt/disk1" --branch "disk2=$T/mnt/disk2" --run-dir "$T/run2")
pij() { python3 -c "import json,sys; d=json.loads(sys.argv[2]); print(eval(sys.argv[1]))" "$1" "$pi"; }
echo "  page-info: $pi" | cut -c1-300
check "page-info: an invalid value as the default, with the warning" test "$(pij "d['settings']['LOG_LEVEL']")" = info -a "$(pij "len(d['warnings'])")" = 2
check "page-info: a number out of its range as the default" test "$(pij "d['settings']['LOG_KEEP_WRITES']")" = 8192
check "page-info: the trim size fitted below the max size" test "$(pij "d['settings']['LOG_TRIM_SIZE_MB']")" = 2
check "page-info: a setting not saved has its default" test "$(pij "d['settings']['VERIFY_RATE']")" = "$(grep -o '^VERIFY_RATE="[0-9]*"' "$DEFAULTS" | grep -o '[0-9]*')"
check "page-info: the SSD-pool-only shares, by their settings" test "$(pij "','.join(d['pool_only'])")" = "appdata,docs,excl"
check "page-info: the limits the help texts name" test "$(pij "sorted(d['limits'])")" = "['log_keep_max', 'log_keep_min', 'trim_after_names', 'trim_every_s', 'verify_confirm_s']"
check "page-info writes no run files" test ! -e "$T/run2"
mkdir -p "$T/run2"
"$BIN" --no-supervisor --mountpoint "$T/mnt/user" --config "$T/unwake.cfg" --defaults "$T/no-such-file" \
       --log "$T/nodefaults.log" --run-dir "$T/run2" --shares-dir "$T/shares" --branch "disk1=$T/mnt/disk1"; rc=$?
check "without unwake.cfg.default it doesn't start (exit $rc)" bash -c "[ $rc -ne 0 ] && grep -q 'no-such-file is missing or empty' '$T/nodefaults.log'"
check "and the running one is untouched" same_listing

say "harvest: changes on another disk don't disturb reading a folder"
kill "$SUP"; wait "$SUP" 2>/dev/null
echo "400 media/shows" > "$T/run/test-slow-harvest"
( for i in $(seq 1 120); do echo x > "$T/mnt/cache/media/shows/churn-$((i % 5))"; rm -f "$T/mnt/cache/media/shows/churn-$(((i + 2) % 5))"; sleep 0.05; done ) & W=$!
start_unwake && wait_harvest
wait $W; rm -f "$T/run/test-slow-harvest" "$T"/mnt/cache/media/shows/churn-*; sleep 1.5
k=$(tree_names media/shows | head -1); echo "  known: $k"
check "a folder busy on the cache is still read on disk1 and disk2" bash -c "echo '$k' | grep -q 'disk1 disk2'"
check "listing equals shfs after the busy folder" same_listing

say "spun-down disk is never read"
kill "$SUP"; wait "$SUP" 2>/dev/null
echo disk2 > "$T/run/test-spundown"
drop
r0=$(reads disk2)
start_unwake
sleep 6
r1=$(reads disk2)
check "harvester leaves the sleeping disk alone (disk2 reads: $((r1 - r0)))" test "$r1" -eq "$r0"
check "while the awake disks are harvested" test "$(stat_json "[b['harvested'] for b in d['branches'] if b['name']=='disk1'][0]")" = 1
check "listing correct while disk2 sleeps (passthrough)" same_listing
check "exclusive share a link while disk2 sleeps (its top level not read yet)" test -L "$T/mnt/user/excl"
rm -f "$T/run/test-spundown"
sleep 2.5
check "spin-up is logged with what Unwake passed to shfs before it" grep -q 'disk2 spun up - Unwake passed [0-9]* request' "$T/unwake.log"
grep -A3 'disk2 spun up' "$T/unwake.log" | head -4 | sed 's/^/  log: /'
wait_harvest
f1=r1; f2=r2; echo a > "$T/mnt/disk1/media/movies/disk1-only/$f1"; echo b > "$T/mnt/disk2/media/movies/disk2-only/$f2"; sleep 1
echo disk2 > "$T/run/test-spundown"; sleep 2.5
mv "$T/mnt/user/media/movies/disk1-only/$f1" "$T/mnt/user/media/movies/disk1-only/$f1.r"
mv "$T/mnt/user/media/movies/disk2-only/$f2" "$T/mnt/user/media/movies/disk2-only/$f2.r"
rm -f "$T/run/test-spundown"; sleep 2.5
last=$(grep -n 'disk2 spun up' "$T/unwake.log" | tail -1 | cut -d: -f1)
msg=$(tail -n +"$last" "$T/unwake.log" | awk 'NR==1||/^    /{print;next}{exit}')
echo "$msg" | sed 's/^/  log: /'
check "spin-up names the rename on that disk, marked as its folder" grep -q "rename media/movies/disk2-only/$f2 .*(folder on disk2)" <<<"$msg"
# shfs looks every path up on every disk: the other one is listed too, without the mark
check "the one on another disk is listed without that mark" bash -c 'grep "disk1-only" <<<"$1" | grep -qv "(folder on disk2)"' _ "$msg"
# more reads than the log keeps: the write before them stays listed
printf 'LOG_KEEP_READS="500"\n' >> "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1
echo disk2 > "$T/run/test-spundown"; sleep 2.5
mv "$T/mnt/user/media/movies/disk2-only/$f2.r" "$T/mnt/user/media/movies/disk2-only/$f2"
for i in $(seq 1 700); do read -r _ < "$T/mnt/user/media/movies/disk1-only/$f1.r"; done
rm -f "$T/run/test-spundown"; sleep 2.5
last=$(grep -n 'disk2 spun up' "$T/unwake.log" | tail -1 | cut -d: -f1)
msg=$(tail -n +"$last" "$T/unwake.log" | awk 'NR==1||/^    /{print;next}{exit}')
echo "$msg" | sed 's/^/  log: /'
check "many reads don't push a write out of the spin-up's list" grep -q "rename media/movies/disk2-only/$f2.r .*(folder on disk2)" <<<"$msg"
check "and the log says the time the reads cover is shorter" grep -q "(writes: 2m; too many requests to list older ones)" <<<"$msg"
sleep 2.5; p=$(stat_json "d['reads_peak']"); w=$(stat_json "d['writes_peak']")
check "status: the busiest 30 s of reads, all of them counted ($p; writes $w)" test "$p" -ge 700 -a "$w" -ge 1 -a "$w" -lt "$p"
sed -i '/^LOG_KEEP_READS/d' "$T/unwake.cfg"; kill -HUP "$SUP"; sleep 1

say "in-place upgrade: same mount, open files, bind mounts, tree and events carry over"
mkdir -p "$T/mnt/disk1/media/big"
for i in $(seq 1 1500); do : > "$T/mnt/disk1/media/big/$(printf 'a-rather-long-file-name-so-that-one-readdir-buffer-holds-only-part-of-the-folder-%05d.txt' "$i")"; done
sleep 2
wait_harvest
OLDW=$(worker_pid)
MID=$(awk -v m="$T/mnt/user" '$5 == m {id=$1} END {print id}' /proc/self/mountinfo)
DIRS0=$(stat_json "d['dirs']")
echo "upgrade-read" > "$T/mnt/user/media/shows/ho-read.txt"; echo "a" > "$T/mnt/user/media/shows/ho-write.txt"
exec 6< "$T/mnt/user/media/shows/ho-read.txt"
exec 7>> "$T/mnt/user/media/shows/ho-write.txt"
mkdir -p "$T/bind" && mount --bind "$T/mnt/user/media" "$T/bind"          # what Docker does with a path mapping
(cd "$T/mnt/user/media/shows" && exec sleep 300) 6<&- 7>&- & CWDP=$!        # a shell inside a share
python3 - "$T/mnt/user/media/big" "$T/run/dirtest" 6<&- 7>&- <<'PY' &
import os, sys, time
it = os.scandir(sys.argv[1]); first = [next(it).name for _ in range(10)]
open(sys.argv[2] + ".ready", "w").close()
while not os.path.exists(sys.argv[2] + ".go"): time.sleep(0.05)
open(sys.argv[2] + ".out", "w").write(str(len(first) + len(list(it))))
PY
DIRP=$!
for _ in $(seq 1 50); do [ -f "$T/run/dirtest.ready" ] && break; sleep 0.1; done
BIG=$(ls -A "$T/mnt/user/media/big" | wc -l)
( while [ ! -f "$T/run/stress.stop" ]; do
    ls -lR "$T/mnt/user/media" >/dev/null 2>>"$T/stress.err" || echo "ls failed" >> "$T/stress.err"
    cat "$T/bind/shows/ho-read.txt" >/dev/null 2>>"$T/stress.err" || echo "cat failed" >> "$T/stress.err"
    stat "$T/mnt/user/media/shows/no-such-file" >/dev/null 2>&1
  done ) 6<&- 7>&- & STRESS=$!
sleep 0.5
H0=$(grep -c 'Harvest of' "$T/unwake.log")
kill -USR2 "$SUP"
echo "during" > "$T/mnt/disk1/media/shows/ho-during.txt"                     # a change on the disk while it switches
for _ in $(seq 1 100); do [ "$(worker_pid)" != "$OLDW" ] && [ -n "$(worker_pid)" ] && break; sleep 0.1; done
NEWW=$(worker_pid)
sleep 1
touch "$T/run/stress.stop"; wait "$STRESS"; touch "$T/run/dirtest.go"; wait "$DIRP"
grep 'Upgrade:' "$T/unwake.log" | sed 's/^/  log: /'
check "a new worker took over (pid $OLDW -> $NEWW)" test -n "$NEWW" -a "$NEWW" != "$OLDW"
check "the old worker is gone" bash -c "! kill -0 $OLDW 2>/dev/null"
check "the supervisor stays (same pid) and runs the new binary" bash -c "kill -0 $SUP && grep -q 'supervisor runs' '$T/unwake.log'"
check "same mount as before" test "$(awk -v m="$T/mnt/user" '$5 == m {id=$1} END {print id}' /proc/self/mountinfo)" = "$MID"
check "no errors while it switched" bash -c "! test -s '$T/stress.err'"
[ -s "$T/stress.err" ] && head -5 "$T/stress.err" | sed 's/^/    /'
check "a file open for reading reads on" bash -c "cat <&6 | grep -q upgrade-read"
echo "b" >&7
check "a file open for writing writes on" bash -c "grep -q '^b$' '$T/mnt/user/media/shows/ho-write.txt'"
check "a half-read folder lists on ($(cat "$T/run/dirtest.out") of $BIG names)" test "$(cat "$T/run/dirtest.out")" = "$BIG"
check "the bind mount (container) reaches the new worker" bash -c "ls '$T/bind/shows' >/dev/null && test \$(stat -c %d '$T/bind') = \$(stat -c %d '$T/mnt/user')"
check "the shell inside the share works on" ls "/proc/$CWDP/cwd/" >/dev/null
check "the tree came along ($DIRS0 folders)" test "$(stat_json "d['dirs']")" -ge "$DIRS0"
check "no disk was read again" test "$(grep -c 'Harvest of' "$T/unwake.log")" = "$H0"
check "a change made during the switch shows" test -f "$T/mnt/user/media/shows/ho-during.txt"
echo "after" > "$T/mnt/disk2/media/shows/ho-after.txt"; sleep 1
check "change events keep coming" test -f "$T/mnt/user/media/shows/ho-after.txt"
drop
r0=$(reads disk1 disk2)
ls -lR "$T/mnt/user/media/shows" "$T/mnt/user/media/movies" >/dev/null
r1=$(reads disk1 disk2)
check "listings after the switch from RAM: 0 disk reads (got $((r1 - r0)))" test "$r1" -eq "$r0"
# the log cut by the other process (rename over it, like the trim): both write into the new file
cp "$T/unwake.log" "$T/unwake.log.cut" && mv "$T/unwake.log.cut" "$T/unwake.log"
sleep 5.5
kill -HUP "$SUP"
for _ in $(seq 1 30); do grep -q 'Settings reloaded' <(tail -n 3 "$T/unwake.log") && break; sleep 0.2; done
check "after the log was replaced, the worker writes into the new one" bash -c "tail -n 3 '$T/unwake.log' | grep -q 'Settings reloaded'"
check "no process writes into a deleted log" bash -c "! ls -l /proc/$SUP/fd /proc/$(worker_pid)/fd 2>/dev/null | grep -q 'unwake.log (deleted)'"
check "listing equals shfs" same_listing
exec 6<&- 7>&-
kill "$CWDP" 2>/dev/null; wait "$CWDP" 2>/dev/null
umount "$T/bind"

W2=$(worker_pid)
echo "$SUP" > "$T/run/unwaked.pid"     # rc.unwake finds the supervisor here
out=$(UNWAKE_RUN="$T/run" UNWAKE_MNT="$T/mnt/user" UNWAKE_LOG="$T/unwake.log" UNWAKE_DAEMON="$BIN" bash etc/rc.d/rc.unwake upgrade)
echo "  rc.unwake upgrade: $out"
check "a second upgrade, through rc.unwake (the re-executed supervisor handles it)" bash -c "test \"\$(cat '$T/run/ready')\" != $W2 && grep -q '^Switched to' <<<'$out'"

for mode in refuse crash; do
    W=$(worker_pid)
    echo "$mode" > "$T/run/test-adopt"
    n0=$(grep -c 'without taking over' "$T/unwake.log")
    kill -USR2 "$SUP"
    for _ in $(seq 1 100); do [ "$(grep -c 'without taking over' "$T/unwake.log")" != "$n0" ] && break; sleep 0.1; done
    rm -f "$T/run/test-adopt"
    check "new one fails ($mode): the old one serves on" bash -c "test \"\$(cat '$T/run/ready')\" = $W && kill -0 $W && ls '$T/mnt/user/media/shows' >/dev/null"
done
sleep 1
check "and still takes requests after that" same_listing

say "stop with a file open: detach, keep serving it"
exec 4< "$T/mnt/user/media/shows/inband.txt"
kill "$SUP"
sleep 1
check "top mount is shfs again right away" test "$(top_fstype)" = "fuse.mergerfs"
check "worker still serves the open file" bash -c "cat <&4 >/dev/null"
exec 4<&-
for _ in $(seq 1 30); do kill -0 "$SUP" 2>/dev/null || break; sleep 0.2; done
check "worker exits once the last user is gone" bash -c "! kill -0 $SUP 2>/dev/null"

say "restart while the old one still serves an open file"
start_unwake
OLD=$SUP; OLDW=$(worker_pid)
exec 5< "$T/mnt/user/media/shows/inband.txt"
unshare -m --propagation private sleep 300 5<&- & NS1=$!     # a container started while the old one ran
for _ in $(seq 1 50); do [ "$(readlink /proc/$NS1/ns/mnt)" != "$(readlink /proc/self/ns/mnt)" ] && break; sleep 0.05; done
kill "$OLD"; sleep 1
check "new one starts on top of shfs" start_unwake
NEWW=$(worker_pid)
unshare -m --propagation private sleep 300 5<&- & NS2=$!     # one started after the restart
for _ in $(seq 1 50); do [ "$(readlink /proc/$NS2/ns/mnt)" != "$(readlink /proc/self/ns/mnt)" ] && break; sleep 0.05; done
sleep 0.5
printf '1 x[$(touch %s/pwned)]\n' "$T" > "$T/run/mount.$$"   # a crafted state file, of a process that lives
users=$(UNWAKE_RUN="$T/run" UNWAKE_MNT="$T/mnt/user" bash etc/rc.d/rc.unwake users)
rm -f "$T/run/mount.$$"
echo "$users" | sed 's/^/  users: /'
check "users runs nothing a state file holds" test ! -e "$T/pwned"
check "users names the old instance" grep -q "Detached Unwake (pid $OLDW" <<<"$users"
check "and the open file holding it" grep -q "pid $$ .*inband.txt" <<<"$users"
check "and says what kind of use it is" grep -q "pid $$ .*: open .*inband.txt" <<<"$users"
check "and the namespace started while it ran" grep -q "pid $NS1 .*own namespace" <<<"$users"
check "but not the one on the live instance" bash -c '! grep -q "pid $1 " <<<"$2"' _ "$NS2" "$users"
kill "$NS1" "$NS2"; wait "$NS1" "$NS2" 2>/dev/null
sleep 2.5
check "status belongs to the new one" test "$(stat_json "d['pid']")" = "$NEWW"
check "old one still serves its open file" bash -c "cat <&5 >/dev/null"
exec 5<&-
for _ in $(seq 1 30); do kill -0 "$OLD" 2>/dev/null || break; sleep 0.2; done
check "old one exits, new one keeps its ready file and mount" bash -c "! kill -0 $OLD 2>/dev/null && test -f '$T/run/ready' && test \"\$(cat '$T/run/ready')\" = $NEWW && test \"$(top_fstype)\" = fuse.unwake"
kill "$SUP"; wait "$SUP" 2>/dev/null

say "array stop: what still uses Unwake is served until the disks are unmounted"
# 1: detached before, event script there; 2: the same, but the plugin was removed (no script)
printf '[var]\nfsState="Started"\n' > "$T/var.ini"
touch "$T/stop-hook"
stop_pid=(); stop_fd=()
for n in 1 2; do
    hook="$T/stop-hook"; [ $n = 2 ] && hook="$T/no-such-hook"
    mkdir -p "$T/run-stop$n"
    "$BIN" --mountpoint "$T/mnt/user" --config "$T/unwake.cfg" --defaults "$DEFAULTS" --log "$T/unwake-stop$n.log" --verify-log "$T/verify-stop.log" \
           --run-dir "$T/run-stop$n" --shares-dir "$T/shares" --var-ini "$T/var.ini" --stop-hook "$hook" --branch "disk1=$T/mnt/disk1" & stop_pid[$n]=$!
    for _ in $(seq 1 50); do [ -f "$T/run-stop$n/ready" ] && break; sleep 0.2; done
    sleep 0.6      # it has seen "Started"
    exec {fd}< "$T/mnt/user/media/shows/inband.txt"; stop_fd[$n]=$fd
    kill "${stop_pid[$n]}"
    for _ in $(seq 1 50); do [ "$(top_fstype)" = fuse.mergerfs ] && break; sleep 0.1; done
done
stop_reads() { stat -L "/proc/$$/fd/${stop_fd[$1]}" >/dev/null 2>&1 && python3 -c 'import os,sys; os.pread(int(sys.argv[1]), 16, 0)' "${stop_fd[$1]}" 2>/dev/null; }
check "both detached ones serve their open file" eval 'stop_reads 1 && stop_reads 2'
printf '[var]\nfsState="Stopping"\n' > "$T/var.ini"
sleep 5
check "without the event script: still served 5 s into the stop" kill -0 "${stop_pid[2]}"
sleep 7
check "with it: still served 12 s into the stop" eval 'kill -0 ${stop_pid[1]} && stop_reads 1'
for _ in $(seq 1 20); do kill -0 "${stop_pid[2]}" 2>/dev/null || break; sleep 0.2; done
check "without the event script: cut off after 10 s" bash -c "! kill -0 ${stop_pid[2]} 2>/dev/null && grep -q 'closing the connection for the array stop' '$T/unwake-stop2.log'"
kill -USR1 "${stop_pid[1]}"
sleep 1
check "the event script's signal: a moment for stragglers" kill -0 "${stop_pid[1]}"
for _ in $(seq 1 30); do kill -0 "${stop_pid[1]}" 2>/dev/null || break; sleep 0.2; done
check "then cut off" bash -c "! kill -0 ${stop_pid[1]} 2>/dev/null && grep -q 'closing the connection for the array stop' '$T/unwake-stop1.log'"
for n in 1 2; do fd=${stop_fd[$n]}; exec {fd}<&-; done
wait "${stop_pid[@]}" 2>/dev/null

say "crash: the supervisor takes the dead mount away"
start_unwake
kill -9 "$(worker_pid)"
sleep 1.5
check "mount point works after the crash ($(top_fstype))" ls "$T/mnt/user/media" >/dev/null
for _ in $(seq 1 30); do [ -f "$T/run/ready" ] && break; sleep 0.2; done
check "restarted on top" test "$(top_fstype)" = "fuse.unwake"
kill "$SUP"; wait "$SUP" 2>/dev/null

say "crash report"
start_unwake
kill -SEGV "$(worker_pid)"
sleep 1.5
check "a crash leaves a backtrace in the log" grep -q 'unwaked crashed: SIGSEGV' "$T/unwake.log"
off=$(grep -A40 'unwaked crashed: SIGSEGV' "$T/unwake.log" | grep -o 'unwaked(+0x[0-9a-f]*)' | head -3 | grep -o '0x[0-9a-f]*' | tail -1)
echo "  resolved: $(addr2line -f -C -e "$BIN" "$off" | head -2 | tr '\n' ' ')"
check "the backtrace resolves against the binary" bash -c "addr2line -e '$BIN' '$off' | grep -q 'src/'"
for _ in $(seq 1 30); do [ "$(top_fstype)" = fuse.unwake ] && break; sleep 0.2; done
check "and it was restarted" test "$(top_fstype)" = "fuse.unwake"
kill "$SUP"; wait "$SUP" 2>/dev/null

say "in-place upgrade from a version that watched other events"
# the marks go over as the old version set them: a version from before reads were followed
# (no FAN_CLOSE_*, 0x18) left the box without them through every upgrade after it; one that
# watched an event this one doesn't (FAN_ACCESS, 0x1: one per read()) would leave it on
fan_masks() {   # the masks of the worker's fanotify marks, one per line
    local w; w=$(worker_pid)
    for fd in /proc/$w/fd/*; do
        [ "$(readlink "$fd")" = "anon_inode:[fanotify]" ] || continue
        grep -o ' mask:[0-9a-f]*' "/proc/$w/fdinfo/${fd##*/}" | cut -d: -f2
    done
}
all_masks() { local m n=0; for m in $(fan_masks); do n=$((n + 1)); (( (0x$m & $1) == $2 )) || return 1; done; [ "$n" -gt 0 ]; }
read_atime_kept() {   # a read through Unwake: is the new atime in RAM?
    touch -a -d '3 days ago' "$T/mnt/disk1/$F"; sleep 2
    cat "$T/mnt/user/$F" >/dev/null; sleep 2
    test "$(stat -c %X "$T/mnt/user/$F")" = "$(stat -c %X "$T/mnt/disk1/$F")"
}
read_atime_lost() { ! read_atime_kept; }
F=media/shows/ep-disk1-3.mkv
printf '%x\n' $(( (0x400003de & ~0x18) | 0x1 )) > "$T/run/test-events-mask"
start_unwake && wait_harvest
rm -f "$T/run/test-events-mask"
echo "  masks before: $(fan_masks | sort -u | tr '\n' ' ')"
check "the old version watches no closes, but every read()" all_masks 0x19 0x1
check "with it, a read's atime doesn't reach RAM (what the box had)" read_atime_lost
OLDW=$(worker_pid)
kill -USR2 "$SUP"
for _ in $(seq 1 100); do [ "$(worker_pid)" != "$OLDW" ] && [ -n "$(worker_pid)" ] && break; sleep 0.1; done
sleep 1
echo "  masks after: $(fan_masks | sort -u | tr '\n' ' ')"
check "after the upgrade every mark watches closes, and no read()s" all_masks 0x19 0x18
check "the log says the events changed" grep -q 'watched for the events of another version' "$T/unwake.log"
check "a read's atime reaches RAM again" read_atime_kept
kill "$SUP"; wait "$SUP" 2>/dev/null

say "an ioctl reaches shfs as its caller, not as root"
# ioctl-fs stands in for shfs: it answers with the user, the group, and whether group 4242 is
# among the other groups of whoever sent the ioctl. A second Unwake runs on top of it.
LP=${LIBFUSE_PREFIX:-build/libfuse3}
for LL in "$LP/lib/x86_64-linux-gnu" "$LP/lib64" "$LP/lib"; do [ -e "$LL/libfuse3.a" ] && break; done
mkdir -p "$T/rec" "$T/run3"
if gcc -O2 -o "$T/ioctl-fs" tests/ioctl-fs.c -I"$LP/include/fuse3" -L"$LL" -Wl,-Bstatic -lfuse3 -Wl,-Bdynamic -lpthread -ldl; then
    "$T/ioctl-fs" "$T/rec" & REC=$!
    for _ in $(seq 1 50); do grep -q " $T/rec fuse" /proc/mounts && break; sleep 0.1; done
    "$BIN" --mountpoint "$T/rec" --config "$T/unwake.cfg" --defaults "$DEFAULTS" --log "$T/unwake-rec.log" --verify-log "$T/verify-rec.log" \
           --run-dir "$T/run3" --shares-dir "$T/shares" --branch "disk1=$T/mnt/disk1" & RSUP=$!
    for _ in $(seq 1 50); do [ -f "$T/run3/ready" ] && break; sleep 0.2; done
    check "a second Unwake starts on top of the stand-in" bash -c "test -f '$T/run3/ready' && grep -q ' $T/rec fuse.unwake' /proc/mounts"
    ask='import os, fcntl, sys; fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY); print(*(fcntl.ioctl(fd, 0xe000 | n) for n in (1, 2, 3)))'
    as_user() { setpriv --reuid=65534 --regid=65534 --groups=4242 python3 -c "$ask" "$T/rec" 2>&1; }
    as_root() { python3 -c "$ask" "$T/rec" 2>&1; }
    u=$(as_user); r=$(as_root)
    echo "  user: $u, root: $r"
    check "a user's ioctl arrives as that user, its group and its other groups" test "$u" = "65534 65534 1"
    check "root's arrives as root" test "$r" = "0 0 0"
    bad=0
    for _ in $(seq 1 20); do
        [ "$(as_user)" = "65534 65534 1" ] || bad=$((bad + 1))
        [ "$(as_root)" = "0 0 0" ] || bad=$((bad + 1))
    done
    check "and every thread is root again after a user's ioctl ($bad wrong of 40)" test "$bad" -eq 0
    check "the second Unwake logged no error" bash -c "! grep -q ERROR '$T/unwake-rec.log'"
    grep -E 'ERROR|WARN' "$T/unwake-rec.log" | head -5 | sed 's/^/  rec: /'
    kill "$RSUP"; wait "$RSUP" 2>/dev/null
    umount "$T/rec"; wait "$REC" 2>/dev/null
else
    fail "tests/ioctl-fs.c compiles"
fi

say "diagnostics"
check "rc.unwake diag writes its file" bash -c "out=\$(bash etc/rc.d/rc.unwake diag) && f=\${out#Saved to } && grep -q '== Unwake diagnostics' \"\$f\" && grep -q 'vfs_cache_pressure' \"\$f\""

say "log"
grep -E 'ERROR|WARN' "$T/unwake.log" | head -20 | sed 's/^/  /'
cp "$T/unwake.log" /tmp/unwake-test.log 2>/dev/null

printf '\n%d passed, %d failed\n' "$PASSES" "$FAILS"
[ "$FAILS" -eq 0 ]
