#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace config {

struct DevSecOpsConfig {
  int window_width{800};
  int window_height{600};
  bool fullscreen{false};
  bool high_dpi{true};
  bool vsync{true};
  int msaa_samples{4};
  int probe_stale_timeout_seconds{10};
  float log_font_size{16.0f};
  float log_line_height{22.0f};
  int max_log_lines{50};
  std::size_t log_history{60};

  // UI layout
  int rect_width{200};
  int rect_height{50};
  int rect_spacing{15};
  int rect_start_x{10};
  int rect_start_y{70};
  int log_start_x{0}; // 0 = auto (rect_width + rect_start_x + 20)
  float log_start_y{50.0f};
  int log_panel_margin_bottom{15};
  int log_panel_margin_top{5};
  int header_font_size{27};
  int probe_label_font_size{20};
  int probe_status_font_size{30};
  int hw_cpu_threshold{50};
  int hw_temp_threshold{50};
  int hw_mem_threshold{50};
  bool show_header{true};
};

struct OpsdConfig {
  std::chrono::seconds interval{3};
  std::chrono::milliseconds icmp_timeout{3000};
  std::string ping_target{"1.1.1.1"};
  std::string uplink_interface{"enxe0"};
  std::string bond_interface{"bond0"};
  std::string ufw_config{"/etc/ufw/ufw.conf"};
  bool once{false};
  std::size_t journal_recent_capacity{25};
  std::size_t journal_pending_capacity{512};
};

[[nodiscard]] DevSecOpsConfig
load_devsecops_config(const std::string &path = "/etc/devsecops.conf");

[[nodiscard]] OpsdConfig
load_opsd_config(const std::string &path = "/etc/opsd.conf");

} // namespace config

// Journal capacity defaults (kept in header as compile-time constants)
namespace journal_defaults {
inline constexpr std::size_t kLogHistory = 60;
inline constexpr std::size_t kRecentCapacity = 25;
inline constexpr std::size_t kPendingCapacity = 512;
} // namespace journal_defaults
