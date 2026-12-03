#include "config.h"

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

  using namespace std::chrono_literals;

  SetConfigFlags(FLAG_WINDOW_UNDECORATED | FLAG_VSYNC_HINT | FLAG_MSAA_4X_HINT |
                 FLAG_WINDOW_HIGHDPI);
  InitWindow(800, 600, PROJECT_DESCRIPTION);
  SetTargetFPS(30);

  constexpr int kFontBaseSize = 96;
  constexpr int kFontGlyphCount = 224;
  int codepoints[kFontGlyphCount];
  for (int i = 0; i < kFontGlyphCount; i++) {
    codepoints[i] = 32 + i;
  }
  Font font = LoadFontFromMemory(".ttf", HACK_REGULAR_TTF,
                                 static_cast<int>(HACK_REGULAR_TTF_SIZE),
                                 kFontBaseSize, codepoints, kFontGlyphCount);
  SetTextureFilter(font.texture, TEXTURE_FILTER_BILINEAR);
  GenTextureMipmaps(&font.texture);
  SetTextureFilter(font.texture, TEXTURE_FILTER_TRILINEAR);

  Vector2 dpiScale = GetWindowScaleDPI();
  float uiScale = dpiScale.x;

  const int current_monitor = GetCurrentMonitor();
  const int screenWidth = static_cast<int>(GetMonitorWidth(current_monitor));
  const int screenHeight = static_cast<int>(GetMonitorHeight(current_monitor));

  string header = format("{} v{} {}x{} |", PROJECT_DESCRIPTION, PROJECT_VERSION,
                         screenWidth, screenHeight);

  SetWindowPosition(0, 0);
  SetWindowSize(screenWidth, screenHeight);

  SPDLOG_DEBUG("display {}x{} dpi_scale={:.2f}", screenWidth, screenHeight,
               uiScale);

  opsd::Client svcClient;
  SPDLOG_DEBUG("probe client created (connected={})", svcClient.connected());

  // How long the GUI waits for a new status frame before showing ERR.
  // Adjust this variable to change the stall timeout.
  constexpr auto probe_stale_timeout = std::chrono::seconds{10};

  constexpr int rectWidth = 200;
  constexpr int rectHeight = 50;
  constexpr int rectSpacing = 15;
  constexpr int rectStartX = 10;
  constexpr int rectStartY = 70;
  constexpr int logStartX = rectWidth + rectStartX + 20;
  constexpr float logStartY = 50.0f;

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

  while (!WindowShouldClose()) {
    svcClient.update();
    const auto svcStatus = svcClient.latest();
    svcClient.log_snapshot(log_snapshot);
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

    const bool high_cpu = hw_mon.cpu_percent >= 50.0;
    const bool high_temp = hw_mon.temp_celsius && *hw_mon.temp_celsius >= 50.0;
    const bool high_mem = hw_mon.mem_percent >= 50.0;

    if (high_cpu || high_temp || high_mem) {
      hwColor = RED;
    } else {
      hwColor = BLUE;
    }

    BeginDrawing();
    ClearBackground(RAYWHITE);

    DrawTextEx(font, hw_mon_value.c_str(), {5.0f, 10.0f}, 27, 1, hwColor);

    for (size_t i = 0; i < opsd::kProbeCount; ++i) {
      Rectangle rect = {(float)rectStartX,
                        (float)rectStartY + i * (rectHeight + rectSpacing),
                        (float)rectWidth, (float)rectHeight};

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
                 {(float)rect.x + 4, (float)rect.y + 15}, 20, 1, BLACK);
      DrawTextEx(font,
                 probe_stalled ? "ERR" : opsd::to_string(svcStatus[i]).data(),
                 {(float)rect.x + (float)rectWidth - 55, (float)rect.y + 10},
                 30, 1, statusText);
    }

    const float log_font_size = 16.0f * uiScale;
    const float log_line_height = 22.0f * uiScale;
    const float log_panel_height =
        static_cast<float>(screenHeight - 15 - static_cast<int>(logStartY));

    const int max_log_lines =
        std::max(1, static_cast<int>(log_panel_height / log_line_height));

    DrawLine(logStartX - 10, 45, logStartX - 10, screenHeight - 15, LIGHTGRAY);

    // Keep the journal pane within the live window bounds, with a 15px bottom
    // margin. The extra 5px above the text preserves the original top padding.
    BeginScissorMode(logStartX, static_cast<int>(logStartY) - 5,
                     screenWidth - logStartX - 10,
                     static_cast<int>(log_panel_height));
    if (log_snapshot.count == 0) {
      DrawTextEx(font, "(waiting for journal entries)",
                 {(float)logStartX, logStartY}, log_font_size, 1, GRAY);
    } else {
      const std::size_t visible =
          std::min(log_snapshot.count, static_cast<std::size_t>(max_log_lines));
      const std::size_t first = log_snapshot.count - visible;
      for (std::size_t line = 0; line < visible; ++line) {
        DrawTextEx(font, log_snapshot.lines[first + line].text.data(),
                   {(float)logStartX, logStartY + line * log_line_height},
                   log_font_size, 1, BLACK);
      }
    }
    EndScissorMode();

    DrawFPS(screenWidth - 90, 10);
    EndDrawing();
  }

  SPDLOG_INFO("devsecops exiting");
  CloseWindow();
  return 0;
}
