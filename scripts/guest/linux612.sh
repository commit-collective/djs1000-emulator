#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Starts the stick's app $DJSDEV_APP as the boot menu does once Linux 6.12
# runs: from apps/ID/app.ini, in the app's folder, with its environment. Run
# by init.sh, which ends with it.
STICK=/mnt/sp16
DIR=$STICK/apps/$DJSDEV_APP

fail() {
    echo "[djsemu] $DJSDEV_APP: $*" >&2
    exit 1
}

case $DJSDEV_APP in
"" | *[!a-z0-9_-]*) fail "not an app's folder name (a-z, 0-9, _ and -)" ;;
esac
[ -f "$DIR/app.ini" ] || fail "no apps/$DJSDEV_APP/app.ini on the stick"

exe=
args=
kernel=
data=
BOOTMENU_UNIT=${DJSDEV_UNIT:-djs1000}
BOOTMENU_APP_ID=$DJSDEV_APP
BOOTMENU_APP_DIR=$DIR
BOOTMENU_STICK=$STICK
export BOOTMENU_UNIT BOOTMENU_APP_ID BOOTMENU_APP_DIR BOOTMENU_STICK
CR=$(printf '\r')

# ${STICK} and ${APP_DIR} in a value, and nothing else a shell would expand.
expand() {
    value=$1
    while :; do
        case $value in
        *'${STICK}'*) value=${value%%'${STICK}'*}$STICK${value#*'${STICK}'} ;;
        *'${APP_DIR}'*) value=${value%%'${APP_DIR}'*}$DIR${value#*'${APP_DIR}'} ;;
        *) break ;;
        esac
    done
}

while IFS= read -r line || [ -n "$line" ]; do
    line=${line%"$CR"}
    key=${line%%=*}
    value=${line#*=}
    case $line in
    exe=*) exe=$value ;;
    args=*) args=$value ;;
    kernel=*) kernel=$value ;;
    data=*) data=${value%/} ;;
    env=*=*)
        name=${value%%=*}
        case $name in
        "" | [0-9]* | *[!A-Za-z0-9_]*) fail "env=$name is not a variable's name" ;;
        BOOTMENU_* | DJSDEV_* | HOME | LD_PRELOAD) echo "[djsemu] $DJSDEV_APP: env=$name is not the app's to set" >&2 ;;
        *)
            expand "${value#*=}"
            export "$name=$value"
            ;;
        esac
        ;;
    esac
done < "$DIR/app.ini"

[ "$kernel" = 6.12 ] || fail "app.ini has no kernel=6.12: it is for the unit's own kernel, start it from the boot menu"
case $exe in
"" | /* | .. | ../* | */.. | */../*) fail "app.ini needs exe=, a file in the app's folder" ;;
esac
[ -f "$DIR/$exe" ] || fail "$exe is not in the app's folder"
# Where its settings go: data=, or data/ID, or the older ID-data when only that one is there.
case $data in
none) HOME=/tmp/home-$DJSDEV_APP ;;
/* | .. | ../* | */.. | */../*) fail "data= must be a folder on the stick" ;;
?*) HOME=$STICK/$data ;;
*)
    HOME=$STICK/data/$DJSDEV_APP
    if [ ! -d "$HOME" ] && [ -d "$STICK/$DJSDEV_APP-data" ]; then HOME=$STICK/$DJSDEV_APP-data; fi
    ;;
esac
export HOME
mkdir -p "$HOME"
cd "$DIR" || exit 1
echo "[djsemu] start $DIR/$exe (Linux 6.12)"
set -f    # args are split on white space only
case $exe in
*.sh) /bin/sh "./$exe" $args ;;
*) "./$exe" $args ;;
esac
code=$?
echo "[djsemu] $DJSDEV_APP ended with $code"
exit $code
