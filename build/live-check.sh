#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the checks that only a real desktop session can make on the installed Kensa and writes a report (see --help)
set -eu

app=io.github.the_beper.Kensa
# The command the message box of a missing grant shows, overrideCommand in src/qml/Main.qml, copied so that the script stays one file (a test keeps the two equal)
grant_command='flatpak override --user --talk-name=org.freedesktop.Flatpak io.github.the_beper.Kensa'
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
checkout=0
if [ "$here" = "$root/build" ] && [ -f "$root/build/build-env.sh" ] && [ -f "$root/CMakeLists.txt" ]; then checkout=1; fi

usage() {
    cat <<'USAGE'
Runs on a real desktop session the checks that the tests and CI cannot make, against the Kensa Flatpak installed for this user: how its helper starts on the host, restarts and degrades, what pkexec shows, and the systemd client on the real buses. It runs on the host, not in the build container, because it needs the installed Flatpak, the host's SELinux or AppArmor and the session's polkit agent. It starts Kensa offscreen, so no window appears (except for --visual), and it touches only the user installation and the user overrides of Kensa. The script is one file: copy it into a virtual machine with the bundle, and the steps that need a checkout are skipped.

Usage: build/live-check.sh [--bundle FILE] [--update-bundle FILE] [--pkexec] [--spikes FILE|build] [--visual] [--only STEP,...] [--report FILE]
  --bundle FILE         first install this bundle as a user installation (flatpak install --user -y FILE)
  --update-bundle FILE  also check an update while Kensa runs: another bundle is installed over the running one
  --pkexec              also run the pkexec checks: three calls, each behind an administrator password in the session's polkit dialog. This runs the helper file of the installed Kensa as root (the system installation's when there is one, else the user installation's, a file you can write to): use it only with a bundle you built or trust
  --spikes FILE         also check the systemd client with a kensa-helper built with the `spikes` Cargo feature; "build" builds it in a checkout
  --visual              also show Kensa in a window in the start and grant steps (any graphical session) and open the prototype pages (checkout and Wayland session only), and ask what you see
  --only STEP,...       run only these steps: env, start, capture, restart, hang, update, grant, pkexec, spikes, visual
  --report FILE         where to write the report (default: dist/live-check-<date>-<time>.txt in a checkout, kensa-live-check-<date>-<time>.txt in the current folder elsewhere)

The capture step runs the installed helper's capture command on the host and in the sandbox. It reads the /proc files of every process as you, and checks that the archive holds none of your user name, full name, host name, home folder or machine id. The archive is deleted when the step ends.

The hang step stops the helper with SIGSTOP: Kensa must report it as hung, kill it and start another. A helper that is still stopped when the step ends is resumed and killed.

One line per check (PASS, FAIL, SKIP, INFO, or LOOK for what only eyes can judge, with your answer) is printed and written to the report, followed by the relevant lines of Kensa's log. $HOME is written as ~, and the machine id, the user name, the full name of the account and the host name are replaced where they stand as whole words: read the report before you share it. The exit status is 1 when a check failed and 2 for a wrong call or a refusal (root, another run in progress, a grant override left by an interrupted run, a report that cannot be written, --spikes build without a checkout). Kensa must not be running when the script starts, and a Kensa that the script starts is ended with flatpak kill, at the end or when you interrupt it. The grant step removes the grant with a user override of Kensa, then gives it back with the command that Kensa's message box shows, and restores your user override from a copy.
USAGE
}

die() {
    echo "$*" >&2
    exit 2
}

bundle=
update_bundle=
do_pkexec=0
spikes=
visual=0
only=
report=
while [ $# -gt 0 ]; do
    case $1 in
    -h | --help) usage; exit 0 ;;
    --pkexec) do_pkexec=1 ;;
    --visual) visual=1 ;;
    --bundle | --update-bundle | --spikes | --only | --report)
        [ $# -ge 2 ] || die "$1 needs a value"
        case $1 in
        --bundle) bundle=$2 ;;
        --update-bundle) update_bundle=$2 ;;
        --spikes) spikes=$2 ;;
        --only) only=$2 ;;
        --report) report=$2 ;;
        esac
        shift
        ;;
    *) die "unknown option $1" ;;
    esac
    shift
done

all_steps="env start capture restart hang update grant pkexec spikes visual"
steps=$all_steps
if [ -n "$only" ]; then
    steps=$(printf '%s' "$only" | tr ',' ' ')
    for step in $steps; do
        case " $all_steps " in
        *" $step "*) ;;
        *) die "unknown step $step: the steps are $all_steps" ;;
        esac
    done
fi
wanted() {
    case " $steps " in
    *" $1 "*) return 0 ;;
    esac
    return 1
}

[ "$(id -u)" -ne 0 ] || die "refusing to run as root: the checks are for the user's own session and installation"
for file in "$bundle" "$update_bundle"; do
    [ -z "$file" ] || [ -f "$file" ] || die "no such bundle: $file"
done
case $spikes in
'' | build) ;;
*) [ -f "$spikes" ] && [ -x "$spikes" ] || die "no executable helper at $spikes" ;;
esac
[ "$spikes" != build ] || [ "$checkout" = 1 ] || die "--spikes build needs a checkout: pass the file of a kensa-helper built with the spikes feature"

stamp=$(date +%Y%m%d-%H%M%S)
if [ -z "$report" ]; then
    if [ "$checkout" = 1 ]; then report=$root/dist/live-check-$stamp.txt; else report=$PWD/kensa-live-check-$stamp.txt; fi
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/kensa-live-check.XXXXXX")
failed=0
kensa_pid=
helper_pid=
kensa_broken=0
log=
logs=
sleep_pids=
override_file=${FLATPAK_USER_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/flatpak}/overrides/$app
override_dirty=0
had_override=0
appendix_done=0
started=0
reinstalled=0
helper_ppid=
helper_start=
h_line=0
run_at=0
sample_n=0
sample_secs=0
sample_text=
kensa_started=0
missing_reported=0
installation=
inst_flag=
answer=
text=
stopped_pid=
stopped_ppid=
stopped_start=

# Whole-word names of the user, the account's full name and the host are replaced; the generic words (the distribution, the desktop) stay, whatever the names are
ere() { printf '%s' "$1" | sed 's/[][(){}.*+?^$|\\/]/\\&/g'; }
osrelease=/etc/os-release
[ -r "$osrelease" ] || osrelease=/usr/lib/os-release
os_info="
unknown
"
if [ -r "$osrelease" ]; then
    # shellcheck disable=SC1090
    os_info=$(. "$osrelease" && printf '%s\n%s\n%s\n' "${ID:-}" "${NAME:-unknown}" "${VERSION_ID:-}")
fi
os_id=$(printf '%s\n' "$os_info" | sed -n 1p)
os_name=$(printf '%s\n' "$os_info" | sed -n 2p)
os_version=$(printf '%s\n' "$os_info" | sed -n 3p)
generic=$(printf '%s %s %s %s user users admin test kensa flatpak localhost' "$os_id" "${XDG_CURRENT_DESKTOP:-}" "${XDG_SESSION_TYPE:-}" "$(uname -s)" | tr 'A-Z:' 'a-z ')
user_name=$(id -un 2>/dev/null || true)
account=$(getent passwd "$user_name" 2>/dev/null || grep "^$user_name:" /etc/passwd 2>/dev/null || true)
full_name=$(printf '%s\n' "$account" | head -n 1 | cut -d: -f5 | cut -d, -f1)
names=$tmp/names
{
    printf 'user:%s\n' "$user_name"
    printf 'host:%s\n' "$(cat /proc/sys/kernel/hostname 2>/dev/null || true)"
    printf 'name:%s\n' "$full_name"
    set -f
    for word in $full_name; do printf 'name:%s\n' "$word"; done
    set +f
} > "$names"
scrub=$tmp/scrub.sed
{
    case ${HOME:-} in
    '' | /) ;;
    *) printf 's/%s/~/g\n' "$(ere "$HOME")" ;;
    esac
    while IFS= read -r pair; do
        name=${pair#*:}
        lower=$(printf '%s' "$name" | tr 'A-Z' 'a-z')
        case " $generic " in
        *" $lower "*) continue ;;
        esac
        if [ "${#name}" -ge 2 ]; then
            printf 's/(^|[^A-Za-z0-9_-])%s([^A-Za-z0-9_-]|$)/\\1<%s>\\2/g\n' "$(ere "$name")" "${pair%%:*}"
        fi
    done < "$names"
    machine=$(cat /etc/machine-id 2>/dev/null || true)
    if [ -n "$machine" ]; then printf 's/%s/<machine-id>/g\n' "$(ere "$machine")"; fi
} > "$scrub"

