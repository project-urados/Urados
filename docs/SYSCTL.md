# usysctl service manager

`usysctl` is a small service supervisor and control client. One executable can act as the background daemon and as the command-line client. The daemon reads an XML service definition, starts and stops configured programs, optionally respawns services after unexpected exits, and accepts control requests over a local UNIX stream socket.

It is independent of `urpkg` and Uinit: it does not install packages, provide application sandboxing, or replace PID 1. Use Uinit to mount filesystems and bring up the base system; use `usysctl` when several long-running services need a single local control interface.

## Build and install

Build from the repository root:

```sh
make usysctl
```

This invokes the component Makefile and writes the binary to
`usysctl/build/usysctl`. To build directly inside the component directory
instead:

```sh
make -C usysctl
```

The component requires:

- a C11 compiler and GNU Make;
- `pkg-config`; and
- the `libxml2` development package.

Run the complete repository test target, including the `usysctl` suite, with:

```sh
make test
```

To run only the `usysctl` end-to-end test suite as an unprivileged user:

```sh
make -C usysctl test
```

The test creates a private configuration, socket, and fake services below `usysctl/.test-tmp/`; it does not use `/etc` or `/run`. Override the binary used by the test with `USYSCTL_BIN=/path/to/usysctl make test`.

Install all user-space binaries through the root Makefile into a target
filesystem or normal host prefix with:

```sh
sudo make install
# or, for an image staged under ./stage:
make install DESTDIR="$PWD/stage" PREFIX=/usr
```

The root Makefile's default prefix is `/urados/local`, so the first command
installs `usysctl` alongside `urpkg` and `urdev` under that prefix. To use the
component Makefile directly, run `make -C usysctl install`; its default prefix
is `/usr/local`. The daemon itself does not install a service-unit file;
integrate its startup into the target's Uinit configuration or another boot
mechanism.

## Runtime defaults

Unless overridden on the command line, `usysctl` uses:

| Item | Default |
| --- | --- |
| Configuration | `/data/system/etc/usysctl.d.xml` |
| Control socket | `/run/usysctl/usysctl.sock` |
| Stop timeout | 10 seconds per service |
| Crash respawn delay | 2 seconds |
| Quick-crash limit | 10 crashes before respawning is disabled |
| Stable-running window | 30 seconds, after which the quick-crash count resets |

The socket's parent directory must exist and be writable by the account that starts the daemon. On a device, create `/run/usysctl` during boot with ownership and mode appropriate for the administrators and clients that should access it. The daemon creates the socket itself and removes it during normal shutdown.

## First configuration

Copy the tracked example and adapt it to the target:

```sh
sudo install -D -m 0644 usysctl/examples/usysctl.d.xml /data/system/etc/usysctl.d.xml
sudoedit /etc/usysctl.d.xml
```

A minimal service definition looks like this:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<usysctl>
  <service name="worker"
           exec="/usr/local/libexec/worker"
           user="worker"
           group="worker"
           log="/var/log/worker.log"
           autostart="yes"
           respawn="yes"
           stop_timeout="15">
    <args>--config /etc/worker.conf</args>
    <flag name="metrics" default="off">
      <on>--metrics-port 9100</on>
    </flag>
  </service>
