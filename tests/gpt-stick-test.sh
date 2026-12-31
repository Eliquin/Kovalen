#!/usr/bin/env bash
# =============================================================================
# gpt-stick-test.sh - a stick written from Kovalen's ISO gets a partition
# after its boot partitions, and still starts (PLAN.md, "After Stage F",
# item 1).
#
#   tests/gpt-stick-test.sh      (make test-gpt-stick; after `make kovalen.iso`)
#
# The development stick (build/iso_root-kovalen), packed again with
# "console usbdisk=rw" on its first entry, is written to the start of a
# 2 GiB stick image as dd writes it: its GPT's backup is then at the end
# of the IMAGE, not of the stick. Booted as a USB stick by UEFI (OVMF
# without Secure Boot) on the `pc` machine, root at the console:
#   - the log says the stick is the one Kovalen started from;
#   - deleting or formatting a boot partition, and a new partition table,
#     are refused ("never change"), even with usbdisk=rw;
#   - `disk create usb0 1G raw` makes partition 4 after them.
# Then, on the host: only sectors 0-14 of the image changed (the
# protective MBR's entry, the GPT), the boot code and everything after
# (Limine's second stage, the boot partitions) is as it was, and the GPT
# is whole (sgdisk -v, when installed) with its backup at the stick's end.
# Last, the changed stick is started again by UEFI and by a BIOS, on `pc`
# and on `q35`: each must reach the console and see partition 4.
#
# KEEPING FILES (step 2, session/keepfiles.h; K171): a second stick with
# the development stick's own, NORMAL entries - no usbdisk=rw anywhere:
# the first is the desktop, the second "console" - next to a blank USB disk
# and a blank NVMe SSD (both stay read-only). Only the stick's own space
# after its boot partitions may be written (block.h, "THE BOOT STICK'S OWN
# SPACE"):
#   - root's first login (the forced password change) offers to keep the
#     files; "Not now" writes nothing, and the next start offers it again;
#   - "Don't ask again" writes one sector at the stick's end and nothing
#     else, and the next start doesn't offer it;
#   - on a fresh copy: "Set up" with root's password makes partition 4
#     after the boot partitions and the encrypted homes in it, shows the
#     recovery key and the end; of the stick's start only its main GPT
#     (sectors 1-14) changed - not sector 0, not the boot partitions or
#     Limine's stages; the other USB disk and the NVMe SSD are untouched;
#   - started again (UEFI q35, console): root's password is the one chosen
#     (no forced change: the accounts were kept), a file is written; again
#     (BIOS pc, console): the file is there, and a second one is written;
#     again (BIOS q35, desktop): it starts, nothing is offered; again (UEFI
#     pc, console): the second file is there;
#   - an app (a copy of /bin/hello with an app.conf, packed on the stick
#     with `kondensar pack`) is installed by root and runs; started again,
#     it still runs; changed behind the list's back (its app.conf), it is
#     refused from the next start on, and `apps` says to install it again;
#   - after all those starts, the boot area and the other disks are still
#     byte for byte as they were.
# Screens are saved as build/gpt-stick-test/keep-*.ppm (and .png with
# python3-PIL or ImageMagick).
# Options: TIMEOUT=s (seconds per expected line, default 180);
# PARTS="step1 keep" (the default: both).
# =============================================================================
set -u
W=build/gpt-stick-test
ROOT=build/iso_root-kovalen
TIMEOUT="${TIMEOUT:-180}"
PARTS="${PARTS:-step1 keep}"
want() { case " $PARTS " in *" $1 "*) return 0 ;; esac; return 1; }
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"

[ -f "$ROOT/boot/limine/efiboot.img" ] || { echo "error: $ROOT is missing (make kovalen.iso)" >&2; exit 2; }
for tool in qemu-system-x86_64 python3 xorriso; do
    command -v "$tool" >/dev/null || { echo "error: $tool is not installed" >&2; exit 2; }
done
[ -f "$OVMF_CODE" ] && [ -f "$OVMF_VARS" ] || { echo "error: no OVMF ($OVMF_CODE)" >&2; exit 2; }
ACCEL=()
[ -w /dev/kvm ] && ACCEL=(-enable-kvm)
rm -rf "${W:?}"
mkdir -p "$W"