# Two passes, since a match consumes the character after it and so hides an adjacent occurrence from the first
scrubbed() { sed -E -f "$scrub" | sed -E -f "$scrub"; }
say() {
    line=$(printf '%s\n' "$1" | scrubbed)
    printf '%s\n' "$line"
    printf '%s\n' "$line" >> "$report"
}
# What the user sees and answers, never written to the report
note() { printf '%s\n' "$*"; }
oneline() { tr '\n\r\t' '   ' | sed 's/  */ /g; s/^ //; s/ $//' | cut -c1-400; }
pass() { say "PASS  $1${2:+: $2}"; }
fail() { say "FAIL  $1${2:+: $2}"; failed=$((failed + 1)); }
skip() { say "SKIP  $1${2:+: $2}"; }
info() { say "INFO  $1${2:+: $2}"; }
look() { say "LOOK  $1${2:+: $2}"; }

ask() {
    answer=
    while :; do
        printf '%s [y/n] ' "$1"
        read -r reply || { printf '\n'; return 0; }
        case $reply in
        [Yy]*) answer=yes; return 0 ;;
        [Nn]*) answer=no; return 0 ;;
        esac
    done
}
ask_text() {
    text=
    printf '%s ' "$1"
    read -r text || { printf '\n'; text=; }
    return 0
}

# Every flatpak call whose output is parsed runs in the C locale
fpc() { LC_ALL=C flatpak "$@"; }

# Field N (3 or later) of /proc/PID/stat, counted after the last ')' because the name may hold spaces and brackets
stat_field() { sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f$(($2 - 2)); }
# User plus system time of a process in clock ticks, empty when it cannot be read
cpu_ticks() {
    u=$(stat_field "$1" 14)
    s=$(stat_field "$1" 15)
    if [ -n "$u" ] && [ -n "$s" ]; then echo $((u + s)); fi
    return 0
}
comm_of() { cat "/proc/$1/comm" 2>/dev/null || true; }
alive() {
    state=$(stat_field "$1" 3)
    [ -n "$state" ] && [ "$state" != Z ]
}
# A signal goes only to a child of this script, so a PID that was reused by another process is never hit
signal_child() {
    if [ -n "$2" ] && [ "$(stat_field "$2" 4)" = "$$" ]; then kill -s "$1" "$2" 2> /dev/null || true; fi
    return 0
}
# The helper that said hello: same name, same parent and same start time as when the hello was read
helper_ours() {
    [ -n "$helper_pid" ] && [ "$(comm_of "$helper_pid")" = kensa-helper ] \
        && [ "$(stat_field "$helper_pid" 4)" = "$helper_ppid" ] && [ "$(stat_field "$helper_pid" 22)" = "$helper_start" ]
}
# The helper that the hang step stopped, while it is still that process
stopped_there() {
    [ -n "$stopped_pid" ] && alive "$stopped_pid" \
        && [ "$(stat_field "$stopped_pid" 4)" = "$stopped_ppid" ] && [ "$(stat_field "$stopped_pid" 22)" = "$stopped_start" ]
}
# Resumes and kills the helper that the hang step stopped; 0 when it was still there
release_stopped() {
    there=0
    if stopped_there; then
        kill -s CONT "$stopped_pid" 2> /dev/null || true
        kill -s KILL "$stopped_pid" 2> /dev/null || true
        there=1
    fi
    stopped_pid=
    [ "$there" = 1 ]
}
running_instance() { fpc ps --columns=application 2> /dev/null | grep -qx "$app"; }
# Waits up to SECONDS while the session lists an instance of Kensa: 0 when it lists none; an instance that just ended (Kensa, or a flatpak run --command such as the capture in the sandbox) stays listed for a moment
no_instance_within() {
    ni_from=$(now)
    while running_instance; do
        if calc -v seconds="$(elapsed "$ni_from")" -v limit="$1" 'BEGIN { exit !(seconds >= limit) }'; then return 1; fi
        sleep 0.2
    done
}
reap_kensa() {
    if [ -n "$kensa_pid" ]; then wait "$kensa_pid" 2> /dev/null || true; fi
    kensa_pid=
}

appendix() {
    appendix_done=1
    {
        printf '\n== Kensa log excerpts\n'
        for file in $logs; do
            printf '\n-- %s\n' "$(basename "$file" .log)"
            grep -v 'the sample [0-9][0-9]* is applied, ' "$file" | grep -E 'kensa\.|[Ww]arning|[Ee]rror|[Dd]enied|[Ff]ailed' | head -n 80 | scrubbed || true
        done
    } >> "$report"
}

# Ends the Kensa the script started with flatpak kill, then kills what is left; usage: stop_kensa [check|force]; check reports whether the helper of the last hello ended by itself within 3 s, force (cleanup on exit) also sends TERM first and reports nothing
stop_kensa() {
    stop_how=${1:-}
    if [ "$stop_how" = check ]; then
        # A helper that failed was ended by Kensa itself, so its end shows nothing
        if tail -n +$((h_line + 1)) "$log" 2> /dev/null | grep -qF 'the helper failed'; then
            skip "helper exit" "the log says 'the helper failed' after the hello of the helper $helper_pid, so its end would not show whether it ends with Kensa"
            stop_how=
        elif ! helper_ours; then
            skip "helper exit" "the helper $helper_pid was already gone when the script ended Kensa"
            stop_how=
        fi
    fi
    if [ -n "$kensa_pid" ]; then
        if [ "$stop_how" = force ]; then signal_child TERM "$kensa_pid"; fi
        fpc kill "$app" > /dev/null 2>&1 || true
        n=0
        while alive "$kensa_pid" && [ "$n" -lt 40 ]; do
            sleep 0.2
            n=$((n + 1))
        done
        if alive "$kensa_pid"; then
            if [ "$stop_how" = check ]; then
                info "Kensa end" "flatpak kill did not end Kensa within 8 s, so the script killed its flatpak run process"
                skip "helper exit" "Kensa was not ended by flatpak kill"
                stop_how=
            fi
            signal_child KILL "$kensa_pid"
        fi
        reap_kensa
    fi
    # The host helper ends with the app; it is killed only while it is still the process that said hello
    if [ -n "$helper_pid" ]; then
        ended_at=$(now)
        n=0
        while helper_ours && [ "$n" -lt 15 ]; do
            sleep 0.2
            n=$((n + 1))
        done
        if helper_ours; then
            if [ "$stop_how" = check ]; then fail "helper exit" "the helper $helper_pid still runs 3 s after Kensa ended: the script killed it"; fi
            kill -s KILL "$helper_pid" 2> /dev/null || true
        elif [ "$stop_how" = check ]; then
            pass "helper exit" "the helper $helper_pid ended by itself $(elapsed "$ended_at") s after Kensa ended"
        fi
        helper_pid=
    fi
    # A second launch hands over to a running instance, so the next start waits until the session has none
    if [ "$kensa_started" = 1 ]; then
        kensa_started=0
        if ! no_instance_within 8; then
            fpc kill "$app" > /dev/null 2>&1 || true
            sleep 1
            if running_instance; then echo "Kensa is still running: run flatpak kill $app" >&2; fi
        fi
    fi
}

