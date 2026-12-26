#!/bin/sh
# Optional physical SD commissioning. Never reset credentials on an APP
# upgrade, absent SD request, or after successful commissioning.
# Do not source the SD file: it is data, not a shell script.
umask 077

CONFIG_DIR=/etc/config
MOUNTS=/proc/mounts
MARKER="$CONFIG_DIR/.lsc-root-provisioned"
LOCK=/tmp/lsc-root-provision.lock
PASSWD="$CONFIG_DIR/passwd"
SHADOW="$CONFIG_DIR/shadow"

log() { printf '%s\n' "[provision] $*"; }
fail() { log "$*"; exit 1; }

# Only the explicit physical commissioning path can replace root credentials.
[ ! -e "$MARKER" ] || exit 0
SD_CONFIG=
while read -r DEV MOUNTPOINT REST; do
    case "$DEV" in /dev/mmcblk[0-9]*) ;; *) continue ;; esac
    case "$MOUNTPOINT" in /mnt|/mnt/*|/media|/media/*) ;; *) continue ;; esac
    CANDIDATE="$MOUNTPOINT/lsc-provision.conf"
    if [ -f "$CANDIDATE" ] && [ ! -L "$CANDIDATE" ] && [ -r "$CANDIDATE" ]; then
        [ -z "$SD_CONFIG" ] || fail "Multiple SD provisioning files; refusing to proceed"
        SD_CONFIG="$CANDIDATE"
    fi
done < "$MOUNTS"
[ -n "$SD_CONFIG" ] || exit 0

# Refuse concurrent runs. A reboot clears this runtime lock.
mkdir "$LOCK" 2>/dev/null || fail "Provisioning lock already present"
WORK=
SHADOW_CHANGED=0
PASSWD_CHANGED=0
NEED_PASSWD=0
cleanup() {
    # If only the shadow half of the two-file commit completed, restore it.
    if [ "$SHADOW_CHANGED" = 1 ] && [ "$NEED_PASSWD" = 1 ] &&
       [ "$PASSWD_CHANGED" = 0 ] && [ -n "$WORK" ]; then
        if mv -f "$WORK/shadow.old" "$SHADOW"; then
            sync
        else
            log "Shadow rollback failed; private backup retained in $WORK"
            WORK=
        fi
    fi
    if [ -n "$WORK" ]; then rm -rf "$WORK"; fi
    rmdir "$LOCK" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
[ ! -e "$MARKER" ] || exit 0

# Bounded, simple key=value parser. No expansion of SD-supplied values.
REQUEST=
HAVE_PASSWORD=0
PASSWORD=
CR=$(printf '\r')
SIZE=$(wc -c < "$SD_CONFIG") || fail "Cannot read provisioning file"
[ "$SIZE" -le 1024 ] || fail "Provisioning file too large"
while IFS= read -r LINE || [ -n "$LINE" ]; do
    LINE=${LINE%"$CR"}
    case "$LINE" in
        ''|'#'*) ;;
        provision_root=0|provision_root=1)
            [ -z "$REQUEST" ] || fail "Duplicate provision_root"
            REQUEST=${LINE#*=}
            ;;
        root_password=*)
            [ "$HAVE_PASSWORD" = 0 ] || fail "Duplicate root_password"
            HAVE_PASSWORD=1
            PASSWORD=${LINE#*=}
            ;;
        *) fail "Invalid provisioning file (unknown field)" ;;
    esac
done < "$SD_CONFIG"
[ "$REQUEST" = 1 ] || exit 0
if [ "$HAVE_PASSWORD" = 0 ]; then
    # Deliberately only for an explicitly commissioned physical SD.
    PASSWORD=telnet
    log "Explicit SD commissioning: development default selected"
fi
[ -n "$PASSWORD" ] && [ "${#PASSWORD}" -le 128 ] || fail "Invalid password length"
case "$PASSWORD" in *[![:print:]]*) fail "Password contains unsupported control characters" ;; esac

# Validate the actual account layout before touching credentials.
[ -f "$PASSWD" ] && [ ! -L "$PASSWD" ] || fail "Unsupported passwd file"
ROOT_KIND=$(awk -F: '
    $1 == "root" {
        n++
        if (NF < 7 || $3 != "0") invalid=1
        kind=($2 == "x" ? "shadow" : "direct")
    }
    END { if (n != 1 || invalid) exit 1; print kind }
' "$PASSWD") || fail "Unexpected root passwd entry"
HAVE_SHADOW=0
if [ -e "$SHADOW" ] || [ -L "$SHADOW" ]; then
    [ -f "$SHADOW" ] && [ ! -L "$SHADOW" ] || fail "Unsupported shadow file"
    awk -F: '$1 == "root" { n++; if (NF < 2) invalid=1 }
        END { exit (n != 1 || invalid) }' "$SHADOW" || fail "Unexpected root shadow entry"
    HAVE_SHADOW=1
fi
if [ "$ROOT_KIND" = shadow ]; then
    [ "$HAVE_SHADOW" = 1 ] || fail "Missing shadow file"
else
    NEED_PASSWD=1
fi

# BusyBox 1.30.1 on this device supports sha512 and -P 0 (stdin).
# The plaintext password is never used as an argument to mkpasswd or logged.
HASH=$(busybox mkpasswd -m sha512 -P 0 <<PASSWORD_INPUT
$PASSWORD
PASSWORD_INPUT
) || fail "SHA-512 password hash generation failed"
unset PASSWORD LINE
case "$HASH" in '$6$'*) ;; *) fail "Unexpected password hash scheme" ;; esac
case "$HASH" in *[!A-Za-z0-9./$=]*) fail "Invalid password hash" ;; esac

# Private staging in the same JFFS2 filesystem; original files remain
# unchanged until every replacement has been successfully prepared.
STAGE="$CONFIG_DIR/.lsc-provision.$$"
mkdir "$STAGE" || fail "Cannot create staging directory"
WORK=$STAGE
chmod 700 "$WORK" || fail "Cannot protect staging directory"
stage_root() {
    SOURCE=$1
    DEST=$2
    cp -p "$SOURCE" "$DEST" || return 1
    awk -F: -v OFS=: -v hash="$HASH" '
        $1 == "root" { $2=hash; n++ }
        { print }
        END { if (n != 1) exit 1 }
    ' "$SOURCE" > "$DEST"
}

if [ "$NEED_PASSWD" = 1 ]; then
    stage_root "$PASSWD" "$WORK/passwd.new" || fail "Cannot stage passwd"
fi
if [ "$HAVE_SHADOW" = 1 ]; then
    cp -p "$SHADOW" "$WORK/shadow.old" || fail "Cannot stage shadow backup"
    stage_root "$SHADOW" "$WORK/shadow.new" || fail "Cannot stage shadow"
    chmod 600 "$WORK/shadow.new" || fail "Cannot protect shadow"
fi
unset HASH
printf 'version=1\n' > "$WORK/complete" || fail "Cannot stage marker"
sync

# Shadow first, then passwd if it contains a direct hash. If passwd points
# to shadow, leave its x field and all other passwd entries untouched.
if [ "$HAVE_SHADOW" = 1 ]; then
    mv -f "$WORK/shadow.new" "$SHADOW" || fail "Cannot commit shadow"
    SHADOW_CHANGED=1
fi
if [ "$NEED_PASSWD" = 1 ]; then
    mv -f "$WORK/passwd.new" "$PASSWD" || fail "Cannot commit passwd"
    PASSWD_CHANGED=1
fi
sync
mv -f "$WORK/complete" "$MARKER" || fail "Credentials changed but marker write failed"
sync
log "Root provisioning completed; remove the SD provisioning file"
exit 0