# pack NAME AWK: the development stick with its limine.conf changed by AWK.
pack() {
    cp -a "$ROOT" "$W/root"
    local conf="$W/root/boot/limine/limine.conf"
    awk "$2" "$conf" > "$conf.new" && mv "$conf.new" "$conf"
    LIMINE_DIR=limine SHIM_DIR=shim PACK_QUIET=1 tools/secureboot/pack_iso.sh "$W/root" "$W/$1.iso" ||
        { echo "error: the stick could not be packed" >&2; exit 1; }
    rm -rf "${W:?}/root"
}

# --- the stick ------------------------------------------------------------------
if want step1; then
pack stick '{ print } !done && /^    protocol: limine$/ { print "    cmdline: console usbdisk=rw"; done = 1 }'
truncate -s 2G "$W/stick.img"
dd if="$W/stick.iso" of="$W/stick.img" conv=notrunc bs=1M status=none
fi

# boot NAME FIRMWARE MACHINE STEPS: start the stick ($IMG, default
# stick.img; $MEM of memory; more devices in $EXTRA), drive its console.
EXTRA=()
boot() {
    local name=$1 fw=$2 machine=$3 steps=$4 firmware=()
    if [ "$fw" = uefi ]; then
        cp "$OVMF_VARS" "$W/$name.vars"
        firmware=(-drive "if=pflash,format=raw,unit=0,readonly=on,file=$OVMF_CODE"
                  -drive "if=pflash,format=raw,unit=1,file=$W/$name.vars")
    fi
    timeout $((TIMEOUT * 6)) qemu-system-x86_64 "${ACCEL[@]}" -M "$machine" -m "${MEM:-1G}" "${firmware[@]}" \
        -drive "file=${IMG:-$W/stick.img},format=raw,if=none,id=stick" \
        -device qemu-xhci -device usb-storage,drive=stick,bootindex=0 ${EXTRA[@]+"${EXTRA[@]}"} \
        -display none -no-reboot -nic none -serial "file:$W/$name.log" \
        -monitor "unix:$W/$name.sock,server,nowait" >"$W/$name.qemu.txt" 2>&1 &
    local qemu=$! why
    why=$(python3 tests/console-drive.py "$W/$name.sock" "$W/$name.log" "$steps" "$TIMEOUT" 2>&1)
    local driven=$?
    sleep 1
    kill "$qemu" 2>/dev/null
    wait "$qemu" 2>/dev/null
    rm -f "$W/$name.sock" "$W/$name.vars"
    [ $driven -eq 0 ] || { echo "$why"; return 1; }
}
text() { sed 's/\x1b\[[0-9;=?]*[a-zA-Z]//g' "$1" | tr -s ' \r' ' '; }
failures=0
verdict() {                                 # verdict NAME TEXT
    printf '  %-12s %s\n' "$1" "$2"
    [ "$2" = PASS ] || failures=$((failures + 1))
}

if want step1; then
echo "==> A stick written from the ISO: a partition after its boot partitions"

# --- 1. at the console --------------------------------------------------------------
cat > "$W/first.steps" <<'EOF'
expect Session: console, because
expect Kovalen login:
sleep 2
type root
expect Password:
type toor
expect New password:
type secret12
expect The same again:
type secret12
expect @kovalen:
sleep 2
type disk delete usb0p2
expect Type the disk's name
type usb0
expect Type the partition's name
type usb0p2
expect @kovalen:
type disk format usb0p3
expect Type the disk's name
type usb0
expect Type the partition's name
type usb0p3
expect @kovalen:
type disk new-table usb0 gpt
expect Type the disk's name
type usb0
expect @kovalen:
type disk create usb0 1G raw
expect Type the disk's name
type usb0
expect @kovalen:
sleep 2
EOF
why=$(boot first uefi pc "$W/first.steps")
v=PASS
[ -n "$why" ] && v="FAIL: $why"
t=$(text "$W/first.log")
if [ "$v" = PASS ]; then
    if grep -q "KERNEL CRASH\|RESCUE CONSOLE TAKES OVER" <<<"$t"; then
        v="FAIL: $(grep -m1 "KERNEL CRASH\|RESCUE CONSOLE" <<<"$t")"
    elif ! grep -q "usb0: the stick Kovalen started from: its boot partitions (the first [0-9]* MiB) stay read-only" <<<"$t"; then
        v="FAIL: the stick was not recognised as the one Kovalen started from"
    elif [ "$(grep -c "job [0-9]* failed: usb0 holds the system Kovalen started from.*never change" <<<"$t")" != 3 ]; then
        v="FAIL: not every change to the boot partitions was refused"
    elif ! grep -q "Partition usb0p4 (1 GiB) was created" <<<"$t"; then
        v="FAIL: no partition after the boot partitions - $(grep -m1 "job [0-9]* failed: .*create\|disk: " <<<"$t")"
    fi