drop_sleeps() {
    for pid in $sleep_pids; do
        signal_child TERM "$pid"
        wait "$pid" 2> /dev/null || true
    done
    sleep_pids=
}

restore_override() {
    [ "$override_dirty" = 1 ] || return 0
    override_dirty=0
    if [ "$had_override" = 1 ]; then
        cp -p "$tmp/override.saved" "$override_file" || echo "could not restore $override_file from $tmp/override.saved" >&2
    else
        rm -f "$override_file"
    fi
}

# A signal that arrives while this runs must not stop it half way
cleanup() {
    status=$?
    set +e
    trap '' INT TERM HUP QUIT
    trap - EXIT
    restore_override
    release_stopped
    stop_kensa force
    drop_sleeps
    if [ "$started" = 1 ] && [ "$appendix_done" = 0 ]; then
        say ""
        say "stopped before the end: the report is partial"
        appendix
    fi
    rm -rf "$tmp"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
trap 'exit 131' QUIT

# One run at a time, and never on top of the grant override of an interrupted run, which a later run would save as the original
runtime_dir=${XDG_RUNTIME_DIR:-}
[ -d "$runtime_dir" ] || die "no XDG_RUNTIME_DIR: run this inside the desktop session"
# Another user could pre-create the lock in a shared folder and block every run
[ "$(stat -c %u:%a "$runtime_dir")" = "$(id -u):700" ] || die "XDG_RUNTIME_DIR ($runtime_dir) must be yours with mode 700: run this inside your desktop session"
# The kernel releases the lock however the run ends, so it is never stale; the file is kept, because removing it would let a waiting run lock a new file while the old one is still held
lock_file=$runtime_dir/kensa-live-check.lock
exec 9>> "$lock_file"
flock -n 9 || die "another run of this script is going on (it holds $lock_file): wait for it to end"
if grep -qs 'org\.freedesktop\.Flatpak=none' "$override_file"; then
    die "$override_file already removes the host grant, probably from an interrupted run: delete its org.freedesktop.Flatpak=none line, or run: $grant_command"
fi
{ mkdir -p "$(dirname "$report")" && printf '' > "$report"; } 2> /dev/null || die "cannot write the report $report"

finish() {
    say ""
    say "$failed check(s) failed; the report is in $report"
    appendix
    [ "$failed" -eq 0 ] || exit 1
    exit 0
}

# The error line of a log that says the start on the host did not work
host_failure_text() {
    grep -E 'HostCommand failed|cannot open the helper|the app path is unknown|cannot create the socket pair|no helper on the host' "$1" | head -n 2 | sed 's/^kensa\.core\.host: //' | oneline
}

runtime_stop() {
    branch=$(grep -o 'org\.kde\.Platform/[^/ ]*/[^ )]*' "$1" | head -n 1 | cut -d/ -f3 || true)
    fail "KDE runtime" "it is missing: install it from a remote you already use, for example flatpak install --user flathub org.kde.Platform//${branch:-<branch named in the error>}, then run again"
    finish
}

# The newest hello line of a log, split into h_*
hello_lines() { grep 'the helper [0-9][0-9]* answers: ' "$1" 2>/dev/null || true; }
hello_count() { hello_lines "$1" | wc -l | tr -d ' '; }
read_hello() {
    line=$(hello_lines "$1" | tail -n 1)
    h_line=$(grep -n 'the helper [0-9][0-9]* answers: ' "$1" 2>/dev/null | tail -n 1 | cut -d: -f1 || true)
    h_line=${h_line:-0}
    h_pid=$(printf '%s' "$line" | sed -n 's/.*the helper \([0-9][0-9]*\) answers: .*/\1/p')
    h_version=$(printf '%s' "$line" | sed -n 's/.*answers: version \([^,]*\), mode .*/\1/p')
    h_mode=$(printf '%s' "$line" | sed -n 's/.*, mode \([^,]*\), name .*/\1/p')
    h_name=$(printf '%s' "$line" | sed -n 's/.*, name \([^,]*\), own file .*/\1/p')
    h_own=$(printf '%s' "$line" | sed -n 's/.*, own file \([^,]*\), host path .*/\1/p')
    h_host=$(printf '%s' "$line" | sed -n 's/.*, host path \(.*\)$/\1/p')
    helper_pid=
    if [ "$h_mode" = host ] && [ -n "$h_pid" ]; then
        helper_pid=$h_pid
        helper_ppid=$(stat_field "$h_pid" 4)
        helper_start=$(stat_field "$h_pid" 22)
    fi
    return 0
}

start_route() {
    if grep -q 'starting the helper on the host from the app path' "$1"; then
        echo apppath
    elif grep -q 'starting the helper on the host through its file' "$1"; then
        echo file
    else
        echo other
    fi
}

# The windowed looks of --visual need a graphical session, and no checkout
windowed() { [ "$visual" = 1 ] && { [ -n "${WAYLAND_DISPLAY:-}" ] || [ -n "${DISPLAY:-}" ]; }; }

# Starts Kensa offscreen, or in a window when the second argument is windowed; usage: start_kensa NAME [offscreen|windowed]
start_kensa() {
    log=$tmp/kensa-$1.log
    : > "$log"
    if running_instance; then note "Kensa is listed in this session: waiting up to 8 s for it to end"; fi
    if ! no_instance_within 8; then
        fail "$1" "Kensa is already running in this session, and a second launch would hand over to it: close it and run again"
        return 1
    fi
    logs="$logs $log"
    run_at=$(now)
    platform=--env=QT_QPA_PLATFORM=offscreen
    if [ "${2:-}" = windowed ]; then platform=; fi
    flatpak run ${platform:+"$platform"} '--env=QT_LOGGING_RULES=kensa.*=true' "$app" > "$log" 2>&1 < /dev/null 9>&- &
    kensa_pid=$!
    kensa_started=1
    return 0
}

# Waits for a hello after the first COUNT ones in LOG: 0 when it came, 1 when SECONDS passed, 2 when Kensa ended; usage: wait_hello LOG COUNT SECONDS
wait_hello() {
    n=0
    while :; do
        [ "$(hello_count "$1")" -le "$2" ] || return 0
        if [ -z "$kensa_pid" ] || ! alive "$kensa_pid"; then
            reap_kensa
            return 2
        fi
        [ "$n" -lt "$3" ] || return 1
        sleep 1
        n=$((n + 1))
    done
}

# Waits for a line of LOG after its line MARK that holds TEXT: 0 when it came, 1 after SECONDS, 2 when Kensa ended; usage: wait_line LOG MARK TEXT SECONDS
wait_line() {
    wl_from=$(now)
    while :; do
        if tail -n +$(($2 + 1)) "$1" 2> /dev/null | grep -qF -e "$3"; then return 0; fi
        if [ -z "$kensa_pid" ] || ! alive "$kensa_pid"; then return 2; fi
        if calc -v seconds="$(elapsed "$wl_from")" -v limit="$4" 'BEGIN { exit !(seconds >= limit) }'; then return 1; fi
        sleep 0.2
    done
}

# Seconds since boot, the clock of the start times in /proc/PID/stat
now() { cut -d' ' -f1 /proc/uptime; }
calc() { LC_ALL=C awk "$@"; }
elapsed() { calc -v a="$1" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }'; }

# The applied samples of LOG after its line MARK that carry the system part (with) or lack it (without)
sample_count() { tail -n +$(($2 + 1)) "$1" 2> /dev/null | grep -c "the sample [0-9][0-9]* is applied, $3 the system part" || true; }

# Waits for WANT samples with the system part after line MARK of LOG: 0 when they came, 1 after SECONDS, 2 when Kensa ended, 3 when WANT samples came without the system part; sample_n and sample_secs say how many and how long
wait_samples() {
    ws_from=$(now)
    while :; do
        sample_n=$(sample_count "$1" "$2" with)
        sample_secs=$(elapsed "$ws_from")
        [ "$sample_n" -lt "$3" ] || return 0
        if [ "$(sample_count "$1" "$2" without)" -ge "$3" ]; then return 3; fi
        if [ -z "$kensa_pid" ] || ! alive "$kensa_pid"; then return 2; fi
        if calc -v seconds="$sample_secs" -v limit="$4" 'BEGIN { exit !(seconds >= limit) }'; then return 1; fi
        sleep 0.2
    done
}

# Waits for WANT samples with the system part after the newest hello of the log (read_hello): 0 and sample_text when they came, 1 and the reason in sample_text when not
samples_after_hello() {
    sw=0
    wait_samples "$log" "$h_line" "$1" "$2" || sw=$?
    case $sw in
    0) sample_text="$sample_n samples with the system part came within $sample_secs s after the hello was seen" ;;
    1) sample_text="only $sample_n of $1 samples with the system part came within $2 s after the hello was seen" ;;
    2) sample_text="Kensa ended after $sample_n of $1 samples with the system part" ;;
    *) sample_text="the samples came without the system part" ;;
    esac
    return "$sw"
}

