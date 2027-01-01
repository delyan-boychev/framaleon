#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Replaces Framaleon.app with the one in a downloaded disk image. The app starts this and closes:
#     update_macos.sh PID IMAGE APP VERSION start|close [SECONDS]
# After SECONDS (30) it ends an app that does not close.
# The old app stays until the new one has shown that it runs. When anything fails, the old one is there as before.
# While it works, the file `installing` beside the image holds its process number. What it did is in FOLDER.log.
set -u

main() {
    pid=$1 image=$2 app=$3 version=$4 then=$5 patience=${6:-30}
    new="$app.new" old="$app.old" mount=$(mktemp -d) folder=$(dirname "$image")
    exec > "$folder.log" 2>&1
    echo $$ > "$folder/installing"
    say "update to $version, waiting for $pid to close"
    waited=0
    while kill -0 "$pid" 2> /dev/null; do
        # It has saved its settings before it started this.
        if [ $waited -eq $((patience * 5)) ]; then say "still open after $patience s, ending it"; kill -KILL "$pid"; fi
        sleep 0.2
        waited=$((waited + 1))
    done
    say "closed"
    rm -rf "$new"
    if hdiutil attach "$image" -nobrowse -readonly -noautoopen -quiet -mountpoint "$mount"; then
        ditto "$mount/Framaleon.app" "$new" || rm -rf "$new"
        hdiutil detach "$mount" -quiet || hdiutil detach "$mount" -force -quiet
    fi
    say "copied"
    if [ -d "$new" ] && codesign --verify --deep --strict "$new" && runs "$new"; then
        say "the new one runs"
        rm -rf "$old"
        if mv "$app" "$old"; then
            if mv "$new" "$app" && runs "$app"; then
                rm -rf "$old"
                say "installed"
            else
                rm -rf "$app"
                mv "$old" "$app"
                say "the old one is back"
            fi
        fi
    fi
    rm -rf "$new"
    rmdir "$mount"
    rm -f "$folder/installing"
    # -n: a new one, even if the old one is showing that it has to wait.
    if [ "$then" = start ]; then open -n "$app"; fi
    say "done"
}

say() { echo "$(date "+%F %T") $1"; }

# It answers "framaleon-live 1.1.0 (SDL ...)".
runs() { [ "$("$1/Contents/MacOS/framaleon-live" --version | cut -d " " -f 2)" = "$version" ]; }

# Read as a whole before it starts: the app that holds this file is about to be replaced.
main "$@"
exit
