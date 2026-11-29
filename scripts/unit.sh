#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later

case "${DJSDEV_UNIT:-djs1000}" in
    djs1000) APP_NAME=EP113_Main_R; LEGACY_HOME="$HOME/djs"; SP16=0 ;;
    sp16)    APP_NAME=EP085_Main_R; LEGACY_HOME="$HOME/sp16"; SP16=1 ;;
    *) echo "Unknown emulator unit: $DJSDEV_UNIT (use djs1000 or sp16)" >&2; exit 1 ;;
esac
APP="/root/pdj/$APP_NAME"
APP_PATTERN="(/root/pdj/|[.]/)$APP_NAME"
case "${XDG_DATA_HOME:-}" in
    /*) DJS_STORAGE="$XDG_DATA_HOME/djs1000-emulator" ;;
    *)  DJS_STORAGE="$HOME/.local/share/djs1000-emulator" ;;
esac
DEFAULT_HOME="$DJS_STORAGE/${DJSDEV_UNIT:-djs1000}"
installed_home() {
    [ -f "$1/.djs1000-emu" ] || [ -f "$1/root${2:-$APP}" ] || [ -f "$1/.slot-copying" ]
}
preferred_home() {
    if ! installed_home "$1" "${3:-$APP}" && installed_home "$2" "${3:-$APP}"; then
        printf '%s\n' "$2"
    else
        printf '%s\n' "$1"
    fi
}
BASE_HOME="$(preferred_home "$DEFAULT_HOME" "$LEGACY_HOME")"
DJS="${DJS_HOME:-$BASE_HOME}"