# Says why no hello came, and stops the run when the KDE runtime is the reason
await_hello() {
    status=0
    wait_hello "$log" "$3" "$2" || status=$?
    [ "$status" -ne 0 ] || return 0
    kensa_broken=1
    tail_text=$(grep -v '^$' "$log" | tail -n 3 | oneline)
    if [ "$status" -eq 2 ]; then
        if grep -q 'org\.kde\.Platform' "$log"; then runtime_stop "$log"; fi
        fail "$1" "Kensa ended before its helper answered: $tail_text"
    else
        fail "$1" "no hello from the helper within $2 s: $tail_text"
    fi
    return 1
}

detect_install() {
    installation=
    inst_flag=
    version=
    commit=
    for kind in user system; do
        if fpc info "--$kind" "$app" > "$tmp/info.out" 2> /dev/null; then
            installation=$kind
            inst_flag=--$kind
            version=$(sed -n 's/^ *Version: *//p' "$tmp/info.out" | head -n 1)
            commit=$(fpc info "--$kind" --show-commit "$app" 2> /dev/null | head -n 1)
            break
        fi
    done
    return 0
}
installed_location() { fpc info "$1" --show-location "$app" 2> /dev/null | tail -n 1; }

require_kensa() {
    [ -z "$installation" ] || return 0
    if [ "$missing_reported" = 0 ]; then
        missing_reported=1
        fail "$1" "Kensa is not installed for this user or the system: pass --bundle FILE"
    else
        skip "$1" "Kensa is not installed"
    fi
    return 1
}

# Starts Kensa for a step unless the script's own Kensa already runs; 1 when it cannot be had (already said)
ensure_running() {
    if [ -n "$kensa_pid" ] && alive "$kensa_pid" && [ "$(hello_count "$log")" -gt 0 ]; then
        read_hello "$log"
        return 0
    fi
    if [ "$kensa_broken" = 1 ]; then
        skip "$1" "Kensa did not start in an earlier step"
        return 1
    fi
    stop_kensa
    start_kensa "$1" || return 1
    await_hello "$1" 40 0 || return 1
    read_hello "$log"
    return 0
}

kill_helper() {
    if ! helper_ours; then
        fail "$1" "the helper ${helper_pid:-?} is no longer the kensa-helper that said hello (it ended, or the PID is not the host's): not killed"
        return 1
    fi
    kill -s KILL "$helper_pid" 2> /dev/null || true
    return 0
}

# Installs a bundle for the user; a failed plain install is tried again with --reinstall, which is an uninstall plus install and not an update
install_bundle() {
    reinstalled=0
    out=$tmp/install.out
    if fpc install --user --noninteractive --bundle "$1" > "$out" 2>&1 < /dev/null; then return 0; fi
    first=$(tail -n 3 "$out" | oneline)
    if fpc install --user --noninteractive --reinstall --bundle "$1" > "$tmp/reinstall.out" 2>&1 < /dev/null; then
        reinstalled=1
        info "$2" "the plain install failed ($first), so the bundle was installed again with --reinstall"
        return 0
    fi
    cat "$tmp/reinstall.out" >> "$out"
    fail "$2" "flatpak install failed: $first"
    if grep -q 'org\.kde\.Platform' "$out"; then runtime_stop "$out"; fi
    return 1
}

host_process_checks() {
    pid=$1
    comm=$(comm_of "$pid")
    if [ -z "$comm" ]; then
        fail "helper process" "no /proc/$pid on this host: the PID is not the host's"
        return 0
    fi
    if [ "$comm" = kensa-helper ]; then pass "helper comm" "$comm"; else fail "helper comm" "$comm, expected kensa-helper"; fi
    if listing=$(ls -l "/proc/$pid/fd" 2> /dev/null); then
        targets=$(printf '%s\n' "$listing" | sed -n 's/.* -> //p')
    else
        targets=
    fi
    count=$(printf '%s' "$targets" | grep -c . || true)
    if [ "$count" -eq 0 ]; then
        fail "helper descriptors" "cannot list the descriptors of $pid, or it has none (a live helper holds at least its socket)"
    else
        leaked=$(printf '%s\n' "$targets" | grep -F 'libexec/kensa-helper' | head -n 1 || true)
        if [ -z "$leaked" ]; then pass "helper descriptors" "none of its $count descriptors links to the helper file"; else fail "helper descriptors" "a descriptor links to $leaked"; fi
    fi
    parent=$(stat_field "$pid" 4)
    parent_comm=$(comm_of "$parent")
    expected=$(printf 'flatpak-session-helper' | cut -c1-15)
    if [ "$parent_comm" = "$expected" ]; then
        pass "helper parent" "$parent_comm (flatpak-session-helper, as comm cuts it)"
    else
        fail "helper parent" "'$parent_comm' (PID ${parent:-?}), expected flatpak-session-helper"
    fi
    return 0
}

step_env() {
    info "date" "$(date '+%Y-%m-%d %H:%M')"
    info "system" "$os_name $os_version, kernel $(uname -r), $(uname -m)"
    info "session" "desktop ${XDG_CURRENT_DESKTOP:-unset}, session type ${XDG_SESSION_TYPE:-unset}"
    if [ -r /sys/fs/selinux/enforce ]; then
        case $(cat /sys/fs/selinux/enforce) in
        1) selinux=enforcing ;;
        0) selinux=permissive ;;
        *) selinux=unknown ;;
        esac
    else
        selinux="not present"
    fi
    if [ "$(cat /sys/module/apparmor/parameters/enabled 2>/dev/null || true)" = Y ]; then apparmor=enabled; else apparmor="not enabled"; fi
    info "security" "SELinux $selinux, AppArmor $apparmor"
    info "flatpak" "$(flatpak --version 2>/dev/null || echo unknown)"
    if [ -n "$installation" ]; then
        info "Kensa" "version ${version:-unknown}, commit $(printf '%s' "$commit" | cut -c1-12), $installation installation"
    else
        info "Kensa" "not installed"
    fi
    if [ "$checkout" = 1 ]; then info "checkout" "yes"; else info "checkout" "no"; fi
    return 0
}