</usysctl>
```

`exec` must be an absolute path. A service `name` is the identifier used in commands and may contain letters, digits, `_`, `-`, and `.`, but may not start with `-` or `.` and may not exceed 64 bytes. Service names must be unique.

The daemon starts a child in its own process group. Standard input is connected to `/dev/null`. Standard output and standard error are appended to the absolute `log` path, or discarded to `/dev/null` when `log` is omitted. The configured environment is replaced with a small clean environment containing a standard `PATH`; `HOME`, `USER`, and `LOGNAME` are also set when `user` names an account.

If `user` or `group` changes the daemon's effective identity, the daemon must run as root. When started as root, it resolves the configured account and group, initializes supplementary groups for the configured user, then changes UID/GID before executing the service. If no identity is configured, the child keeps the daemon's identity.

## XML schema

The document root must be `<usysctl>`. Each child `<service>` accepts these attributes:

| Attribute | Required | Values and behavior |
| --- | --- | --- |
| `name` | yes | Unique command name, up to 64 bytes; letters, digits, `_`, `-`, and `.` only. |
| `exec` | yes | Absolute executable path. |
| `user` | no | Account used for the child. Requires root when different from the daemon's account. |
| `group` | no | Primary group used for the child. Requires root when different from the daemon's group. |
| `log` | no | Absolute file path. Both stdout and stderr are appended here; otherwise they go to `/dev/null`. |
| `autostart` | no | `yes` or `no`; default `no`. Starts the service when the daemon loads the configuration. |
| `respawn` | no | `yes` or `no`; default `no`. Allows unexpected exits to be restarted while the service is enabled. |
| `stop_timeout` | no | Integer from 1 through 600 seconds; default 10. |

A service may contain one `<args>` element and zero or more `<flag>` elements. Text is split into arguments using shell-like word splitting: whitespace separates words, single and double quotes group text, and backslash escapes a character. There is no variable expansion, command substitution, or shell execution.

```xml
<args>--config '/etc/my service.conf' --name "two words"</args>
```

A flag changes the argument list without requiring a second service definition:

```xml
<flag name="verbose" default="on">
  <on>--verbose --level 2</on>
  <off>--quiet</off>
