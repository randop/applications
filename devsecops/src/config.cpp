#include "config.hpp"

#include <boost/filesystem.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace config {

namespace pt = boost::property_tree;

DevSecOpsConfig load_devsecops_config(const std::string &path) {
  DevSecOpsConfig config;

  pt::ptree tree;
  const bool file_exists = boost::filesystem::exists(path);

  if (file_exists) {
    try {
      pt::read_ini(path, tree);
    } catch (const pt::ini_parser_error &e) {
      std::cerr << "Warning: Failed to read INI config from " << path << ": "
                << e.what() << ". Using defaults." << std::endl;
    }
  } else {
    std::cerr << "Warning: Config file " << path
              << " not found. Using defaults." << std::endl;
  }

  if (file_exists && tree.count("devsecops") > 0) {
    const auto &section = tree.get_child("devsecops");

    if (section.count("window_width") > 0) {
      config.window_width = section.get<int>("window_width");
    }
    if (section.count("window_height") > 0) {
      config.window_height = section.get<int>("window_height");
    }
    if (section.count("fullscreen") > 0) {
      config.fullscreen = section.get<bool>("fullscreen");
    }
    if (section.count("high_dpi") > 0) {
      config.high_dpi = section.get<bool>("high_dpi");
    }
    if (section.count("vsync") > 0) {
      config.vsync = section.get<bool>("vsync");
    }
    if (section.count("msaa_samples") > 0) {
      config.msaa_samples = section.get<int>("msaa_samples");
    }
    if (section.count("probe_stale_timeout_seconds") > 0) {
      config.probe_stale_timeout_seconds =
          section.get<int>("probe_stale_timeout_seconds");
    }
    if (section.count("log_font_size") > 0) {
      config.log_font_size = section.get<float>("log_font_size");
    }
    if (section.count("log_line_height") > 0) {
      config.log_line_height = section.get<float>("log_line_height");
    }
    if (section.count("max_log_lines") > 0) {
      config.max_log_lines = section.get<int>("max_log_lines");
    }
    if (section.count("log_history") > 0) {
      config.log_history =
          static_cast<std::size_t>(section.get<std::uint64_t>("log_history"));
    }
    if (section.count("rect_width") > 0) {
      config.rect_width = section.get<int>("rect_width");
    }
    if (section.count("rect_height") > 0) {
      config.rect_height = section.get<int>("rect_height");
    }
    if (section.count("rect_spacing") > 0) {
      config.rect_spacing = section.get<int>("rect_spacing");
    }
    if (section.count("rect_start_x") > 0) {
      config.rect_start_x = section.get<int>("rect_start_x");
    }
    if (section.count("rect_start_y") > 0) {
      config.rect_start_y = section.get<int>("rect_start_y");
    }
    if (section.count("log_start_x") > 0) {
      config.log_start_x = section.get<int>("log_start_x");
    }
    if (section.count("log_start_y") > 0) {
      config.log_start_y = section.get<float>("log_start_y");
    }
    if (section.count("log_panel_margin_bottom") > 0) {
      config.log_panel_margin_bottom =
          section.get<int>("log_panel_margin_bottom");
    }
    if (section.count("log_panel_margin_top") > 0) {
      config.log_panel_margin_top = section.get<int>("log_panel_margin_top");
    }
    if (section.count("header_font_size") > 0) {
      config.header_font_size = section.get<int>("header_font_size");
    }
    if (section.count("probe_label_font_size") > 0) {
      config.probe_label_font_size = section.get<int>("probe_label_font_size");
    }
    if (section.count("probe_status_font_size") > 0) {
      config.probe_status_font_size =
          section.get<int>("probe_status_font_size");
    }
    if (section.count("hw_temp_threshold") > 0) {
      config.hw_temp_threshold = section.get<int>("hw_temp_threshold");
    }
    if (section.count("hw_cpu_threshold") > 0) {
      config.hw_cpu_threshold = section.get<int>("hw_cpu_threshold");
    }
    if (section.count("hw_mem_threshold") > 0) {
      config.hw_mem_threshold = section.get<int>("hw_mem_threshold");
    }
    if (section.count("show_header") > 0) {
      config.show_header = section.get<bool>("show_header");
    }
  }

  return config;
}

OpsdConfig load_opsd_config(const std::string &path) {
  OpsdConfig config;

  pt::ptree tree;
  const bool file_exists = boost::filesystem::exists(path);

  if (file_exists) {
    try {
      pt::read_ini(path, tree);
    } catch (const pt::ini_parser_error &e) {
      std::cerr << "Warning: Failed to read INI config from " << path << ": "
                << e.what() << ". Using defaults." << std::endl;
    }
  } else {
    std::cerr << "Warning: Config file " << path
              << " not found. Using defaults." << std::endl;
  }

  if (file_exists && tree.count("opsd") > 0) {
    const auto &section = tree.get_child("opsd");

    if (section.count("interval_seconds") > 0) {
      config.interval =
          std::chrono::seconds(section.get<int>("interval_seconds"));
    }
    if (section.count("icmp_timeout_ms") > 0) {
      config.icmp_timeout =
          std::chrono::milliseconds(section.get<int>("icmp_timeout_ms"));
    }
    if (section.count("ping_target") > 0) {
      config.ping_target = section.get<std::string>("ping_target");
    }
    if (section.count("uplink_interface") > 0) {
      config.uplink_interface = section.get<std::string>("uplink_interface");
    }
    if (section.count("bond_interface") > 0) {
      config.bond_interface = section.get<std::string>("bond_interface");
    }
    if (section.count("ufw_config") > 0) {
      config.ufw_config = section.get<std::string>("ufw_config");
    }
    if (section.count("once") > 0) {
      config.once = section.get<bool>("once");
    }
    if (section.count("journal_recent_capacity") > 0) {
      config.journal_recent_capacity = static_cast<std::size_t>(
          section.get<std::uint64_t>("journal_recent_capacity"));
    }
    if (section.count("journal_pending_capacity") > 0) {
      config.journal_pending_capacity = static_cast<std::size_t>(
          section.get<std::uint64_t>("journal_pending_capacity"));
    }
  }

  return config;
}

} // namespace config