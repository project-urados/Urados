#!/bin/sh
# End-to-end tests for usysctl. Runs as an unprivileged user: the daemon uses a
# private socket and config under the test directory, never /run or /etc.
#
# Every check is a shell function or an eval'd string run in this shell, so the
# helper functions below are always visible to it.
set -u

HERE=$(cd "$(dirname "$0")/.." && pwd)
BIN=${USYSCTL_BIN:-$HERE/build/usysctl}
WORK=$HERE/.test-tmp/usysctl-$$
SOCK=$WORK/sock
CONF=$WORK/usysctl.d.xml
SVC=$WORK/svc
pass=0
fail=0

cleanup() {
	"$BIN" -c "$CONF" -s "$SOCK" shutdown >/dev/null 2>&1
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

mkdir -p "$SVC"

# Fake service: records its argv (one line per start) in a per-name file, then
# sleeps. The daemon clears the environment, so each script hard-codes its file.
make_svc() {
	cat > "$SVC/$1.sh" <<EOF
#!/bin/sh
printf '%s\n' "\$*" > "$SVC/$1.args"
exec sleep 1000
EOF
	chmod +x "$SVC/$1.sh"
}
make_svc alpha
make_svc beta

# Service that always exits immediately, to exercise crash handling.
printf '#!/bin/sh\nexit 3\n' > "$SVC/crash.sh"
chmod +x "$SVC/crash.sh"

cat > "$CONF" <<EOF
<?xml version="1.0"?>
<usysctl>
  <service name="alpha" exec="$SVC/alpha.sh" autostart="yes" respawn="yes" stop_timeout="2">
    <args>--config '/etc/alpha dir/a.conf' --name "two words"</args>
    <flag name="verbose" default="on">
      <on>--verbose --level 2</on>
      <off>--quiet</off>
    </flag>
    <flag name="metrics" default="off">
      <on>--metrics-port 9100</on>
    </flag>
  </service>
  <service name="beta" exec="$SVC/beta.sh" autostart="no">
    <args>--beta</args>
  </service>
  <service name="broken" exec="$SVC/crash.sh" autostart="no" respawn="yes"/>
</usysctl>
EOF

# Run usysctl with the private socket and config.
ctl() { "$BIN" -c "$CONF" -s "$SOCK" "$@"; }

# Expect a command to succeed / fail, with output discarded.
ok() { ctl "$@" >/dev/null 2>&1; }
bad() { ! ctl "$@" >/dev/null 2>&1; }

# Field $2 of the status row for service $1 (NAME STATE PID ENABLED FLAGS).
field() { ctl status "$1" 2>/dev/null | awk -F'\t' -v n="$2" 'NR==3 {print $n}'; }

# Poll until a condition succeeds: up to $1 tenths of a second, then the rest.
wait_for() {
	n=$1
	shift
	i=0
	while [ "$i" -lt "$n" ]; do
		"$@" && return 0
		sleep 0.1
		i=$((i + 1))
	done
	return 1
}
wait5() { wait_for 50 "$@"; }

state_is() { [ "$(field "$1" 2)" = "$2" ]; }
enabled_is() { [ "$(field "$1" 4)" = "$2" ]; }
args_is() { [ "$(cat "$SVC/$1.args" 2>/dev/null)" = "$2" ]; }
args_has() { grep -q -- "$2" "$SVC/$1.args" 2>/dev/null; }
has_pid() { p=$(field "$1" 3); [ -n "$p" ] && [ "$p" != "-" ]; }
pid_gone() { ! kill -0 "$1" 2>/dev/null; }
socket_gone() { [ ! -e "$SOCK" ]; }
no_metrics_running() { state_is alpha running && ! args_has alpha 9100; }

check() {
	desc=$1
	shift
	if "$@"; then
		pass=$((pass + 1))
		echo "ok   - $desc"
	else
		fail=$((fail + 1))
		echo "FAIL - $desc"
	fi
}

# ---- startup and config -----------------------------------------------------

check "first command starts the daemon on demand" ok ping
check "ping answers OK" eval "\"$BIN\" -c \"$CONF\" -s \"$SOCK\" ping | grep -qx OK"
check "autostart service reaches running" wait5 state_is alpha running
check "quoted args survive word splitting, default-on flag is appended" \
	wait5 args_is alpha "--config /etc/alpha dir/a.conf --name two words --verbose --level 2"
check "status shows the flag states" eval "ctl status alpha | grep -q 'verbose=on,metrics=off'"

# ---- flags -------------------------------------------------------------------

check "flag off on a running service restarts it" eval "ctl flag alpha verbose off | grep -q restarting"
check "restarted argv uses the off arguments" \
	wait5 args_is alpha "--config /etc/alpha dir/a.conf --name two words --quiet"
check "flag on again restores the on arguments" ok flag alpha verbose on
check "argv returns to the on arguments" \
	wait5 args_is alpha "--config /etc/alpha dir/a.conf --name two words --verbose --level 2"
check "a flag that is off by default adds its arguments when turned on" ok flag alpha metrics on
check "metrics arguments are passed" wait5 args_has alpha "--metrics-port 9100"
check "unknown flag is rejected" bad flag alpha nosuch on
check "flag state must be on or off" bad flag alpha verbose maybe
check "setting a flag to its current state is a no-op" eval "ctl flag alpha metrics on | grep -q 'already on'"
check "flag off on a stopped service applies on next start" eval \
	"ok stop alpha && ctl flag alpha metrics off | grep -q 'next start'"
check "stopped service reaches stopped" wait5 state_is alpha stopped
check "start after the flag change uses the new arguments" ok start alpha
check "started argv has no metrics arguments" wait5 no_metrics_running

# ---- start / stop / restart / enable / disable ------------------------------

check "start on a running service is harmless" eval "ctl start alpha | grep -q 'already running'"
check "stop stops the service" ok stop alpha
check "stop reaches stopped" wait5 state_is alpha stopped
check "start brings it back" ok start alpha
check "start reaches running" wait5 state_is alpha running
check "restart keeps the service running" ok restart alpha
check "restart reaches running again" wait5 state_is alpha running

check "disable stops the service" ok disable alpha
check "disabled service reaches stopped" wait5 state_is alpha stopped
check "disabled service shows enabled=no" enabled_is alpha no
check "enable starts it and marks it enabled" ok enable alpha
check "enabled service reaches running" wait5 state_is alpha running
check "enabled service shows enabled=yes" enabled_is alpha yes

# ---- crash handling ----------------------------------------------------------

# "broken" always exits non-zero, so it exercises the respawn limit.
check "enable of a crashing service is accepted" ok enable broken
# Each crash waits USYSCTL_RESPAWN_DELAY (2 s) and the limit is 10 crashes, so give
# it about 30 s. The service must end up disabled with its respawn cancelled.
check "respawn gives up after repeated crashes and clears enabled" wait_for 300 enabled_is broken no
check "given-up service is stopped" state_is broken stopped

# ---- status and errors -------------------------------------------------------

check "status lists all services" eval \
	"ctl status | grep -q '^alpha' && ctl status | grep -q '^beta' && ctl status | grep -q '^broken'"
check "status for one service includes its command" eval "ctl status alpha | grep -q '^command'"
check "unknown service in status is an error" bad status nosuch
check "unknown service in start is an error" bad start nosuch
check "unknown command is an error" bad frobnicate
check "missing arguments are an error" bad start

# ---- reload ------------------------------------------------------------------

cp "$CONF" "$CONF.good"
printf '<usysctl><service name="x" exec="relative"/></usysctl>' > "$CONF"
check "reload rejects an invalid config" bad reload
check "running services survive a rejected reload" state_is alpha running
cp "$CONF.good" "$CONF"
check "reload accepts the restored config" ok reload

# ---- shutdown ----------------------------------------------------------------

PID=$(field alpha 3)
check "alpha has a real PID before shutdown" has_pid alpha
check "shutdown succeeds" ok shutdown
check "shutdown removes the socket" wait5 socket_gone
check "shutdown kills the service process" pid_gone "$PID"

echo
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