step_start() {
    require_kensa start || return 0
    stop_kensa
    shown=offscreen
    if windowed; then shown=windowed; fi
    start_kensa start "$shown" || return 0
    await_hello start 40 0 || return 0
    read_hello "$log"
    route=$(start_route "$log")
    why=$(host_failure_text "$log")
    case $route in
    file)
        if [ -z "$why" ]; then
            pass "start through the file" "the log says: starting the helper on the host through its file, and shows no failure"
        else
            fail "start through the file" "the log shows a failure: $why"
        fi
        ;;
    apppath) fail "start through the file" "the start through the helper's file failed and Kensa fell back to the app path (the SELinux or AppArmor case: look for a denial in the system log as an administrator): $why" ;;
    *) fail "start on the host" "Kensa did not start the helper on the host: $why" ;;
    esac
    problems=
    if [ "$h_mode" != host ]; then problems="$problems mode '$h_mode' (want host);"; fi
    if [ "$h_name" != kensa-helper ]; then problems="$problems name '$h_name' (want kensa-helper);"; fi
    if [ "$h_own" != closed ]; then problems="$problems own file '$h_own' (want closed);"; fi
    if [ "$h_host" != same ]; then problems="$problems host path '$h_host' (want same);"; fi
    if [ -z "$problems" ]; then
        pass "hello" "the helper $h_pid answers: version $h_version, mode host, name $h_name, own file $h_own, host path $h_host"
    else
        fail "hello" "the helper ${h_pid:-?} answers:$problems${why:+ the log says: $why}"
    fi
    if [ "$h_mode" = host ]; then host_process_checks "$h_pid"; fi
    if samples_after_hello 5 15; then
        pass "samples" "$sample_text"
        if [ "$h_mode" = host ]; then helper_cost; fi
    else
        fail "samples" "$sample_text"
        if [ "$h_mode" = host ]; then skip "helper CPU" "no samples with the system part to count"; fi
    fi
    if [ "$shown" = windowed ]; then
        ask "Does Kensa's window show its start page with no message box and with Processor and Memory values that change?"
        look "start page has no message box and shows Processor and Memory values that change" "${answer:-no answer}"
    elif [ "$visual" = 1 ]; then
        skip "start page look" "no graphical session (WAYLAND_DISPLAY or DISPLAY)"
    fi
    # Once per run, the helper of the last hello must end with Kensa
    read_hello "$log"
    if [ "$h_mode" = host ]; then
        stop_kensa check
    else
        skip "helper exit" "the helper runs in mode '$h_mode', not on the host"
        stop_kensa
    fi
    return 0
}

# The CPU the host helper uses over the next 10 samples; the window counts samples, not seconds, so it follows the helper's rate
helper_cost() {
    tck=$(getconf CLK_TCK 2> /dev/null || true)
    tck=${tck:-100}
    if ! helper_ours; then
        fail "helper CPU" "the helper $helper_pid is no longer the kensa-helper that said hello"
        return 0
    fi
    info "helper start" "$(calc -v start="$helper_start" -v tck="$tck" -v run="$run_at" 'BEGIN { printf "%.2f", start / tck - run }') s from the flatpak run to the start of the helper process"
    cpu0=$(cpu_ticks "$helper_pid")
    n0=$(sample_count "$log" "$h_line" with)
    if [ -z "$cpu0" ]; then
        fail "helper CPU" "cannot read /proc/$helper_pid/stat"
        return 0
    fi
    sw=0
    wait_samples "$log" "$h_line" $((n0 + 10)) 30 || sw=$?
    if ! helper_ours; then
        fail "helper CPU" "the helper $helper_pid is no longer the kensa-helper that said hello"
        return 0
    fi
    cpu1=$(cpu_ticks "$helper_pid")
    n1=$(sample_count "$log" "$h_line" with)
    if [ "$sw" -ne 0 ] || [ -z "$cpu1" ] || [ "$n1" -le "$n0" ]; then
        fail "helper CPU" "only $((n1 - n0)) of 10 samples came in 30 s, or Kensa ended"
        return 0
    fi
    cost=$(calc -v ticks=$((cpu1 - cpu0)) -v tck="$tck" -v n=$((n1 - n0)) 'BEGIN { ms = ticks * 1000 / tck / n; printf "%.1f %.1f", ms, ms / 10 }')
    ms=${cost% *}
    percent=${cost#* }
    detail="$ms ms per sample over $((n1 - n0)) samples, $percent % of one core at one sample a second"
    if calc -v ms="$ms" 'BEGIN { exit !(ms < 50) }'; then pass "helper CPU" "$detail"; else fail "helper CPU" "$detail, over the limit of 50 ms (5 %)"; fi
    return 0
}

# The names of the user that the helper's redaction must leave out of a capture, as "kind<TAB>value" lines; the generic words the report keeps and names under 4 characters are left out, since they match ordinary text (a login such as pat is a CPU flag in cpuinfo)
capture_secrets() {
    tab=$(printf '\t')
    while IFS= read -r pair; do
        name=${pair#*:}
        lower=$(printf '%s' "$name" | tr 'A-Z' 'a-z')
        case " $generic " in
        *" $lower "*) continue ;;
        esac
        [ "${#name}" -ge 4 ] || continue
        case ${pair%%:*} in
        user) kind="user name" ;;
        host) kind="host name" ;;
        *) kind="full name" ;;
        esac
        printf '%s%s%s\n' "$kind" "$tab" "$name"
    done < "$names"
    case ${HOME:-} in
    '' | /) ;;
    *) printf 'home folder%s%s\n' "$tab" "$HOME" ;;
    esac
    machine=$(cat /etc/machine-id 2> /dev/null || true)
    if [ -n "$machine" ]; then printf 'machine id%s%s\n' "$tab" "$machine"; fi
}

# The kinds of name that an extracted capture holds in its member names, files and link targets, by kind and never by value
capture_leaks() {
    tab=$(printf '\t')
    found=
    while IFS=$tab read -r kind value; do
        [ -n "$value" ] || continue
        if grep -qaF -e "$value" "$tmp/capture.list" || grep -rqaF -e "$value" "$tmp/capture" 2> /dev/null \
            || find "$tmp/capture" -type l -exec readlink {} + 2> /dev/null | grep -qaF -e "$value"; then
            case "$found" in
            *"$kind;"*) ;;
            *) found="$found$kind;" ;;
            esac
        fi
    done < "$tmp/capture.secrets"
    printf '%s' "$found" | sed 's/;$//; s/;/, /g'
}

# The members of the archive against the fixed list, and the extracted archive against the user's names; the report gets counts and kinds, never a member name or a value
capture_content() {
    off=$(grep -Evxc 'proc/(stat|meminfo|loadavg|uptime|diskstats|cpuinfo|swaps)|proc/sys/fs/file-nr|proc/pressure/(cpu|memory|io)|proc/self/mountinfo|proc/[0-9]+/(stat|status|cmdline|cgroup|io|exe)' "$tmp/capture.list" || true)
    if [ "$off" -ne 0 ]; then
        fail "capture list" "members not on the fixed list: $off of $members"
        skip "capture redaction" "the archive is not extracted while it holds members off the fixed list"
        return 0
    fi
    pass "capture list" "all $members members are on the fixed list"
    capture_secrets > "$tmp/capture.secrets"
    if [ ! -s "$tmp/capture.secrets" ]; then
        skip "capture redaction" "there is no name of 4 or more characters, home folder or machine id to search for"
        return 0
    fi
    mkdir "$tmp/capture"
    if ! tar -xf "$archive" -C "$tmp/capture" > /dev/null 2>&1; then
        fail "capture redaction" "tar could not extract the archive"
        return 0
    fi
    leaks=$(capture_leaks)
    if [ -z "$leaks" ]; then
        pass "capture redaction" "no $(cut -f1 "$tmp/capture.secrets" | sort -u | paste -sd, - | sed 's/,/, /g') in the member names, files and link targets"
    else
        fail "capture redaction" "found in the capture: $leaks"
    fi
    return 0
}

