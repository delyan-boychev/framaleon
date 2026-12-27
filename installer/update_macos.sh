#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Replaces Framaleon.app with the one in a downloaded disk image. The app starts this and closes:
#     update_macos.sh PID IMAGE APP VERSION start|close
# The old app stays until the new one has shown that it runs. When anything fails, the old one is there as before.
set -u

main() {
    pid=$1 image=$2 app=$3 version=$4 then=$5
    new="$app.new" old="$app.old" mount=$(mktemp -d)
    waited=0
    while kill -0 "$pid" 2> /dev/null && [ $waited -lt 150 ]; do sleep 0.2; waited=$((waited + 1)); done
    if ! kill -0 "$pid" 2> /dev/null; then
        rm -rf "$new"
        if hdiutil attach "$image" -nobrowse -readonly -noautoopen -quiet -mountpoint "$mount"; then
            ditto "$mount/Framaleon.app" "$new" || rm -rf "$new"
            hdiutil detach "$mount" -quiet || hdiutil detach "$mount" -force -quiet
        fi
        if [ -d "$new" ] && codesign --verify --deep --strict "$new" && runs "$new"; then
            rm -rf "$old"
            if mv "$app" "$old"; then
                if mv "$new" "$app" && runs "$app"; then
                    rm -rf "$old"
                else
                    rm -rf "$app"
                    mv "$old" "$app"
                fi
            fi
        fi
        rm -rf "$new"
    fi
    rmdir "$mount"
    if [ "$then" = start ]; then open "$app"; fi
}

# It answers "framaleon-live 1.1.0 (SDL ...)".
runs() { [ "$("$1/Contents/MacOS/framaleon-live" --version | cut -d " " -f 2)" = "$version" ]; }

# Read as a whole before it starts: the app that holds this file is about to be replaced.
main "$@"
exit