fi
verdict create "$v"

# --- 2. what was written --------------------------------------------------------------
v=PASS
size=$(stat -c %s "$W/stick.iso")
changed=$(cmp -l -n 7680 "$W/stick.iso" "$W/stick.img" | awk '{ print int(($1 - 1) / 512) }' | sort -un | tr '\n' ' ')
if ! cmp -s -n 446 "$W/stick.iso" "$W/stick.img"; then
    v="FAIL: the boot code changed"
elif ! cmp -s -i 7680 -n $((size - 7680)) "$W/stick.iso" "$W/stick.img"; then
    v="FAIL: the image changed after sector 15 (the boot partitions or Limine's stages)"
elif [ "$changed" != "0 1 2 " ]; then
    v="FAIL: sectors written at the start: $changed(expected 0 1 2)"
elif [ "$(tail -c 512 "$W/stick.img" | head -c 8)" != "EFI PART" ]; then
    v="FAIL: no GPT backup at the stick's end"
elif command -v sgdisk >/dev/null && ! sgdisk -v "$W/stick.img" 2>&1 | grep -q "No problems found"; then
    v="FAIL: sgdisk -v: $(sgdisk -v "$W/stick.img" 2>&1 | grep -iv "^$\|warning" | head -n 2 | tr '\n' ' ')"
fi
verdict written "$v"

# --- 3. it still starts -----------------------------------------------------------------
cat > "$W/again.steps" <<'EOF'
expect Kovalen login:
sleep 5
EOF
for run in "uefi pc" "bios pc" "uefi q35" "bios q35"; do
    set -- $run
    name="again-$1-$2"
    why=$(boot "$name" "$1" "$2" "$W/again.steps")
    v=PASS
    [ -n "$why" ] && v="FAIL: $why"
    t=$(text "$W/$name.log")
    if [ "$v" = PASS ]; then
        if grep -q "KERNEL CRASH\|RESCUE CONSOLE TAKES OVER" <<<"$t"; then
            v="FAIL: $(grep -m1 "KERNEL CRASH\|RESCUE CONSOLE" <<<"$t")"
        elif ! grep -q "Partition 4: usb0p4" <<<"$t"; then
            v="FAIL: partition 4 not seen"
        elif ! grep -q "usb0: the stick Kovalen started from" <<<"$t"; then
            v="FAIL: the stick was not recognised as the one Kovalen started from"
        fi
    fi
    verdict "$name" "$v"
done

fi

# --- 4. keeping files (persistence step 2) ---------------------------------------
if want keep; then
echo "==> The same stick offers to keep root's files, and keeps them"
# The stick's own entries, as they are: the first two don't allow writing
# to USB disks (each start's log is checked for it: normal_start below).
pack keep '{ print }'
truncate -s 512M "$W/keep.img"
dd if="$W/keep.iso" of="$W/keep.img" conv=notrunc bs=1M status=none
cp "$W/keep.img" "$W/pristine.img"
cp "$W/keep.img" "$W/decline.img"
truncate -s 256M "$W/other-usb.img"
truncate -s 256M "$W/nvme.img"
EXTRA=(-drive "file=$W/other-usb.img,format=raw,if=none,id=other"
       -device usb-storage,drive=other
       -drive "file=$W/nvme.img,format=raw,if=none,id=ssd"
       -device nvme,drive=ssd,serial=keepfiles-test)
MEM=2G
SECTORS=$(( $(stat -c %s "$W/keep.img") / 512 ))
MARK=$((SECTORS - 34))
# Where the stick's own space starts: the first whole MiB after the image.
OWN=$(( ($(stat -c %s "$W/keep.iso") + 1048575) / 1048576 * 1048576 ))

