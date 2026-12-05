# Configuration

DevSecOps reads configuration from INI files using the Boost Property Tree API.
Missing config files fall back to compile-time defaults; CLI options override config
file values where applicable.

## Files

| Path | Purpose |
|------|---------|
| `/etc/devsecops.conf` | Dashboard GUI configuration |
| `/etc/opsd.conf` | Opsd daemon configuration |

Both files use standard INI syntax:

```ini
[section]
key = value
```

Comments may start with `#` or `;`.

## /etc/devsecops.conf

### `[devsecops]` section

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `window_width` | int | 800 | Initial window width in pixels |
| `window_height` | int | 600 | Initial window height in pixels |
| `fullscreen` | bool | false | Launch in fullscreen mode |
| `high_dpi` | bool | true | Enable high DPI scaling |
| `vsync` | bool | true | Enable vertical sync |
| `msaa_samples` | int | 4 | MSAA sample count (2, 4, 8, 16) |
| `probe_stale_timeout_seconds` | int | 10 | Seconds before a probe is marked ERR |
| `log_font_size` | float | 16.0 | Log text font size multiplier |
| `log_line_height` | float | 22.0 | Log text line height multiplier |
| `max_log_lines` | int | 50 | Maximum log lines shown at once |
| `log_history` | size_t | 60 | Number of journal lines retained per probe cycle |
| `rect_width` | int | 200 | Probe status rectangle width |
| `rect_height` | int | 50 | Probe status rectangle height |
| `rect_spacing` | int | 15 | Spacing between probe rectangles |
| `rect_start_x` | int | 10 | Starting X position for probe rectangles |
| `rect_start_y` | int | 70 | Starting Y position for probe rectangles |
| `log_start_x` | int | 0 | Log panel X offset; 0 = auto (rect_width + rect_start_x + 20) |
| `log_start_y` | float | 50.0 | Log panel Y offset |
| `log_panel_margin_bottom` | int | 15 | Bottom margin for log panel |
| `log_panel_margin_top` | int | 5 | Top margin for log panel |
| `header_font_size` | int | 27 | Font size for hardware monitor header text |
| `probe_label_font_size` | int | 20 | Font size for probe labels |
| `probe_status_font_size` | int | 30 | Font size for probe status values |
| `hw_cpu_threshold` | int | 50 | CPU percent threshold for warning color |
| `hw_temp_threshold` | int | 50 | Temperature °C threshold for warning color |
| `hw_mem_threshold` | int | 50 | Memory percent threshold for warning color |

### Example `/etc/devsecops.conf`

```ini
[devsecops]
window_width = 1280
window_height = 720
fullscreen = false
high_dpi = true
vsync = true
msaa_samples = 4

probe_stale_timeout_seconds = 10

log_font_size = 16.0
log_line_height = 22.0
max_log_lines = 50
log_history = 60

rect_width = 200
rect_height = 50
rect_spacing = 15
rect_start_x = 10
rect_start_y = 70

log_start_x = 0
log_start_y = 50.0
log_panel_margin_bottom = 15
log_panel_margin_top = 5

header_font_size = 27
probe_label_font_size = 20
probe_status_font_size = 30

hw_cpu_threshold = 50
hw_temp_threshold = 50
hw_mem_threshold = 50
```

## /etc/opsd.conf

### `[opsd]` section

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `interval_seconds` | int | 3 | Probe interval in seconds |
| `icmp_timeout_ms` | int | 3000 | ICMP echo timeout in milliseconds |
| `ping_target` | string | 1.1.1.1 | IPv4 host probed with ICMP |
| `uplink_interface` | string | enxe0 | Uplink/WAN interface name |
| `bond_interface` | string | bond0 | Bond interface name |
| `ufw_config` | string | /etc/ufw/ufw.conf | UFW configuration file path |
| `once` | bool | false | Probe once, print result, exit |
| `journal_recent_capacity` | size_t | 50 | Lines retained for newly connected dashboards |
| `journal_pending_capacity` | size_t | 512 | Max buffered lines not yet broadcast |

### Example `/etc/opsd.conf`

```ini
[opsd]
interval_seconds = 3
icmp_timeout_ms = 3000
ping_target = 1.1.1.1
uplink_interface = enxe0
bond_interface = bond0
ufw_config = /etc/ufw/ufw.conf
once = false

journal_recent_capacity = 50
journal_pending_capacity = 512
```

## Defaults

All config values have compile-time defaults defined in `include/config.hpp`.
If a config file is missing or a key is absent, the default is used and a
warning is logged. The systemd service at `etc/systemd/system/opsd.service`
passes `--interval 3` on the command line; config file values for equivalent
CLI options are overridden by explicit CLI arguments.

## Build

Build with:

```sh
./scripts/compile.sh
```

This uses meson to configure and ninja to compile both `devsecops` and `opsd`
executables, linking Boost property_tree for INI parsing.