</flag>
```

Flag names follow the same validation rules as service names. Each flag can have at most one `<on>` and one `<off>` element. The selected flag arguments are appended after `<args>`, in document order. If a state has no element, it contributes no arguments. Changing a flag on a running service restarts it so the new arguments take effect.

Configuration is parsed as non-networked XML. A failed initial parse prevents the daemon from starting. A failed reload leaves the currently active configuration and services running.

## Starting the daemon

A normal client command starts the daemon on demand when the socket is not already available:

```sh
usysctl ping
usysctl status
```

To start it explicitly, use the daemon command:

```sh
sudo usysctl daemon
```

Use foreground mode while integrating or diagnosing boot:

```sh
sudo usysctl daemon -f
```

Global options must appear before the command. They may also be supplied after `daemon`:

```sh
usysctl -c /etc/usysctl.d.xml -s /run/usysctl/usysctl.sock status
sudo usysctl daemon -f -c /etc/usysctl.d.xml -s /run/usysctl/usysctl.sock
```

The daemon logs lifecycle messages through syslog using the `usysctl` identity. With `-f`, syslog messages are also sent to standard error.

## Command reference

```text
usysctl [-c CONFIG] [-s SOCKET] status [SERVICE]
usysctl [-c CONFIG] [-s SOCKET] start SERVICE
usysctl [-c CONFIG] [-s SOCKET] stop SERVICE
usysctl [-c CONFIG] [-s SOCKET] restart SERVICE
usysctl [-c CONFIG] [-s SOCKET] enable SERVICE
usysctl [-c CONFIG] [-s SOCKET] disable SERVICE
usysctl [-c CONFIG] [-s SOCKET] flag SERVICE FLAG on|off
usysctl [-c CONFIG] [-s SOCKET] reload
usysctl [-c CONFIG] [-s SOCKET] ping
usysctl [-c CONFIG] [-s SOCKET] shutdown
usysctl version
usysctl [-c CONFIG] [-s SOCKET] daemon [-f]
```

- `status` prints all services, or one service, including state, PID, enabled state, and flag states. A one-service status response also includes the configured command.
- `start` starts a stopped service. Starting an already-running service is harmless.
- `stop` sends `SIGTERM` to the service process group, waits for the configured timeout, and then sends `SIGKILL` to anything remaining. `stop` also disables respawn for that service until it is explicitly enabled again.
- `restart` stops and starts the service.
- `enable` marks the service wanted, starts it now, and permits respawn after unexpected exits.
- `disable` clears the wanted state and stops the service now. A disabled service is not started at the next daemon boot.
- `flag` changes a flag to `on` or `off`. A running service is restarted; a stopped service uses the new state on its next start. Setting the existing state is a no-op.
- `reload` reparses the XML configuration. The new configuration is committed only if it is valid; services from the previous configuration continue running if parsing fails.
- `ping` checks that the daemon accepts requests.
- `shutdown` stops all managed services, removes the socket, and exits the daemon.
- `version` prints the compiled `usysctl` version without contacting a daemon.

Client exit status is zero only when the daemon's first reply line is exactly `OK`. Errors are returned as `ERR <message>` and produce a nonzero exit status.

## Enablement, respawn, and failure behavior

`autostart="yes"` controls what happens when the daemon loads a configuration. `enable` and `disable` control the runtime `wanted` state. A service must be enabled to be restarted after an unexpected exit. `start` starts a service immediately but does not replace the explicit enable/disable workflow for boot persistence.

A service marked `respawn="yes"` is restarted after an unexpected exit while it is wanted. Rapid repeated crashes are throttled: after ten quick crashes, the daemon gives up, clears the enabled state, and leaves the service stopped. A service that remains up for 30 seconds is considered stable and its quick-crash count is reset.

Stopping, disabling, restarting, flag changes, and daemon shutdown use the service's stop timeout. Services are placed in their own process groups so descendants receive the stop signal. The daemon waits for managed children and reaps them; it does not execute service commands through a shell.

## Access control and protocol

The daemon listens on an `AF_UNIX` stream socket. Each connection carries one newline-terminated request, and the daemon replies with `OK` or `ERR`, optional tab-separated data lines, then closes the connection.

Read-only requests are available to any local user who can connect to the socket. Requests that change services or configuration are accepted only from root or from the daemon's own effective user, based on `SO_PEERCRED`. Protect the socket's parent directory and socket mode as part of the target integration; filesystem access to the socket is the first access-control layer.

The supported request forms are:

```text
ping
status [SERVICE]
start|stop|restart|enable|disable SERVICE
flag SERVICE FLAG on|off
reload
shutdown
```

The bundled client is preferred because it validates argument shape and formats replies. The protocol is intentionally small for local integrations; it is not a network API.

## Uinit integration checklist

For a device using Uinit:

1. Build and install `usysctl` into the target image.
2. Add the configuration at `/etc/usysctl.d.xml`, or pass `-c` with the chosen path.
3. Create `/run/usysctl` during boot before starting the daemon, with ownership and mode that match the intended clients.
4. Ensure every configured executable, account, group, log directory, and configuration file exists in the target image.
5. Start `usysctl daemon` from a Uinit unit after the required filesystems are mounted.
6. Use `usysctl -s ... ping` and `status` to verify readiness, then test stop, restart, reload, and shutdown behavior.
7. Use `daemon -f` and `-v`-style Uinit logging while diagnosing integration; `usysctl` itself has no verbose command-line mode.

## Development workflow

The implementation is split into four concerns:

- `usysctl/src/config.c` parses XML and tokenizes argument text.
- `usysctl/src/client.c` starts the daemon on demand, sends one request, and prints the reply.
- `usysctl/src/daemon.c` owns the UNIX socket, service processes, state transitions, respawn timers, and access checks.
- `usysctl/src/main.c` parses global options and dispatches daemon or client mode.

After changing the implementation, run:

```sh
make clean
make
make test
```

The test suite covers on-demand daemon startup, autostart, quoted arguments, flags, lifecycle commands, crash backoff and give-up behavior, status errors, rejected and accepted reloads, socket cleanup, and child termination. Keep tests using private `-c` and `-s` paths so development never changes the host's system services.