# sectors A B: the 512-byte sectors in which images A and B differ.
sectors() { cmp -l "$1" "$2" | awk '{ print int(($1 - 1) / 512) }' | sort -un | tr '\n' ' '; }
# crashed LOG: the first line of a crash, if any.
crashed() { text "$1" | grep -m1 "KERNEL CRASH\|RESCUE CONSOLE TAKES OVER"; }
# blank IMG: nothing written to it.
blank() { cmp -s -n "$(stat -c %s "$1")" "$1" /dev/zero; }
# gated LOG: what is wrong with a start that should have been a NORMAL one
# (both USB disks and the NVMe SSD read-only by their boot gates, the
# stick's own space the one exception); nothing when it was.
gated() {
    local t
    t=$(text "$1")
    if [ "$(grep -c "read-only (boot option usbdisk=rw to write)" <<<"$t")" -lt 2 ]; then
        echo "the USB disks were not read-only (was usbdisk=rw given?)"
    elif ! grep -q "read-only (boot option nvme=rw to write)" <<<"$t"; then
        echo "the NVMe SSD was not read-only"
    # (Two sticks are found side by side, each by its own thread, so which
    # one is usb0 is a race: the boot stick is named by what the log says.)
    elif ! grep -q "usb[0-9]*: its own space, from [0-9]* MiB to its end, may be written" <<<"$t"; then
        echo "the stick's own space was not allowed - $(grep -m1 "usb[0-9]*: another disk looks" <<<"$t")"
    fi
}
# start_changed A B: the sectors of the first 15 (sector 0, the main GPT)
# in which images A and B differ.
start_changed() { cmp -l -n 7680 "$1" "$2" | awk '{ print int(($1 - 1) / 512) }' | sort -un | tr '\n' ' '; }
# shot NAME: the PPM screen as PNG too, when the host can convert it.
shot() {
    [ -f "$W/$1.ppm" ] || return 0
    if python3 -c 'import PIL' 2>/dev/null; then
        python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[2])' \
            "$W/$1.ppm" "$W/$1.png"
    elif command -v convert >/dev/null; then
        convert "$W/$1.ppm" "$W/$1.png"
    fi
}

LOGIN_FIRST='expect Session: login screen started
sleep 4
# The first stage of the login screen: Enter opens the sign-in.
key ret
type root
type toor
sleep 2
type secret12
type secret12
expect Session: the desktop is ready'

# K1: root's first login offers it; "Not now" (Esc) writes nothing.
cat > "$W/keep1.steps" <<EOF
$LOGIN_FIRST
expect Keep files: offered at root's login
expect Keep files: the window asks
sleep 4
screendump $W/keep-offer.ppm
key esc
expect Keep files: not now
expect closed with "Not now"
sleep 3
EOF
IMG="$W/decline.img" why=$(boot keep1 uefi pc "$W/keep1.steps")
shot keep-offer
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep1.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep1.log") && [ -n "$g" ]; then v="FAIL: $g"
elif ! cmp -s "$W/pristine.img" "$W/decline.img"; then
    v="FAIL: \"Not now\" changed sectors $(sectors "$W/pristine.img" "$W/decline.img")"
fi
verdict keep-not-now "$v"

# K2: the next start offers it again; "Don't ask again" writes one sector.
cat > "$W/keep2.steps" <<EOF
$LOGIN_FIRST
expect Keep files: offered at root's login
expect Keep files: the window asks
sleep 4
key shift-tab
key shift-tab
key ret
expect Keep files: root asked not to be asked again
expect closed with "Don't ask again"
sleep 3
EOF
IMG="$W/decline.img" why=$(boot keep2 uefi pc "$W/keep2.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep2.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep2.log") && [ -n "$g" ]; then v="FAIL: $g"
elif [ "$(sectors "$W/pristine.img" "$W/decline.img")" != "$MARK " ]; then
    v="FAIL: sectors written: $(sectors "$W/pristine.img" "$W/decline.img")(expected $MARK only)"
fi
verdict keep-never "$v"

# K3: started by a BIOS, the offer stays away.
cat > "$W/keep3.steps" <<EOF
$LOGIN_FIRST
expect Keep files: not offered at root's login: root asked not to be asked again
sleep 5
EOF
IMG="$W/decline.img" why=$(boot keep3 bios pc "$W/keep3.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep3.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep3.log") && [ -n "$g" ]; then v="FAIL: $g"
elif grep -q "Keep files: the window asks" <<<"$(text "$W/keep3.log")"; then
    v="FAIL: the window asked all the same"
fi
verdict keep-not-again "$v"

