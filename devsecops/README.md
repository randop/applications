# devsecops

Router security and operations monitoring service.

## Components

- `devsecops` — raylib kiosk dashboard. Renders system metrics, service status, and the journal log pane.
- `opsd` — native probe daemon. Every three seconds it publishes service status over an abstract Unix socket so the dashboard reads without partial frames. It follows the systemd journal and streams log lines, and also follows `dmesg -w` to stream kernel boot messages, all over the same socket.

The opsd daemon replaces the former `svc-tail.sh` and `journald-tail.sh` shell scripts and uses Linux APIs directly:

| Probe | Native backend |
| --- | --- |
| `INTERNET(1)` | ICMP echo through an unprivileged ping socket, with a raw-socket fallback |
| `GATEWAY(2)` | rtnetlink `RTM_GETLINK` operstate and `RTM_GETADDR` IPv4 check |
| systemd services | `org.freedesktop.systemd1.Manager.ListUnits` over sd-bus |
| `NETWORK(6)` | NetworkManager unit state plus rtnetlink operstate of `bond0` |
| `FIREWALL(10)` | UFW's enabled state in `/etc/ufw/ufw.conf` |
| journal logs | sd-journal follow, multiplexed over the same abstract socket |
| dmesg | `dmesg -w` child process with output piped and multiplexed over the same socket |

## Build

```sh
./scripts/compile.sh
```

Binaries are written to `.build/devsecops` and `.build/opsd`.

## Run

```sh
# Probe daemon (the systemd unit uses this command)
sudo .build/opsd --interval 3

# Dashboard
.build/devsecops
```

For a one-shot diagnostic:

```sh
.build/opsd --once
```

`opsd` needs `CAP_NET_RAW` for the raw ICMP fallback. The provided `etc/systemd/system/opsd.service` runs it as root, matching the previous probe service.