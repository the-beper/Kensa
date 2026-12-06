#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the checks that only a real desktop session can make on the installed Kensa and writes a report (see --help)
set -eu

app=io.github.the_beper.kensa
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
  --visual              also open the prototype pages and ask what you see (checkout and Wayland session only)
  --only STEP,...       run only these steps: env, start, restart, update, grant, pkexec, spikes, visual
  --report FILE         where to write the report (default: dist/live-check-<date>-<time>.txt in a checkout, kensa-live-check-<date>-<time>.txt in the current folder elsewhere)

One line per check (PASS, FAIL, SKIP, INFO, or LOOK for what only eyes can judge, with your answer) is printed and written to the report, followed by the relevant lines of Kensa's log. $HOME is written as ~, and the machine id, the user name, the full name of the account and the host name are replaced where they stand as whole words: read the report before you share it. The exit status is 1 when a check failed and 2 for a wrong call or a refusal (root, another run in progress, a grant override left by an interrupted run, a report that cannot be written, --spikes build without a checkout). Kensa must not be running when the script starts, and a Kensa that the script starts is stopped at the end or when you interrupt it. A Flatpak override of Kensa that the grant step changes is restored from a copy.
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

all_steps="env start restart update grant pkexec spikes visual"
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
kensa_started=0
missing_reported=0
installation=
inst_flag=
answer=
text=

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
running_instance() { fpc ps --columns=application 2> /dev/null | grep -qx "$app"; }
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
            grep -E 'kensa\.|[Ww]arning|[Ee]rror|[Dd]enied|[Ff]ailed' "$file" | head -n 80 | scrubbed || true
        done
    } >> "$report"
}

stop_kensa() {
    if [ -n "$kensa_pid" ]; then
        signal_child TERM "$kensa_pid"
        n=0
        while alive "$kensa_pid" && [ "$n" -lt 8 ]; do
            sleep 1
            n=$((n + 1))
        done
        signal_child KILL "$kensa_pid"
        reap_kensa
    fi
    # The host helper ends with the app; it is killed only while it is still the process that said hello
    if [ -n "$helper_pid" ]; then
        n=0
        while helper_ours && [ "$n" -lt 3 ]; do
            sleep 1
            n=$((n + 1))
        done
        if helper_ours; then kill -s KILL "$helper_pid" 2> /dev/null || true; fi
        helper_pid=
    fi
    # A second launch hands over to a running instance, so the next start waits until the session has none
    if [ "$kensa_started" = 1 ]; then
        kensa_started=0
        n=0
        while running_instance && [ "$n" -lt 8 ]; do
            sleep 1
            n=$((n + 1))
        done
        if running_instance; then
            fpc kill "$app" > /dev/null 2>&1 || true
            sleep 1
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
    stop_kensa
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
    die "$override_file already removes the host grant, probably from an interrupted run: delete its org.freedesktop.Flatpak=none line, or run: flatpak override --user --talk-name=org.freedesktop.Flatpak $app"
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
    h_pid=$(printf '%s' "$line" | sed -n 's/.*the helper \([0-9][0-9]*\) answers: .*/\1/p')
    h_version=$(printf '%s' "$line" | sed -n 's/.*answers: version \([^,]*\), build .*/\1/p')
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

start_kensa() {
    log=$tmp/kensa-$1.log
    : > "$log"
    if running_instance; then
        fail "$1" "Kensa is already running in this session, and a second launch would hand over to it: close it and run again"
        return 1
    fi
    logs="$logs $log"
    flatpak run --env=QT_QPA_PLATFORM=offscreen '--env=QT_LOGGING_RULES=kensa.*=true' "$app" > "$log" 2>&1 < /dev/null 9>&- &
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
    start_kensa start || return 0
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
            pass "restart" "killed $old, a new helper $h_pid answers in mode host (own file $h_own, host path $h_host)"
        else
            fail "restart" "killed $old, then the helper $h_pid answers in mode '$h_mode'"
        fi
    fi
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
            pass "update restart" "killed $old, a new helper $h_pid answers in mode host (own file $h_own, host path $h_host, version $h_version)"
        else
            fail "update restart" "killed $old, then the helper $h_pid answers in mode '$h_mode'"
        fi
    fi
    trace=$(tail -n +$((lines + 1)) "$log" | grep 'kensa\.core\.host' | sed 's/^kensa\.core\.host: //' | oneline)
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
    if start_kensa grant-removed && await_hello "grant removed" 40 0; then
        read_hello "$log"
        error_name=$(sed -n 's/.*HostCommand failed: \([^:]*\):.*/\1/p' "$log" | head -n 1)
        if grep -q 'HostCommand failed' "$log" && grep -q 'no helper on the host (NoGrant)' "$log" && [ "$h_mode" = sandboxed ]; then
            pass "grant removed" "the log shows the missing grant (${error_name:-no error name}) and the helper $h_pid answers in mode sandboxed"
        else
            fail "grant removed" "expected the missing-grant path and mode sandboxed, got mode '$h_mode': $(host_failure_text "$log")"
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
    if start_kensa grant-restored && await_hello "grant restored" 40 0; then
        read_hello "$log"
        route=$(start_route "$log")
        why=$(host_failure_text "$log")
        if [ "$h_mode" = host ] && [ "$route" = file ] && [ -z "$why" ]; then
            pass "grant restored" "the helper $h_pid is back on the host through its file"
        else
            fail "grant restored" "mode '$h_mode', start $route: $why"
        fi
    fi
    stop_kensa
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