step_capture() {
    require_kensa capture || return 0
    file=$(installed_location "$inst_flag")/files/libexec/kensa-helper
    if [ ! -x "$file" ]; then
        fail "capture" "no executable helper at $file"
        return 0
    fi
    archive=$tmp/capture.tar
    rc=0
    # --foreground keeps timeout in the process group of the terminal, so an interrupt reaches the capture
    timeout --foreground 120 nice -n 19 "$file" capture > "$archive" 2> "$tmp/capture.err" < /dev/null 9>&- || rc=$?
    members=0
    if [ "$rc" -eq 0 ] && tar -tf "$archive" > "$tmp/capture.list" 2> /dev/null; then
        members=$(wc -l < "$tmp/capture.list" | tr -d ' ')
    else
        : > "$tmp/capture.list"
    fi
    if [ "$rc" -eq 124 ]; then
        fail "capture" "timed out after 120 s"
    elif [ "$members" -eq 0 ]; then
        why=$(oneline < "$tmp/capture.err")
        fail "capture" "exit $rc, and tar lists no members${why:+: $why}"
    else
        processes=$(grep -o '^proc/[0-9][0-9]*/' "$tmp/capture.list" | sort -u | wc -l | tr -d ' ')
        if [ "$processes" -eq 0 ]; then
            fail "capture" "exit 0, and tar lists $members members, but none of a process (the script's own shell is one)"
        else
            pass "capture" "exit 0, and tar lists $members members"
        fi
        capture_content
        info "capture" "$members members, $processes processes, $(wc -c < "$archive" | tr -d ' ') bytes"
    fi
    rm -rf "$archive" "$tmp/capture" "$tmp/capture.list" "$tmp/capture.secrets"
    rc=0
    timeout --foreground 120 flatpak run --command=/app/libexec/kensa-helper "$app" capture > "$archive" 2> "$tmp/capture.err" < /dev/null 9>&- || rc=$?
    if [ "$rc" -eq 124 ]; then
        fail "capture in the sandbox" "timed out after 120 s"
    elif [ "$rc" -eq 0 ] && tar -tf "$archive" 2> /dev/null | grep -qx 'proc/stat'; then
        pass "capture in the sandbox" "the helper in the sandbox writes an archive that holds proc/stat"
    else
        fail "capture in the sandbox" "no readable archive that holds proc/stat: $(oneline < "$tmp/capture.err")"
    fi
    rm -f "$archive"
    return 0
}

step_restart() {
    require_kensa restart || return 0
    ensure_running restart || return 0
    if [ "$h_mode" != host ]; then
        skip "restart" "the helper runs in mode '$h_mode', not on the host"
        return 0
    fi
    old=$h_pid
    before=$(hello_count "$log")
    kill_helper restart || return 0
    if await_hello restart 30 "$before"; then
        read_hello "$log"
        if [ "$h_pid" != "$old" ] && [ "$h_mode" = host ]; then
            if samples_after_hello 3 15; then
                pass "restart" "killed $old, a new helper $h_pid answers in mode host (own file $h_own, host path $h_host); $sample_text"
            else
                fail "restart" "killed $old, a new helper $h_pid answers in mode host, but $sample_text"
            fi
        else
            fail "restart" "killed $old, then the helper $h_pid answers in mode '$h_mode'"
        fi
    fi
    return 0
}

# The watchdog kills a helper that sends no sample for 4 s (4 intervals of 1 s, HostLauncher.h); a stopped helper must be killed through HostCommandSignal, the only live proof that this call works
step_hang() {
    require_kensa hang || return 0
    ensure_running hang || return 0
    if [ "$h_mode" != host ]; then
        skip "hang" "the helper runs in mode '$h_mode', not on the host"
        return 0
    fi
    if ! helper_ours; then
        fail "hang" "the helper ${helper_pid:-?} is no longer the kensa-helper that said hello (it ended, or the PID is not the host's): not stopped"
        return 0
    fi
    # The watchdog's 4 s, one interval and a margin
    hang_limit=8
    gone_limit=5
    failed_before=$failed
    old=$helper_pid
    stopped_pid=$helper_pid
    stopped_ppid=$helper_ppid
    stopped_start=$helper_start
    before=$(hello_count "$log")
    mark=$(wc -l < "$log" | tr -d ' ')
    kill -s STOP "$old" 2> /dev/null || true
    stopped_at=$(now)
    hw=0
    wait_line "$log" "$mark" 'the helper failed: Hung' "$hang_limit" || hw=$?
    hung_secs=$(elapsed "$stopped_at")
    if [ "$hw" -ne 0 ]; then
        if [ "$hw" -eq 2 ]; then why="Kensa ended before its log said 'the helper failed: Hung'"; else why="the log does not say 'the helper failed: Hung' within $hang_limit s after the helper $old was stopped"; fi
        if release_stopped; then why="$why; the helper was still stopped, so the script resumed and killed it"; fi
        fail "hang" "$why"
        stop_kensa
        return 0
    fi
    pass "hang" "the log says 'the helper failed: Hung' $hung_secs s after the helper $old was stopped with SIGSTOP"
    n=0
    while stopped_there && [ "$n" -lt "$gone_limit" ]; do
        sleep 1
        n=$((n + 1))
    done
    if stopped_there; then
        state=$(stat_field "$old" 3)
        release_stopped || true
        fail "hang kill" "the stopped helper $old is still there (state ${state:-?}) $gone_limit s after the Hung line: Kensa did not kill it through HostCommandSignal, so the script resumed and killed it"
    else
        stopped_pid=
        pass "hang kill" "the stopped helper $old is gone: Kensa killed it through HostCommandSignal"
    fi
    if await_hello "hang restart" 30 "$before"; then
        read_hello "$log"
        if [ "$h_pid" != "$old" ] && [ "$h_mode" = host ]; then
            if samples_after_hello 3 15; then
                pass "hang restart" "a new helper $h_pid answers in mode host (own file $h_own, host path $h_host); $sample_text"
            else
                fail "hang restart" "a new helper $h_pid answers in mode host, but $sample_text"
            fi
        else
            fail "hang restart" "the helper $h_pid answers in mode '$h_mode'"
        fi
    fi
    # A failed step leaves Kensa in an unknown state, so the next step starts another
    if [ "$failed" -ne "$failed_before" ]; then stop_kensa; fi
    return 0
}

