#include "raylib.h"

#define RAYGUI_IMPLEMENTATION
#include "raygui.h"

#include "background_monitor.hpp"
#include "config.h"
#include "hack_font.h"
#include "opsd_client.hpp"
#include "opsd_service.hpp"

#include <chrono>
#include <string>

using namespace std;

/**
 * main entry point
 **/

int main() {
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

  GuiSetFont(font);
  GuiSetStyle(DEFAULT, TEXT_SIZE, (int)(16 * uiScale));
  GuiSetStyle(DEFAULT, TEXT_PADDING, 12);
  GuiSetStyle(DEFAULT, TEXT_COLOR_NORMAL, ColorToInt(BLACK));

  const int current_monitor = GetCurrentMonitor();
  const int screenWidth = static_cast<int>(GetMonitorWidth(current_monitor));
  const int screenHeight = static_cast<int>(GetMonitorHeight(current_monitor));

  string header = format("{} v{} {}x{} |", PROJECT_DESCRIPTION, PROJECT_VERSION,
                         screenWidth, screenHeight);

  SetWindowPosition(0, 0);
  SetWindowSize(screenWidth, screenHeight);

  opsd::Client svcClient;

  constexpr int rectWidth = 200;
  constexpr int rectHeight = 50;
  constexpr int rectSpacing = 15;
  constexpr int rectStartX = 10;
  constexpr int rectStartY = 70;

  sysmon::BackgroundMonitor bg{3000ms};

  // Cache: only reformat hw_mon_value when cpu/mem/temp actually change.
  string hw_mon_value{};
  double last_cpu = -1.0;
  double last_mem = -1.0;
  double last_temp = -273.15;

  Color hwColor = BLUE;

  while (!WindowShouldClose()) {
    svcClient.update();
    const auto &svcStatus = svcClient.latest();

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
      if (svcStatus[i] == opsd::Status::Bad) {
        statusBg = YELLOW;
        statusText = RED;
      }
      DrawRectangleRec(rect, statusBg);
      DrawRectangleLinesEx(rect, 2, BLACK);
      DrawTextEx(font, opsd::kProbeLabels[i],
                 {(float)rect.x + 4, (float)rect.y + 15}, 20, 1, BLACK);
      DrawTextEx(font, opsd::to_string(svcStatus[i]).data(),
                 {(float)rect.x + (float)rectWidth - 55, (float)rect.y + 10},
                 30, 1, statusText);
    }

    DrawFPS(screenWidth - 90, 10);
    EndDrawing();
  }

  CloseWindow();
  return 0;
}