# K4: on a fresh copy, "Set up" with root's password.
cat > "$W/keep4.steps" <<EOF
$LOGIN_FIRST
expect Keep files: offered at root's login
expect Keep files: the window asks
sleep 4
key ret
sleep 3
type secret12
expect Keep files: the window started the setup
expect Keep files: done -
expect Keep files: the window shows the recovery key
sleep 4
screendump $W/keep-key.ppm
key ret
expect Keep files: the window says it is done
sleep 4
screendump $W/keep-done.ppm
sleep 2
EOF
IMG="$W/keep.img" why=$(boot keep4 uefi pc "$W/keep4.steps")
shot keep-key
shot keep-done
v=PASS
size=$(stat -c %s "$W/keep.iso")
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep4.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep4.log") && [ -n "$g" ]; then v="FAIL: $g"
elif ! cmp -s -n 512 "$W/pristine.img" "$W/keep.img"; then
    v="FAIL: sector 0 (the boot code, the protective MBR) changed"
elif [ "$(start_changed "$W/pristine.img" "$W/keep.img")" != "1 2 " ]; then
    v="FAIL: sectors written at the start: $(start_changed "$W/pristine.img" "$W/keep.img")(expected 1 2: the main GPT)"
elif ! cmp -s -i 7680 -n $((OWN - 7680)) "$W/pristine.img" "$W/keep.img"; then
    v="FAIL: the boot partitions, Limine's stages or the gap before the own space changed"
elif ! blank "$W/other-usb.img"; then
    v="FAIL: the other USB disk was written to"
elif ! blank "$W/nvme.img"; then
    v="FAIL: the NVMe SSD was written to"
elif ! grep -q "Partition usb[0-9]*p4 .* was created" <<<"$(text "$W/keep4.log")"; then   # (usb0 or usb1: see gated)
    v="FAIL: no partition 4 - $(text "$W/keep4.log" | grep -m1 "Keep files: .*fail\|job [0-9]* failed")"
elif command -v sgdisk >/dev/null && ! sgdisk -v "$W/keep.img" 2>&1 | grep -q "No problems found"; then
    v="FAIL: sgdisk -v: $(sgdisk -v "$W/keep.img" 2>&1 | grep -iv "^$\|warning" | head -n 2 | tr '\n' ' ')"
elif command -v sgdisk >/dev/null && ! sgdisk -i 4 "$W/keep.img" 2>&1 | grep -q "Kovalen homes"; then
    v="FAIL: partition 4 is not named \"Kovalen homes\""
fi
verdict keep-setup "$v"

# K5: started again (UEFI, q35, the console entry): root's password is the
# one chosen - the accounts were kept - and a file is written.
cat > "$W/keep5.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type echo kept-across-restarts > /home/root/kept.txt
expect @kovalen:
type sync
expect @kovalen:
sleep 3
EOF
IMG="$W/keep.img" why=$(boot keep5 uefi q35 "$W/keep5.steps")
v=PASS
t=$(text "$W/keep5.log")
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep5.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep5.log") && [ -n "$g" ]; then v="FAIL: $g"
elif grep -q "New password:" <<<"$t"; then v="FAIL: root had to choose a password again"
fi
verdict keep-write "$v"

# K6: again (BIOS, pc, console): the file is there; a second one written.
cat > "$W/keep6.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type cat /home/root/kept.txt
expect kept-across-restarts
type echo written-again > /home/root/again.txt
expect @kovalen:
type sync
expect @kovalen:
sleep 3
EOF
IMG="$W/keep.img" why=$(boot keep6 bios pc "$W/keep6.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep6.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep6.log") && [ -n "$g" ]; then v="FAIL: $g"
fi
verdict keep-read "$v"

# K7: again (BIOS, q35, the desktop): it starts, and nothing is offered.
cat > "$W/keep7.steps" <<'EOF'
expect Session: login screen started
sleep 4
# The login screen's first stage: Enter opens the sign-in.
key ret
type root
type secret12
expect Session: the desktop is ready
expect Keep files: not offered at root's login: Your files are kept encrypted
sleep 4
EOF
IMG="$W/keep.img" why=$(boot keep7 bios q35 "$W/keep7.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep7.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep7.log") && [ -n "$g" ]; then v="FAIL: $g"
elif grep -q "Keep files: the window asks" <<<"$(text "$W/keep7.log")"; then
    v="FAIL: the window asked all the same"
fi
verdict keep-desktop "$v"