step_update() {
    if [ -z "$update_bundle" ]; then
        skip "update" "pass --update-bundle FILE"
        return 0
    fi
    require_kensa update || return 0
    if [ "$installation" != user ]; then
        skip "update" "Kensa is installed for the system, and the check installs over a user installation only"
        return 0
    fi
    ensure_running update || return 0
    if [ "$h_mode" != host ]; then
        skip "update" "the helper runs in mode '$h_mode', not on the host"
        return 0
    fi
    old=$h_pid
    old_commit=$commit
    old_location=$(installed_location "$inst_flag")
    install_bundle "$update_bundle" "update" || return 0
    detect_install
    if [ "$commit" = "$old_commit" ]; then
        fail "update" "the commit did not change: the bundle is the one that was installed"
        return 0
    fi
    if [ "$reinstalled" = 1 ]; then
        info "update" "the bundle needed --reinstall, an uninstall plus install: the lines below do not show an update while Kensa runs"
    fi
    info "update" "installed commit $(printf '%s' "$old_commit" | cut -c1-12) replaced by $(printf '%s' "$commit" | cut -c1-12) while Kensa ran"
    if [ -d "$old_location" ]; then
        info "update deploy directory" "the running deploy's directory is still there: $old_location"
    else
        pass "update deploy directory" "the running deploy's directory was renamed away"
    fi
    lines=$(wc -l < "$log" | tr -d ' ')
    before=$(hello_count "$log")
    kill_helper "update restart" || return 0
    if await_hello "update restart" 30 "$before"; then
        read_hello "$log"
        if [ "$h_pid" != "$old" ] && [ "$h_mode" = host ]; then
            if samples_after_hello 3 15; then
                pass "update restart" "killed $old, a new helper $h_pid answers in mode host (own file $h_own, host path $h_host, version $h_version); $sample_text"
            else
                fail "update restart" "killed $old, a new helper $h_pid answers in mode host, but $sample_text"
            fi
        else
            fail "update restart" "killed $old, then the helper $h_pid answers in mode '$h_mode'"
        fi
    fi
    trace=$(tail -n +$((lines + 1)) "$log" | grep 'kensa\.core\.host' | grep -v 'the sample [0-9][0-9]* is applied, ' | sed 's/^kensa\.core\.host: //' | oneline)
    info "update launcher" "${trace:-the log has nothing after the kill}"
    stop_kensa
    return 0
}

step_grant() {
    require_kensa grant || return 0
    stop_kensa
    if [ -f "$override_file" ]; then
        cp -p "$override_file" "$tmp/override.saved"
        had_override=1
    else
        had_override=0
    fi
    override_dirty=1
    if ! flatpak override --user --no-talk-name=org.freedesktop.Flatpak "$app" > "$tmp/override.out" 2>&1; then
        fail "grant removed" "flatpak override failed: $(oneline < "$tmp/override.out")"
        restore_override
        return 0
    fi
    shown=offscreen
    if windowed; then shown=windowed; fi
    if start_kensa grant-removed "$shown" && await_hello "grant removed" 40 0; then
        read_hello "$log"
        error_name=$(sed -n 's/.*HostCommand failed: \([^:]*\):.*/\1/p' "$log" | head -n 1)
        if grep -q 'HostCommand failed' "$log" && grep -q 'no helper on the host (NoGrant)' "$log" && [ "$h_mode" = sandboxed ]; then
            pass "grant removed" "the log shows the missing grant (${error_name:-no error name}) and the helper $h_pid answers in mode sandboxed"
        else
            fail "grant removed" "expected the missing-grant path and mode sandboxed, got mode '$h_mode': $(host_failure_text "$log")"
        fi
        if [ "$h_mode" != sandboxed ]; then
            skip "degraded samples" "the helper runs in mode '$h_mode', not in the sandbox"
        elif samples_after_hello 3 15; then
            pass "degraded samples" "the sandboxed helper sends the system totals of the degraded mode: $sample_text"
        else
            fail "degraded samples" "$sample_text"
        fi
        if [ "$shown" = windowed ]; then
            ask "Does the message box in Kensa's window show the command '$grant_command' and no Retry button?"
            look "grant box has no Retry button and shows the command that restores host access" "${answer:-no answer}"
        elif [ "$visual" = 1 ]; then
            skip "grant box look" "no graphical session (WAYLAND_DISPLAY or DISPLAY)"
        fi
    fi
    stop_kensa
    # The grant comes back the way the box tells the user, with the command as a user would paste it into a shell
    if ! sh -c "$grant_command" > "$tmp/override.out" 2>&1 < /dev/null; then
        fail "grant restored" "the command from Kensa's message box ($grant_command) failed: $(oneline < "$tmp/override.out")"
    elif start_kensa grant-restored && await_hello "grant restored" 40 0; then
        read_hello "$log"
        route=$(start_route "$log")
        why=$(host_failure_text "$log")
        if [ "$h_mode" = host ] && [ "$route" = file ] && [ -z "$why" ]; then
            if samples_after_hello 3 15; then
                pass "grant restored" "after the command from Kensa's message box ($grant_command), the helper $h_pid is back on the host through its file; $sample_text"
            else
                fail "grant restored" "after the command from Kensa's message box ($grant_command), the helper $h_pid is back on the host through its file, but $sample_text"
            fi
        else
            fail "grant restored" "after the command from Kensa's message box ($grant_command): mode '$h_mode', start $route: $why"
        fi
    fi
    stop_kensa
    restore_override
    if [ "$had_override" = 1 ]; then
        if cmp -s "$tmp/override.saved" "$override_file"; then pass "override restored" "the file of the user override is as it was"; else fail "override restored" "$override_file differs from the saved copy"; fi
    elif [ ! -e "$override_file" ]; then
        pass "override restored" "there was no user override and there is none now"
    else
        fail "override restored" "there was no user override, but $override_file exists"
    fi
    return 0
}

# A sleep that the pkexec checks signal: its PID and start time
new_sleep() {
    sleep 600 9>&- &
    sleep_pid=$!
    sleep_pids="$sleep_pids $sleep_pid"
    sleep_start=$(stat_field "$sleep_pid" 22)
    [ -n "$sleep_start" ]
}

wait_gone() {
    n=0
    while alive "$1"; do
        [ "$n" -lt "$2" ] || return 1
        sleep 1
        n=$((n + 1))
    done
}

pkexec_term() {
    label=$1
    via=$2
    if ! new_sleep; then
        fail "$label" "cannot read the start time of the sleep"
        drop_sleeps
        return 0
    fi
    note "A polkit dialog should ask for your password. Its command line should end with: act term $sleep_pid $sleep_start"
    rc=0
    if [ "$via" = host ]; then
        out=$(pkexec --disable-internal-agent "$helper" act term "$sleep_pid" "$sleep_start" 2> "$tmp/pkexec.err" < /dev/null) || rc=$?
    else
        out=$(flatpak run --talk-name=org.freedesktop.Flatpak --command=flatpak-spawn "$app" --host pkexec --disable-internal-agent "$helper" act term "$sleep_pid" "$sleep_start" 2> "$tmp/pkexec.err" < /dev/null) || rc=$?
    fi
    if [ "$out" = ok ] && [ "$rc" -eq 0 ] && wait_gone "$sleep_pid" 5; then
        pass "$label" "pkexec printed ok and the sleep $sleep_pid has ended"
    else
        fail "$label" "exit $rc, output '$out', stderr '$(oneline < "$tmp/pkexec.err")', the sleep is $(if alive "$sleep_pid"; then echo running; else echo gone; fi)"
    fi
    drop_sleeps
    return 0
}

