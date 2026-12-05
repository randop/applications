# devsecops

Router security and operations monitoring service.

## Components

- `devsecops` — raylib kiosk dashboard. Renders system metrics, service status, and the journal log pane.
- `opsd` — native probe daemon. Every three seconds it publishes service status over an abstract Unix socket so the dashboard reads without partial frames. It follows the systemd journal and streams log lines in realtime, and also follows the kernel ring buffer via `/dev/kmsg` (no `dmesg -w` subprocess) to stream kernel boot messages, all over the same socket.

The opsd daemon replaces the former `svc-tail.sh` and `journald-tail.sh` shell scripts and uses Linux APIs directly:

| Probe | Native backend |
| --- | --- |
| `INTERNET(1)` | ICMP echo through an unprivileged ping socket, with a raw-socket fallback |
| `GATEWAY(2)` | rtnetlink `RTM_GETLINK` operstate and `RTM_GETADDR` IPv4 check |
| systemd services | `org.freedesktop.systemd1.Manager.ListUnits` over sd-bus |
| `NETWORK(6)` | NetworkManager unit state plus rtnetlink operstate of `bond0` |
| `FIREWALL(10)` | UFW's enabled state in `/etc/ufw/ufw.conf` |
| journal logs | sd-journal follow, multiplexed over the same abstract socket |
| dmesg | kernel ring buffer read via `/dev/kmsg` with liburing poll multiplexing, streamed over the same socket |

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

Each follow loop runs on its own bounded io_uring ring (IPC server, journal
reader, dmesg reader) so probe latency, kernel logging, and socket backpressure
never block each other. Live tails use liburing poll on each source's own file
descriptor: `sd_journal_get_fd()` for the journal and `/dev/kmsg` for the
kernel ring buffer.

For a one-shot diagnostic:

```sh
.build/opsd --once
```

`opsd` needs `CAP_NET_RAW` for the raw ICMP fallback. The provided `etc/systemd/system/opsd.service` runs it as root, matching the previous probe service.

The dashboard keeps a 30 FPS render rate while log, probe, connection, or
visible hardware metrics are changing, then reduces static-screen redraws to
15 FPS while idle. Log snapshots are refreshed only when the received log
history changes. The daemon uses preallocated SPSC handoff queues, direct
single-record pops (no temporary batch vectors), cache-friendly per-client
outbound queues, and batched IPC submission to reduce allocator and syscall
work under log bursts.