# K8: again (UEFI, pc, console): the file written at the last normal
# console start is there too.
cat > "$W/keep8.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type cat /home/root/again.txt
expect written-again
sleep 2
EOF
IMG="$W/keep.img" why=$(boot keep8 uefi pc "$W/keep8.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep8.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep8.log") && [ -n "$g" ]; then v="FAIL: $g"
fi
verdict keep-read-2 "$v"

# K9: an app installed into the kept files (PLAN.md "After Stage F",
# items 2-6): packed on the stick from a copy of /bin/hello, installed by
# root, run; started again (BIOS, q35, console), it still runs.
cat > "$W/keep9.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type mkdir /home/root/tiny
expect @kovalen:
type cp /bin/hello /home/root/tiny/tiny
expect @kovalen:
type echo name=tiny > /home/root/tiny/app.conf
expect @kovalen:
type echo version=1 >> /home/root/tiny/app.conf
expect @kovalen:
type echo program=tiny >> /home/root/tiny/app.conf
expect @kovalen:
type kondensar pack /home/root/tiny /home/root/tiny.kapp
expect packed tiny 1 into
type install /home/root/tiny.kapp --yes
expect tiny 1 installed.
type run tiny from-the-stick
expect "from-the-stick"
type sync
expect @kovalen:
sleep 3
EOF
IMG="$W/keep.img" why=$(boot keep9 uefi pc "$W/keep9.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep9.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep9.log") && [ -n "$g" ]; then v="FAIL: $g"
fi
verdict app-install "$v"

# K10: started again, the app runs; then changed behind the list's back
# (root makes its app.conf writable and adds a line - what an edit of the
# partition offline would do: it is encrypted, so the host can't): from
# the next start it is refused, with "install it again".
cat > "$W/keep10.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type run tiny after-a-restart
expect "after-a-restart"
type chmod 644 /InstalledApps/tiny/app.conf
expect @kovalen:
type echo description=changed >> /InstalledApps/tiny/app.conf
expect @kovalen:
type sync
expect @kovalen:
sleep 3
EOF
IMG="$W/keep.img" why=$(boot keep10 bios q35 "$W/keep10.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep10.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep10.log") && [ -n "$g" ]; then v="FAIL: $g"
fi
verdict app-kept "$v"

cat > "$W/keep11.steps" <<'EOF'
menu
key down
key ret
expect Kovalen login:
sleep 2
type root
expect Password:
type secret12
expect @kovalen:
sleep 2
type run tiny
expect has changed since it was installed
type apps
expect install it again
sleep 2
EOF
IMG="$W/keep.img" why=$(boot keep11 uefi q35 "$W/keep11.steps")
v=PASS
if [ -n "$why" ]; then v="FAIL: $why"
elif c=$(crashed "$W/keep11.log"); then v="FAIL: $c"
elif g=$(gated "$W/keep11.log") && [ -n "$g" ]; then v="FAIL: $g"
elif grep -q "Hello from user mode" <<<"$(text "$W/keep11.log")"; then
    v="FAIL: the changed app ran"
fi
verdict app-changed-refused "$v"

# After every start: the boot area and the other disks as they were.
v=PASS
if ! cmp -s -n 512 "$W/pristine.img" "$W/keep.img"; then
    v="FAIL: sector 0 changed"
elif [ "$(start_changed "$W/pristine.img" "$W/keep.img")" != "1 2 " ]; then
    v="FAIL: sectors changed at the start: $(start_changed "$W/pristine.img" "$W/keep.img")"
elif ! cmp -s -i 7680 -n $((OWN - 7680)) "$W/pristine.img" "$W/keep.img"; then
    v="FAIL: the boot partitions, Limine's stages or the gap before the own space changed"
elif ! blank "$W/other-usb.img"; then
    v="FAIL: the other USB disk was written to"
elif ! blank "$W/nvme.img"; then
    v="FAIL: the NVMe SSD was written to"
fi
verdict keep-untouched "$v"
EXTRA=()
MEM=1G
rm -f "$W/pristine.img" "$W/decline.img" "$W/other-usb.img" "$W/nvme.img"
fi

if [ $failures -eq 0 ]; then
    echo "==> THE STICK TAKES A PARTITION AFTER ITS BOOT PARTITIONS, KEEPS FILES AND STILL STARTS (logs in $W/)"
    exit 0
fi
echo "==> $failures CASE(S) FAILED (logs in $W/)"
exit 1