step_pkexec() {
    if [ "$do_pkexec" != 1 ]; then
        skip "pkexec" "pass --pkexec: each check asks for an administrator password"
        return 0
    fi
    require_kensa pkexec || return 0
    if ! command -v pkexec > /dev/null 2>&1; then
        skip "pkexec" "pkexec is not installed"
        return 0
    fi
    # Root runs this file: the system installation's is not writable by the user, so it comes first
    helper=
    for kind in system user; do
        if fpc info "--$kind" "$app" > /dev/null 2>&1; then
            helper=$(installed_location "--$kind")/files/libexec/kensa-helper
            helper_kind=$kind
            break
        fi
    done
    if [ -z "$helper" ] || [ ! -x "$helper" ]; then
        fail "pkexec" "no executable helper at ${helper:-the installation}"
        return 0
    fi
    info "pkexec helper" "the $helper_kind installation's file, $helper"
    note "The next calls run $helper, the file of the $helper_kind installation, as root through pkexec: go on only with a bundle you built or trust. Three polkit dialogs follow, one for each call: enter the administrator password, or cancel one to record a failure"
    pkexec_term "pkexec term from the host" host
    ask "Did the dialog show a command line ending with 'act term <pid> <start>'?"
    look "pkexec dialog shows the command line of the act call" "${answer:-no answer}"
    ask_text "Type the command line the dialog showed, without your name, since polkit may show your full name next to the password field (Enter to skip):"
    if [ -n "$text" ]; then info "pkexec dialog text" "$text"; fi
    start_one=$(stat_field 1 22)
    note "A second dialog follows, for a call that must be refused"
    rc=0
    out=$(pkexec --disable-internal-agent "$helper" act kill 1 "$start_one" 2> "$tmp/pkexec.err" < /dev/null) || rc=$?
    if [ "$out" = "error Protected" ]; then
        pass "pkexec kill of PID 1" "refused: error Protected (exit $rc)"
    else
        fail "pkexec kill of PID 1" "exit $rc, output '$out', stderr '$(oneline < "$tmp/pkexec.err")'"
    fi
    note "A third dialog follows, from the sandbox through flatpak-spawn"
    pkexec_term "pkexec term from the sandbox" sandbox
    ask "Was the dialog of the sandbox call the same?"
    look "pkexec dialog of the call from the sandbox is the same" "${answer:-no answer}"
    return 0
}

step_spikes() {
    if [ -z "$spikes" ]; then
        skip "spikes" "pass --spikes FILE, a kensa-helper built with the spikes feature (--spikes build in a checkout)"
        return 0
    fi
    bin=$spikes
    if [ "$spikes" = build ]; then
        if ! command -v podman > /dev/null 2>&1; then
            skip "spikes" "podman is missing, and the build runs in the build container"
            return 0
        fi
        target=$(uname -m)-unknown-linux-musl
        note "Building the helper with the spikes feature: this takes a while"
        if (cd "$root" && nice -n 19 ionice -c3 build/build-env.sh cargo build --locked --profile helper --target "$target" --features spikes -p kensa-helper) > "$tmp/spikes-build.log" 2>&1; then
            bin=$root/target/$target/helper/kensa-helper
            info "spikes build" "built $target"
        else
            fail "spikes build" "cargo build failed: $(tail -n 3 "$tmp/spikes-build.log" | oneline)"
            return 0
        fi
    fi
    note "Reading the units of the system manager for 5 s: start or stop any service meanwhile to count events"
    if out=$("$bin" spike-units 2> "$tmp/spike.err"); then
        units=$(printf '%s\n' "$out" | sed -n 's/^units=//p')
        added=$(printf '%s\n' "$out" | sed -n 's/^unit_new=//p')
        removed=$(printf '%s\n' "$out" | sed -n 's/^unit_removed=//p')
        changed=$(printf '%s\n' "$out" | sed -n 's/^properties_changed=//p')
        if [ "${units:-0}" -gt 0 ] 2> /dev/null; then
            pass "spike-units" "$units units, in 5 s: $added new, $removed removed, $changed property changes"
        else
            fail "spike-units" "no unit counted: $(printf '%s' "$out" | oneline)"
        fi
    else
        fail "spike-units" "it failed: $(oneline < "$tmp/spike.err")"
    fi
    if out=$("$bin" spike-transient-unit 2> "$tmp/spike.err"); then
        result=$(printf '%s\n' "$out" | sed -n 's/^result=//p')
        unit=$(printf '%s\n' "$out" | sed -n 's/^unit=//p')
        left=
        if command -v systemctl > /dev/null 2>&1; then
            n=0
            while :; do
                left=$(systemctl --user list-units --all --no-legend --plain 'kensa-spike-*' 2> /dev/null | oneline)
                [ -n "$left" ] && [ "$n" -lt 5 ] || break
                sleep 1
                n=$((n + 1))
            done
        fi
        if [ "$result" = "done" ] && [ -z "$left" ]; then
            pass "spike-transient-unit" "$unit ran: result=done, and no kensa-spike unit is left"
        elif [ "$result" != "done" ]; then
            fail "spike-transient-unit" "result '$result'"
        else
            fail "spike-transient-unit" "a unit is left behind: $left"
        fi
    else
        fail "spike-transient-unit" "it failed: $(oneline < "$tmp/spike.err")"
    fi
    return 0
}

step_visual() {
    if [ "$visual" != 1 ]; then
        skip "visual" "pass --visual (checkout and Wayland session)"
        return 0
    fi
    display=${WAYLAND_DISPLAY:-}
    if [ "$checkout" != 1 ]; then
        skip "visual" "the prototype pages run from a checkout"
        return 0
    fi
    if ! { [ -n "$display" ] && [ -S "${XDG_RUNTIME_DIR:-/nonexistent}/$display" ]; }; then
        skip "visual" "no Wayland session (WAYLAND_DISPLAY and XDG_RUNTIME_DIR)"
        return 0
    fi
    if ! command -v podman > /dev/null 2>&1; then
        skip "visual" "podman is missing, and build/dev-run.sh needs it"
        return 0
    fi
    note "The Processes page opens (the first run builds it). Keep the pointer over the list for a while: no row may move. Then move it away: the order catches up. Close the window when you are done."
    rc=0
    "$root/build/dev-run.sh" --prototype processes < /dev/null 9>&- || rc=$?
    if [ "$rc" -ne 0 ]; then
        fail "visual processes" "build/dev-run.sh exited with $rc"
        return 0
    fi
    ask "Did every row stay put while the pointer was over the list, and did the order catch up after it left?"
    look "processes page holds the order under the pointer" "${answer:-no answer}"
    KENSA_DEV_NO_BUILD=1
    export KENSA_DEV_NO_BUILD
    ask_text "Is the desktop theme light or dark now (light/dark)?"
    case $text in
    [Dd]*) theme=dark ;;
    *) theme=light ;;
    esac
    note "The Cores page opens, once per scale and theme. Switch Edges between Soft edges, Multisampling and None, and read the 'last rebuild' value of the status line."
    for scale in 1 2; do
        cores_run "$scale" "$theme" || return 0
        if [ "$theme" = light ]; then other=dark; else other=light; fi
        note "Switch the desktop to the $other theme, then press Enter to run scale $scale again (q and Enter to skip)"
        reply=
        read -r reply || reply=q
        case $reply in
        [Qq]*) ;;
        *)
            theme=$other
            cores_run "$scale" "$theme" || return 0
            ;;
        esac
    done
    return 0
}

# One run of the Cores page at a scale, and what the user preferred and read
cores_run() {
    rc=0
    QT_SCALE_FACTOR=$1 "$root/build/dev-run.sh" --prototype cores < /dev/null 9>&- || rc=$?
    if [ "$rc" -ne 0 ]; then
        fail "visual cores" "build/dev-run.sh exited with $rc"
        return 1
    fi
    ask_text "Scale $1, $2 theme: which Edges mode do you prefer (Soft edges, Multisampling, None)?"
    edge=$text
    ask_text "Scale $1, $2 theme: what 'last rebuild' value (in µs) did you read?"
    look "graph edges at scale $1, $2 theme" "prefers '${edge:-no answer}', last rebuild ${text:-no answer} µs"
    return 0
}

if ! command -v flatpak > /dev/null 2>&1; then
    started=1
    fail "flatpak" "flatpak is missing, and every check needs it"
    finish
fi

started=1
say "Kensa live checks"
detect_install
if [ -n "$bundle" ]; then
    if install_bundle "$bundle" "bundle"; then
        detect_install
        pass "bundle" "installed for this user: version ${version:-unknown}, commit $(printf '%s' "$commit" | cut -c1-12)"
    else
        finish
    fi
fi

for step in $all_steps; do
    if wanted "$step"; then "step_$step"; fi
done
finish
