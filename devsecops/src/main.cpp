#include "config.h"

#include "config.hpp"

#include "raylib.h"
#define RAYGUI_IMPLEMENTATION
#include "raygui.h"

#include "background_monitor.hpp"
#include "hack_font.h"
#include "opsd_client.hpp"
#include "opsd_service.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>

using namespace std;

namespace {

[[maybe_unused]] std::string status_summary(const opsd::ProbeStatus &status) {
  std::string summary;
  for (std::size_t index = 0; index < opsd::kProbeCount; ++index) {
    if (!summary.empty()) {
      summary.push_back(' ');
    }
    summary += opsd::kProbeLabels[index];
    summary += '=';
    summary += opsd::to_string(status[index]);
  }
  return summary;
}

} // namespace

/**
 * main entry point
 **/

int main() {
  spdlog::set_level(SPDLOG_DEFAULT_LEVEL);
  spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [gui] %v");
  SPDLOG_INFO("devsecops {} starting", PROJECT_VERSION);
  // Load configuration from config file
  config::DevSecOpsConfig sec_config =
      config::load_devsecops_config("/etc/devsecops.conf");

  using namespace std::chrono_literals;

  // Apply config values
  int window_width = sec_config.window_width;
  int window_height = sec_config.window_height;
  bool fullscreen = sec_config.fullscreen;
  bool high_dpi = sec_config.high_dpi;
  auto probe_stale_timeout =
      std::chrono::seconds{sec_config.probe_stale_timeout_seconds};

  // Configure MSAA and VSync
  uint32_t config_flags =
      FLAG_WINDOW_UNDECORATED | (high_dpi ? FLAG_WINDOW_HIGHDPI : 0);
  if (sec_config.vsync) {
    config_flags |= FLAG_VSYNC_HINT;
  }
  if (sec_config.msaa_samples >= 4) {
    config_flags |= FLAG_MSAA_4X_HINT;
  }

  SetConfigFlags(config_flags);

  InitWindow(window_width, window_height, PROJECT_DESCRIPTION);
  if (fullscreen) {
    ToggleFullscreen();
  }
  SetTargetFPS(30);

  constexpr int kFontBaseSize = 96;
  constexpr int kFontGlyphCount = 224;
  int codepoints[kFontGlyphCount];
  for (int i = 0; i < kFontGlyphCount; i++) {
    codepoints[i] = 32 + i;
  }

  // Protect this against monitor detection failures:
  const int monitorCount = GetMonitorCount();
  int current_monitor = 0;
  if (monitorCount > 0) {
    current_monitor = std::clamp(GetCurrentMonitor(), 0, monitorCount - 1);
  }

  int screenWidth =
      monitorCount > 0 ? GetMonitorWidth(current_monitor) : GetScreenWidth();
  int screenHeight =
      monitorCount > 0 ? GetMonitorHeight(current_monitor) : GetScreenHeight();

  if (screenWidth <= 0 || screenHeight <= 0) {
    SPDLOG_ERROR("Invalid monitor dimensions: {}x{}", screenWidth,
                 screenHeight);
    CloseWindow();
    return 1;
  }

  Vector2 dpiScale = GetWindowScaleDPI();
  float uiScale = dpiScale.x;

  Font font = LoadFontFromMemory(".ttf", HACK_REGULAR_TTF,
                                 static_cast<int>(HACK_REGULAR_TTF_SIZE),
                                 kFontBaseSize, codepoints, kFontGlyphCount);

  if (!IsFontValid(font) || font.texture.id == 0) {
    SPDLOG_ERROR("Custom font initialization failed");
    CloseWindow();
    return 1;
  }

  SetTextureFilter(font.texture, TEXTURE_FILTER_BILINEAR);
  GenTextureMipmaps(&font.texture);
  SetTextureFilter(font.texture, TEXTURE_FILTER_TRILINEAR);

  string header = format("{} v{} {}x{} |", PROJECT_DESCRIPTION, PROJECT_VERSION,
                         screenWidth, screenHeight);

  SetWindowPosition(0, 0);
  SetWindowSize(screenWidth, screenHeight);

  SPDLOG_DEBUG("display {}x{} dpi_scale={:.2f}", screenWidth, screenHeight,
               uiScale);

  opsd::Client svcClient(sec_config.log_history);
  SPDLOG_DEBUG("probe client created (connected={})", svcClient.connected());

  int rect_width = sec_config.rect_width;
  int rect_height = sec_config.rect_height;
  int rect_spacing = sec_config.rect_spacing;
  int rect_start_x = sec_config.rect_start_x;
  int rect_start_y = sec_config.rect_start_y;
  int log_start_x = sec_config.log_start_x;
  if (log_start_x <= 0) {
    log_start_x = rect_width + rect_start_x + 20;
  }
  float log_start_y = sec_config.log_start_y;

  // Shift content up when header is hidden to reclaim the space
  float header_height =
      sec_config.show_header ? 0.0f : (sec_config.header_font_size + 10.0f);
  int adjusted_rect_start_y = rect_start_y - static_cast<int>(header_height);

  sysmon::BackgroundMonitor bg{3000ms};

  // Cache: only reformat hw_mon_value when cpu/mem/temp actually change.
  string hw_mon_value{};
  double last_cpu = -1.0;
  double last_mem = -1.0;
  double last_temp = -273.15;

  Color hwColor = BLUE;

  bool last_connected = false;
  std::uint64_t last_sequence = 0;
  std::uint64_t last_timestamp_ns = 0;
  auto last_frame_at = std::chrono::steady_clock::now();
  bool probe_stalled = false;
  opsd::Client::LogSnapshot log_snapshot;

  // Static log pane: always render only the most recent lines. Older entries
  // fall off the top, so no scrolling or viewport clipping is needed.
  const float log_font_size = sec_config.log_font_size * uiScale;
  const float log_line_height = sec_config.log_line_height * uiScale;
  // Size the pane to the screen. The header occupies the first rows of the
  // content area; hiding it reclaims those rows for log output.
  const float log_top_margin =
      static_cast<float>(sec_config.log_panel_margin_top);
  const float log_text_start_y =
      sec_config.show_header ? log_start_y : log_top_margin;
  const float log_text_bottom =
      static_cast<float>(screenHeight - sec_config.log_panel_margin_bottom);
  const int rows_that_fit =
      std::max(1, static_cast<int>((log_text_bottom - log_top_margin) /
                                   log_line_height));
  const int header_rows =
      sec_config.show_header
          ? std::max(
                1, static_cast<int>(std::ceil(
                       (log_text_start_y - log_top_margin) / log_line_height)))
          : 0;
  const std::size_t max_log_lines =
      static_cast<std::size_t>(std::max(1, rows_that_fit - header_rows));

  while (!WindowShouldClose()) {
    svcClient.update();
    const auto svcStatus = svcClient.latest();
    svcClient.log_snapshot(log_snapshot, max_log_lines);
    const auto now = std::chrono::steady_clock::now();

    const bool now_connected = svcClient.connected();
    if (now_connected != last_connected) {
      SPDLOG_INFO("opsd connection {}", now_connected ? "established" : "lost");
      last_connected = now_connected;
    }
    if (svcStatus.sequence != last_sequence ||
        svcStatus.timestamp_ns != last_timestamp_ns) {
      SPDLOG_DEBUG("status frame seq={} ts={} {}", svcStatus.sequence,
                   svcStatus.timestamp_ns, status_summary(svcStatus));
      last_sequence = svcStatus.sequence;
      last_timestamp_ns = svcStatus.timestamp_ns;
      last_frame_at = now;
    }

    const bool now_stalled = now - last_frame_at >= probe_stale_timeout;
    if (now_stalled != probe_stalled) {
      if (now_stalled) {
        const auto stalled_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                                  last_frame_at)
                .count();
        SPDLOG_WARN("no probe status for {} ms; showing ERR", stalled_ms);
      } else {
        SPDLOG_INFO("probe status resumed");
      }
      probe_stalled = now_stalled;
    }

    auto hw_mon = bg.get();
    const bool hw_changed =
        (hw_mon.cpu_percent != last_cpu) || (hw_mon.mem_percent != last_mem) ||
        (!hw_mon.temp_celsius && last_temp != -273.15) ||
        (hw_mon.temp_celsius && *hw_mon.temp_celsius != last_temp);
    if (hw_changed) {
      last_cpu = hw_mon.cpu_percent;
      last_mem = hw_mon.mem_percent;
      last_temp = hw_mon.temp_celsius.value_or(-273.15);
      hw_mon_value = format(
          "{} cpu={:.1f}% ({}) mem={:.1f}%\n", header, hw_mon.cpu_percent,
          hw_mon.temp_celsius ? format("{:.1f}°C", *hw_mon.temp_celsius)
                              : "n/a",
          hw_mon.mem_percent);
    }

    const bool high_cpu = hw_mon.cpu_percent >= sec_config.hw_cpu_threshold;
    const bool high_temp = hw_mon.temp_celsius &&
                           *hw_mon.temp_celsius >= sec_config.hw_temp_threshold;
    const bool high_mem = hw_mon.mem_percent >= sec_config.hw_mem_threshold;

    if (high_cpu || high_temp || high_mem) {
      hwColor = RED;
    } else {
      hwColor = BLUE;
    }

    BeginDrawing();
    ClearBackground(RAYWHITE);

    if (sec_config.show_header) {
      DrawTextEx(font, hw_mon_value.c_str(), {5.0f, 10.0f},
                 sec_config.header_font_size, 1, hwColor);
    }

    for (size_t i = 0; i < opsd::kProbeCount; ++i) {
      Rectangle rect = {(float)rect_start_x,
                        (float)adjusted_rect_start_y +
                            i * (rect_height + rect_spacing),
                        (float)rect_width, (float)rect_height};

      Color statusBg = GREEN;
      Color statusText = WHITE;
      if (probe_stalled) {
        statusBg = RED;
      } else if (svcStatus[i] == opsd::Status::Bad) {
        statusBg = YELLOW;
        statusText = RED;
      }
      DrawRectangleRec(rect, statusBg);
      DrawRectangleLinesEx(rect, 2, BLACK);
      DrawTextEx(font, opsd::kProbeLabels[i],
                 {(float)rect.x + 4, (float)rect.y + 15},
                 sec_config.probe_label_font_size, 1, BLACK);
      DrawTextEx(font,
                 probe_stalled ? "ERR" : opsd::to_string(svcStatus[i]).data(),
                 {(float)rect.x + (float)rect_width - 55, (float)rect.y + 10},
                 sec_config.probe_status_font_size, 1, statusText);
    }

    DrawLine(log_start_x - 10, 45, log_start_x - 10,
             screenHeight - sec_config.log_panel_margin_bottom, LIGHTGRAY);

    if (log_snapshot.count == 0) {
      DrawTextEx(font, "(waiting for journal entries)",
                 {(float)log_start_x, log_text_start_y}, log_font_size, 1,
                 GRAY);
    } else {
      // Render the newest lines only; older entries fall off the top.
      const std::size_t visible = std::min(log_snapshot.count, max_log_lines);
      const std::size_t first = log_snapshot.count - visible;
      for (std::size_t line = 0; line < visible; ++line) {
        DrawTextEx(
            font, log_snapshot.lines[first + line].text.data(),
            {(float)log_start_x, log_text_start_y + line * log_line_height},
            log_font_size, 1, BLACK);
      }
    }

    if (sec_config.show_header) {
      DrawFPS(screenWidth - 90, 10);
    }
    EndDrawing();
  }

  SPDLOG_INFO("devsecops exiting");
  CloseWindow();
  return 0;
}
