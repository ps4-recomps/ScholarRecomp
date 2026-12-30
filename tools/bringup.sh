#!/bin/sh
# Bring-up loop: rebuild the loader, run Dark Souls II: SotFS for a while without the launcher, and show
# where it stopped. Usage (Git Bash, repo root): tools/bringup.sh [seconds] [run name]
# Needs the game installed (ds2-loader.exe --install <pkg>): it runs from the default paths.
set -u
seconds=${1:-60}
name=${2:-run}
mkdir -p build/ds2logs build/ds2user
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 > build/ds2logs/build-$name.log 2>&1 || {
    grep -E "error:|FAILED" build/ds2logs/build-$name.log | head -20
    echo "build failed: build/ds2logs/build-$name.log"
    exit 1
}
PATH="/c/msys64/clang64/bin:$PATH" timeout $((seconds + 60)) build/cmake/clang64/bin/ds2-loader.exe \
    --user build/ds2user --logs build/ds2logs --no-launcher --timeout "$seconds" \
    > build/ds2logs/console-$name.txt 2>&1
echo "exit $?"
grep -E "^STOP|^API:|^Caller|Unhandled|exception|crash" build/ds2logs/console-$name.txt | head -12
grep -E "^Runtime: (guest threads|semaphores|files opened|audio|avplayer|pad reads|save data|direct memory)" build/ds2logs/console-$name.txt
echo "lines: $(wc -l < build/ds2logs/console-$name.txt), log: build/ds2logs/console-$name.txt"
